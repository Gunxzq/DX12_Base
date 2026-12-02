// ============================================================================
// Bloom.hlsl — HDR Bloom（2026-12-02）
// 链路（全部 compute，半分辨率 mip 链）：
//   ① BrightPass : sceneColor(HDR) → bloom mip0（软阈值预滤，半分辨率）
//   ② Downsample : mip i → mip i+1（2×2 盒式，逐级）
//   ③ Upsample   : 粗层 mip i+1 → 细层 mip i（4-tap 双线性 tent，累加）
// 消费：Tonemap.hlsl 采样 bloom mip0（t2），`hdr += bloom * gBloomIntensity`，随后一起走色调映射。
//
// 约定：与 SsrMip.cs.hlsl 一致——层间用 **UAV 直接读写**（不需要 SRV/子资源状态），
//       调用方只需在整条链前后做 COMMON↔UAV 的对称屏障（规则 10）。
// ============================================================================

// ── ① 亮部预滤（软阈值）──
Texture2D<float4> gSceneColor : register(t0);
RWTexture2D<float4> gBloomOut : register(u0);

cbuffer BrightPassCB : register(b0)
{
    uint2 gSrcSize;   // sceneColor 尺寸
    uint2 gDstSize;   // bloom mip0 尺寸（半分辨率）
    float gThreshold; // 亮度阈值（低于它不参与泛光）
    float gSoftKnee;  // 软膝宽度：避免阈值处硬边
    float2 gPadBright;
};

float Luminance709(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }

// 软阈值预滤（Unity/UE 常见做法）：阈值附近平滑过渡，避免出现"亮块边界"
float3 Prefilter(float3 c)
{
    const float lum = Luminance709(c);
    const float knee = max(gSoftKnee, 1e-4f);
    // 软膝权重：lum < threshold-knee 时为 0；> threshold+knee 时为 lum-threshold
    const float soft = clamp((lum - (gThreshold - knee)) / (2.0f * knee), 0.0f, 1.0f);
    const float softWeight = soft * soft * knee;
    const float contribution = max(softWeight, lum - gThreshold) / max(lum, 1e-4f);
    return c * contribution;
}

[numthreads(8, 8, 1)] void BrightPass(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= gDstSize))
        return;

    // 2×2 盒式降采样 + 预滤
    const uint2 srcBase = tid.xy << 1;
    const uint2 srcMax = gSrcSize - 1u;
    float3 c = gSceneColor.Load(int3(int2(min(srcBase + uint2(0, 0), srcMax)), 0)).rgb;
    c += gSceneColor.Load(int3(int2(min(srcBase + uint2(1, 0), srcMax)), 0)).rgb;
    c += gSceneColor.Load(int3(int2(min(srcBase + uint2(0, 1), srcMax)), 0)).rgb;
    c += gSceneColor.Load(int3(int2(min(srcBase + uint2(1, 1), srcMax)), 0)).rgb;
    c *= 0.25f;

    gBloomOut[tid.xy] = float4(Prefilter(c), 1.0f);
}

// ── ② 逐级降采样 ──
RWTexture2D<float4> gDownSrc : register(u1); // 上一级 mip（i）
RWTexture2D<float4> gDownDst : register(u0); // 当前级 mip（i+1）

cbuffer DownsampleCB : register(b0)
{
    uint2 gDownSrcSize;
    uint2 gDownDstSize;
};

[numthreads(8, 8, 1)] void Downsample(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= gDownDstSize))
        return;

    const uint2 base = tid.xy << 1;
    const uint2 m = gDownSrcSize - 1u;
    float4 c = gDownSrc[uint2(min(base.x, m.x), min(base.y, m.y))];
    c += gDownSrc[uint2(min(base.x + 1u, m.x), min(base.y, m.y))];
    c += gDownSrc[uint2(min(base.x, m.x), min(base.y + 1u, m.y))];
    c += gDownSrc[uint2(min(base.x + 1u, m.x), min(base.y + 1u, m.y))];
    gDownDst[tid.xy] = c * 0.25f;
}

// ── ③ 上采样累加（tent 双线性）──
RWTexture2D<float4> gUpSrc : register(u1); // 粗一层 mip（i+1）
RWTexture2D<float4> gUpDst : register(u0); // 目标 mip（i）：读改写，累加已存在的本层亮部

cbuffer UpsampleCB : register(b0)
{
    uint2 gUpSrcSize; // 粗层尺寸
    uint2 gUpDstSize; // 目标层尺寸
    float gUpWeight;  // 累加权重（<1 抑制过曝）
    float3 gPadUp;
};

[numthreads(8, 8, 1)] void Upsample(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= gUpDstSize))
        return;

    // 目标像素中心映射到粗层，手写双线性（4 个 texel 权重）
    const float2 uv = (float2(tid.xy) + 0.5f) / float2(gUpDstSize);
    const float2 c = uv * float2(gUpSrcSize) - 0.5f;
    const int2 i0 = int2(floor(c));
    const float2 f = c - float2(i0);
    const int2 m = int2(gUpSrcSize) - 1;

    const int2 p00 = clamp(i0, int2(0, 0), m);
    const int2 p10 = clamp(i0 + int2(1, 0), int2(0, 0), m);
    const int2 p01 = clamp(i0 + int2(0, 1), int2(0, 0), m);
    const int2 p11 = clamp(i0 + int2(1, 1), int2(0, 0), m);

    const float4 c00 = gUpSrc[uint2(p00)];
    const float4 c10 = gUpSrc[uint2(p10)];
    const float4 c01 = gUpSrc[uint2(p01)];
    const float4 c11 = gUpSrc[uint2(p11)];

    const float4 coarse = lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);

    // 累加：本层亮部 + 粗层扩散（权重建模"光晕逐级变宽"）
    gUpDst[tid.xy] += coarse * gUpWeight;
}
