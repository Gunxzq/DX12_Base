// ============================================================================
// Taa.cs.hlsl — 时域抗锯齿 resolve（2026-12-02，P2：深度/法线失配剔除）
//
// 输入：本帧 HDR sceneColor（已抖动）+ 历史（颜色/深度/法线）+ 本帧深度/法线
// 输出：本帧 HDR 结果 + 写回历史深度/法线（供下一帧剔除判断）
//
//   ① Catmull-Rom 9-tap 历史采样（避免双线性累积发糊）
//   ② YCoCg 空间方差裁剪（亮度/色度分离，减少色偏与过裁）
//   ③ 细节恢复锐化（把当前帧高频补回，抵消累积的"肉"）
//   ④ **深度视差剔除**：把当前世界点投影到上一帧得到 expectedPrevDepth，
//      与历史深度比较 → 不连续即视为 disocclusion，丢弃历史
//   ⑤ **法线点积剔除**：当前法线与历史法线不一致（< 阈值）→ 丢弃历史
//
// 仍缺（P3）：速度缓冲（动态物体精确重投影）。
// ============================================================================

Texture2D<float4> gCurrentColor : register(t0);    // 本帧 HDR sceneColor（已抖动）
Texture2D<float4> gHistory : register(t1);         // 上一帧 TAA 颜色结果
Texture2D<float> gDepth : register(t2);            // 本帧深度（Reversed-Z：近=1、远=0）
Texture2D<float4> gCurrentNormal : register(t3);   // 本帧 G-buffer 世界法线
Texture2D<float> gPrevDepth : register(t4);        // 上一帧深度（历史）
Texture2D<float4> gPrevNormal : register(t5);      // 上一帧法线（历史）
Texture2D<float4> gCurrentMaterial : register(t6); // 本帧 G-buffer 材质：R=Metallic, G=Roughness, B=AO
Texture2D<float4> gSsrMask : register(t7);         // SSR 命中掩码（alpha = 命中×边缘淡出）
Texture2D<float2> gVelocity : register(t8);        // 屏幕空间速度（UV 空间；P3，2026-12-02）

RWTexture2D<float4> gOut : register(u0);       // 本帧颜色结果
RWTexture2D<float> gOutDepth : register(u1);   // 本帧深度写回历史
RWTexture2D<float4> gOutNormal : register(u2); // 本帧法线写回历史

SamplerState gSamplerLinearClamp : register(s0);

// 根常量布局（48 dwords，与 TaaManager 的 SetComputeRoot32BitConstants 严格对齐）
cbuffer TaaCB : register(b0)
{
    row_major float4x4 gInvViewProj;  // 0..15  未抖动（当前帧）
    row_major float4x4 gPrevViewProj; // 16..31 未抖动（上一帧）
    uint2 gSize;                      // 32,33  屏幕尺寸（像素）
    float2 gJitterUV;                 // 34,35  当前帧抖动（UV，含 y 翻转）
    float2 gPrevJitterUV;             // 36,37  上一帧抖动（UV）
    float2 gInvSize;                  // 38,39  1/尺寸
    float gBlendWeight;               // 40     当前帧权重（0.05~0.35）
    float gDepthTol;                  // 41     深度失配容差（NDC 绝对差）
    uint gReset;                      // 42     1 = 丢弃历史
    float gPad;                       // 43
    float gSharpen;                   // 44     细节恢复强度
    float gVarianceGamma;             // 45     YCoCg 方差裁剪系数
    float gNormalTol;                 // 46     法线点积阈值（< 该值视为失配）
    float gPad2;                      // 47
    float gSsrRoughnessThresh;        // 48     低于该粗糙度视为"反光像素"，需看 SSR 命中掩码
    float3 gPad3;                     // 49..51
};

// ── YCoCg 颜色空间（亮度与色度分离，裁剪时不串色）──
float3 RGBToYCoCg(float3 c)
{
    return float3(0.25f * c.r + 0.5f * c.g + 0.25f * c.b,
                  0.5f * c.r - 0.5f * c.b,
                  -0.25f * c.r + 0.5f * c.g - 0.25f * c.b);
}
float3 YCoCgToRGB(float3 c)
{
    const float t = c.x - c.z;
    return float3(t + c.y, c.x + c.z, t - c.y);
}

// ── Catmull-Rom 历史采样（9 tap）──
float3 SampleHistoryCatmullRom(float2 uv)
{
    const float2 texSize = float2(gSize);
    const float2 samplePos = uv * texSize;
    const float2 tc1 = floor(samplePos - 0.5f) + 0.5f;
    const float2 f = samplePos - tc1;

    const float2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f));
    const float2 w1 = 1.0f + f * f * (-2.5f + 1.5f * f);
    const float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
    const float2 w3 = f * f * (-0.5f + 0.5f * f);

    const float2 w12 = w1 + w2;
    const float2 tc0 = (tc1 - 1.0f) * gInvSize;
    const float2 tc3 = (tc1 + 2.0f) * gInvSize;
    const float2 tc12 = (tc1 + w2 / w12) * gInvSize;

    float3 s = 0.0f;
    s += gHistory.SampleLevel(gSamplerLinearClamp, float2(tc0.x, tc0.y), 0).rgb * (w0.x * w0.y);
    s += gHistory.SampleLevel(gSamplerLinearClamp, float2(tc12.x, tc0.y), 0).rgb * (w12.x * w0.y);
    s += gHistory.SampleLevel(gSamplerLinearClamp, float2(tc3.x, tc0.y), 0).rgb * (w3.x * w0.y);
    s += gHistory.SampleLevel(gSamplerLinearClamp, float2(tc0.x, tc12.y), 0).rgb * (w0.x * w12.y);
    s += gHistory.SampleLevel(gSamplerLinearClamp, float2(tc12.x, tc12.y), 0).rgb * (w12.x * w12.y);
    s += gHistory.SampleLevel(gSamplerLinearClamp, float2(tc3.x, tc12.y), 0).rgb * (w3.x * w12.y);
    s += gHistory.SampleLevel(gSamplerLinearClamp, float2(tc0.x, tc3.y), 0).rgb * (w0.x * w3.y);
    s += gHistory.SampleLevel(gSamplerLinearClamp, float2(tc12.x, tc3.y), 0).rgb * (w12.x * w3.y);
    s += gHistory.SampleLevel(gSamplerLinearClamp, float2(tc3.x, tc3.y), 0).rgb * (w3.x * w3.y);
    return max(s, 0.0f);
}

[numthreads(8, 8, 1)] void CSMain(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= gSize))
        return;

    const uint2 px = tid.xy;
    const float2 uv = (float2(px) + 0.5f) * gInvSize;
    const float3 current = gCurrentColor.Load(int3(int2(px), 0)).rgb;
    const float depth = gDepth.Load(int3(int2(px), 0)).r;
    const float4 currentNormal = gCurrentNormal.Load(int3(int2(px), 0));

    // ── 3×3 邻域（YCoCg 统计量 + 锐化用的模糊）──
    const int2 maxPx = int2(gSize) - 1;
    float3 ycMin = RGBToYCoCg(current);
    float3 ycMax = ycMin;
    float3 ycSum = ycMin;
    float3 ycSum2 = ycMin * ycMin;
    float3 blurSum = current;

    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            if (dx == 0 && dy == 0)
                continue;
            const int2 p = clamp(int2(px) + int2(dx, dy), int2(0, 0), maxPx);
            const float3 c = gCurrentColor.Load(int3(p, 0)).rgb;
            const float3 ycc = RGBToYCoCg(c);
            ycMin = min(ycMin, ycc);
            ycMax = max(ycMax, ycc);
            ycSum += ycc;
            ycSum2 += ycc * ycc;
            blurSum += c;
        }
    }
    const float3 ycMean = ycSum / 9.0f;
    const float3 ycSigma = sqrt(max(ycSum2 / 9.0f - ycMean * ycMean, 0.0f));
    const float3 clipMin = min(ycMin, ycMean - ycSigma * gVarianceGamma);
    const float3 clipMax = max(ycMax, ycMean + ycSigma * gVarianceGamma);

    float3 result = current;

    if (gReset == 0u)
    {
        // ── 速度缓冲（P3，2026-12-02）：优先用 VS 端写入的屏幕空间速度 ──
        //    速度由 float32 世界位置 × 两帧 ViewProj（均含抖动）得出，已包含抖动差 →
        //    直接 histUV = uv - velocity，**比深度重建更精确**（远处不再受深度精度影响）。
        //    速度无效（天空/未写 G-buffer 的像素清为 0）时回退到深度重建路径。
        const float2 vel = gVelocity.Load(int3(int2(px), 0)).xy;
        const bool useVelocity = dot(vel, vel) > 1e-12f;

        float2 histUV;
        float expectedPrevDepth = 0.0f;
        if (useVelocity)
        {
            histUV = uv - vel;
        }
        else
        {
            // ── 回退：世界坐标重建（先去抖动）+ 未抖动 PrevViewProj ──
            const float2 uvUnjittered = uv - gJitterUV;
            const float2 ndc = float2(uvUnjittered.x * 2.0f - 1.0f, 1.0f - uvUnjittered.y * 2.0f);
            float4 world = mul(float4(ndc, depth, 1.0f), gInvViewProj);
            world /= world.w;
            const float4 prevClip = mul(float4(world.xyz, 1.0f), gPrevViewProj);
            const float invW = (abs(prevClip.w) > 1e-6f) ? (1.0f / prevClip.w) : 0.0f;
            const float2 prevUV = float2(prevClip.x, prevClip.y) * invW * float2(0.5f, -0.5f) + 0.5f;
            histUV = prevUV + gPrevJitterUV;       // 历史纹素在"未抖动位置 + 上一帧抖动"处
            expectedPrevDepth = prevClip.z * invW; // Reversed-Z：[0,1]
        }

        if (all(histUV >= 0.0f) && all(histUV <= 1.0f))
        {
            // 失配剔除 ①：深度视差（仅回退路径需要——速度路径已有精确对应关系）
            bool depthOk = true;
            if (!useVelocity)
            {
                const float prevDepth = gPrevDepth.SampleLevel(gSamplerLinearClamp, histUV, 0).r;
                depthOk = abs(prevDepth - expectedPrevDepth) <= max(gDepthTol, 1e-5f);
            }

            // 失配剔除 ②：法线一致性
            const float4 prevNormal = gPrevNormal.SampleLevel(gSamplerLinearClamp, histUV, 0);
            const float normalDot = dot(normalize(currentNormal.xyz), normalize(prevNormal.xyz));
            const bool normalOk = normalDot >= gNormalTol;

            // 失配剔除 ③（契约规则⑤）：反光像素若 SSR 未命中（掩码≈0），历史里是"环境回退"，
            // 与当前帧的反射不一致 → 跳过历史，避免反射渗色/闪烁
            bool ssrOk = true;
            {
                const float rough = gCurrentMaterial.Load(int3(int2(px), 0)).g;
                if (rough < gSsrRoughnessThresh)
                {
                    const float mask = gSsrMask.SampleLevel(gSamplerLinearClamp, uv, 0).a;
                    ssrOk = (mask > 0.01f);
                }
            }

            if (depthOk && normalOk && ssrOk)
            {
                float3 history = SampleHistoryCatmullRom(histUV);
                const float3 historyYC = clamp(RGBToYCoCg(history), clipMin, clipMax);
                history = max(YCoCgToRGB(historyYC), 0.0f);
                result = lerp(history, current, saturate(gBlendWeight));
            }
        }
    }

    // ── 细节恢复（锐化）：把当前帧高频补回，抵消累积的"肉" ──
    if (gSharpen > 0.0f)
    {
        const float3 blur = blurSum / 9.0f;
        result = max(result + (current - blur) * gSharpen, 0.0f);
    }

    // ── 写回：颜色 + 历史深度/法线（供下一帧剔除；失配时也写，保证历史新鲜）──
    gOut[px] = float4(result, 1.0f);
    gOutDepth[px] = depth;
    gOutNormal[px] = currentNormal;
}
