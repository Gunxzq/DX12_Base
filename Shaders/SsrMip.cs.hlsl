// ========================================================================
// SsrMip.cs.hlsl — SSR 反射图 mip 链生成（2×2 盒式降采样，逐级）
//
// 反射图 = R8G8B8A8_UNORM：RGB = 反射色，A = 命中掩码。
// 降采样把两者一起平均 —— 掩码在粗层自然退化为「覆盖率」，粗糙表面的
// 反射因此平滑过渡到未命中区域（配合消费端的 (1-A) 环境补偿）。
//
// 结构对齐 HzbBuild.cs.hlsl（自写 CS，不用 FidelityFX SPD）：
//   * 源 = 上一级 mip 的 UAV（RWTexture2D Load），不是 SRV —— 同一资源的
//     读写只需级间 UAV 屏障，不需要子资源状态/额外 SRV 描述符；
//   * mip0 由全屏 quad 的渲染输出写入，本 CS 从 mip1 开始逐级生成。
// ========================================================================

RWTexture2D<float4> gSrc : register(u1); // 上一级 mip（i-1）
RWTexture2D<float4> gDst : register(u0); // 当前级 mip（i）

cbuffer SsrMipCB : register(b0)
{
    uint2 gSrcSize; // 源 mip 尺寸（宽, 高）
    uint gDstLevel; // 目标 mip 级（仅诊断语义，不参与计算）
    uint gPad0;
};

[numthreads(8, 8, 1)] void CSMain(uint3 dispatchThreadID : SV_DispatchThreadID)
{
    // D3D mip 链 floor 语义：目标尺寸 = max(1, 源尺寸 >> 1)
    const uint2 dstSize = max(1u, gSrcSize >> 1);
    if (any(dispatchThreadID.xy >= dstSize))
        return;

    // 源 2×2（clamp 到源 mip 内——非 2 的幂尺寸边缘）
    const uint2 srcBase = dispatchThreadID.xy << 1;
    const uint2 srcMax = gSrcSize - 1u;

    const float4 c00 = gSrc[uint2(srcBase.x, srcBase.y)];
    const float4 c10 = gSrc[uint2(min(srcBase.x + 1u, srcMax.x), srcBase.y)];
    const float4 c01 = gSrc[uint2(srcBase.x, min(srcBase.y + 1u, srcMax.y))];
    const float4 c11 = gSrc[uint2(min(srcBase.x + 1u, srcMax.x), min(srcBase.y + 1u, srcMax.y))];

    gDst[dispatchThreadID.xy] = (c00 + c10 + c01 + c11) * 0.25f;
}
