// ========================================================================
// HzbBuild.cs.hlsl — HZB 构建（2026-11-30 链模型）
//
// 资源形态：HZB 始终是 Texture2DArray（ArraySize = 链描述 sliceCount，当前 1 slice = 主视口）。
//   * UAV 每 mip 一个【数组】视图，覆盖全部 slice → shader 用 dispatchThreadID.z 选 slice；
//   * 深度源当前只有主视口一份（slice 0 的源），slice != 0 暂按远值 0 处理
//     （多视口深度数组接入后再补 per-slice 源）。
//
// 归约方向 gReduction（由链描述下发，决定语义，shader 只是执行）：
//   0 = Min → 该 cell 最远面（保守遮挡剔除；Reversed-Z 下数值越小越远）
//   1 = Max → 该 cell 最近面（射线步进空域跳过；Reversed-Z 下数值越大越近）
// 归约方向必须与深度约定一致：正常 Z ↔ Reversed-Z 互换时两者要同步翻转。
// ========================================================================

Texture2D<float> gDepthSrc : register(t0);   // 深度图 SRV（全分辨率；当前仅 slice 0 的源）
RWTexture2DArray<float> gSrc : register(u1); // HZB 上一级 mip（数组 UAV，i>=1 源）
RWTexture2DArray<float> gDst : register(u0); // HZB 当前 mip（数组 UAV，i 目标）

cbuffer HzbBuildCB : register(b0)
{
    uint2 gSrcSize;  // 源 mip 尺寸（宽, 高）
    uint gSrcMip;    // 源 mip 层级（0 = 深度图；>=1 = HZB mip）
    uint gDstMip;    // 目标 mip 层级（UAV 已按该 mip 绑定，数组维度覆盖全部 slice）
    uint gReduction; // 0 = Min（最远面）/ 1 = Max（最近面）
};

// 源采样：gSrcMip==0 读深度 SRV（仅 slice 0），否则读 HZB 数组 UAV 的对应 slice
float LoadSrc(uint2 coord, uint slice)
{
    if (gSrcMip == 0)
    {
        if (slice != 0u)
            return 0.0f; // 无该 slice 的深度源 → 远值（Reversed-Z 下 0 = 远）
        return gDepthSrc.Load(int3(coord, 0));
    }
    return gSrc[uint3(coord, slice)];
}

[numthreads(8, 8, 1)] void CSMain(uint3 dispatchThreadID : SV_DispatchThreadID)
{
    uint2 dstCoord = dispatchThreadID.xy;
    uint slice = dispatchThreadID.z;

    // 拷贝模式（i==0，mip0 = 深度图 1:1）：目标尺寸 = 源尺寸，每线程直拷 1 像素
    if (gDstMip == 0)
    {
        if (dstCoord.x >= gSrcSize.x || dstCoord.y >= gSrcSize.y)
            return;
        gDst[uint3(dstCoord, slice)] = LoadSrc(dstCoord, slice);
        return;
    }

    // 降采样模式（i>=1）：目标尺寸 = max(1, 源尺寸/2)（D3D mip 链 floor 语义）；越界线程返回
    uint2 dstSize = max(1u, gSrcSize >> 1);
    if (dstCoord.x >= dstSize.x || dstCoord.y >= dstSize.y)
        return;

    // 源 2×2 采样坐标（clamp 到源 mip 内——非 2 的幂尺寸边缘）
    uint2 srcBase = dstCoord << 1;
    uint2 srcMax = gSrcSize - 1u;

    float d00 = LoadSrc(uint2(srcBase.x, srcBase.y), slice);
    float d10 = LoadSrc(uint2(min(srcBase.x + 1u, srcMax.x), srcBase.y), slice);
    float d01 = LoadSrc(uint2(srcBase.x, min(srcBase.y + 1u, srcMax.y)), slice);
    float d11 = LoadSrc(uint2(min(srcBase.x + 1u, srcMax.x), min(srcBase.y + 1u, srcMax.y)), slice);

    // 归约方向由 gReduction 决定（Min = 最远面；Max = 最近面）
    float reduced = (gReduction == 1u) ? max(max(d00, d10), max(d01, d11)) : min(min(d00, d10), min(d01, d11));
    gDst[uint3(dstCoord, slice)] = reduced;
}
