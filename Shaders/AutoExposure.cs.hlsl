// ============================================================================
// AutoExposure.cs.hlsl — 自动曝光
// 三段：
//   ① LuminanceDownsample：sceneColor(HDR) → 64×64 对数亮度小图（大步长采样，代价恒定）
//   ② LuminanceAverage  ：64×64 → 1×1 几何平均亮度（单 group + groupshared 归约，SM5.0 安全：
//                          不用 float 原子加，避免 FL11 下不可用）
//   ③ AdaptExposure     ：1×1 时域适应（亮→暗、暗→亮 各自速度），写入 ping-pong 的 1×1 纹理
//
// 消费：Tonemap.hlsl 采样 ③ 的结果（t1），按
//       exposure *= clamp(gAutoKey / avgLuminance, gAutoMinScale, gAutoMaxScale)
//       叠乘在手动 exposure 之上（手动倍率仍保留，便于"艺术控制 = 手动 + 自动"）。
// ============================================================================

// ── ① 亮度降采样 ──
Texture2D<float4> gHdrColor : register(t0);
RWTexture2D<float> gLumOut : register(u0);

cbuffer AutoExposureCB : register(b0)
{
    uint2 gSceneSize; // sceneColor 尺寸
    uint2 gOutSize;   // 亮度小图尺寸（通常 64×64）——注意与②段的 gLumSize 不同名，同一文件内不能重定义
};

// Rec.709 线性亮度
float Luminance709(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }

[numthreads(8, 8, 1)] void LuminanceDownsample(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= gOutSize))
        return;

    // 每个输出 texel 覆盖 sceneColor 的 (gSceneSize / gOutSize) 区域，取 4×4 均匀子采样
    const uint2 cells = max(1u, (gSceneSize + gOutSize - 1u) / gOutSize);
    const uint2 base = tid.xy * cells;

    // 中心加权测光：屏幕中心权重 1.0，四角 0.25。
    // 目的：天空通常在画面上方/边缘，视角一动占比就变；加权后均值不会被天空拖着跳变。
    const float2 center = float2(gSceneSize) * 0.5f;
    const float invMaxDist = 1.0f / max(length(center), 1.0f);

    float sumLog = 0.0f;
    float sumWeight = 0.0f;
    const uint stepX = max(1u, cells.x / 4u);
    const uint stepY = max(1u, cells.y / 4u);
    for (uint y = 0; y < cells.y; y += stepY)
    {
        for (uint x = 0; x < cells.x; x += stepX)
        {
            const uint2 p = min(base + uint2(x, y), gSceneSize - 1u);
            // 单像素亮度截断：防止极亮（天空/太阳）或极暗像素主导整帧均值
            const float lum = clamp(Luminance709(gHdrColor.Load(int3(int2(p), 0)).rgb), 0.02f, 8.0f);
            const float2 d = (float2(p) - center) * invMaxDist;
            const float w = 1.0f - 0.75f * saturate(dot(d, d));
            sumLog += log(lum) * w;
            sumWeight += w;
        }
    }
    gLumOut[tid.xy] = sumWeight > 0.0f ? (sumLog / sumWeight) : log(1e-4f);
}

// ── ② 对数均值 → 1×1 几何平均亮度 ──
Texture2D<float> gLumIn : register(t0);
RWTexture2D<float> gAvgOut : register(u0);

cbuffer AverageCB : register(b0)
{
    uint2 gLumSize; // 小图尺寸
    uint2 gPadAvg;  // 占位（同一文件内全局变量不能重名：与③段的 gPadAdapt 区分）
};

groupshared float gsLogSum[256];

[numthreads(16, 16, 1)] void LuminanceAverage(uint3 tid : SV_DispatchThreadID, uint gid : SV_GroupIndex)
{
    const uint total = gLumSize.x * gLumSize.y;
    float acc = 0.0f;
    uint n = 0;
    // 每个线程处理 ceil(total/256) 个 texel（64×64 → 16 个/线程）
    for (uint i = gid; i < total; i += 256u)
    {
        const uint2 p = uint2(i % gLumSize.x, i / gLumSize.x);
        acc += gLumIn.Load(int3(p, 0));
        ++n;
    }
    gsLogSum[gid] = n ? (acc / float(n)) : log(1e-4f);
    GroupMemoryBarrierWithGroupSync();

    // 树形归约
    for (uint s = 128u; s > 0u; s >>= 1u)
    {
        if (gid < s)
            gsLogSum[gid] += gsLogSum[gid + s];
        GroupMemoryBarrierWithGroupSync();
    }

    if (gid == 0u)
        gAvgOut[uint2(0, 0)] = exp(gsLogSum[0] / 256.0f); // 几何平均亮度
}

// ── ③ 时域适应（ping-pong，EV 空间）──
Texture2D<float> gTargetLum : register(t0);   // 本帧测量值（1×1）
Texture2D<float> gPrevAdapted : register(t1); // 上一帧适应值（1×1）
RWTexture2D<float> gAdaptedOut : register(u0);

cbuffer AdaptCB : register(b0)
{
    float gDeltaTime;     // 秒
    float gSpeedBrighten; // 场景变暗（目标 < prev）→ 提亮，眼睛暗适应慢
    float gSpeedDarken;   // 场景变亮（目标 > prev）→ 压暗，眼睛亮适应快
    float gDeadbandEV;    // 死区：|ΔEV| 小于它就不动（抑制每帧微调/抖动）
    float gMaxStepEV;     // 每帧最大变化量（EV），防止跳变
    float3 gPadAdapt;     // 占位（与②段的 gPadAvg 区分，避免同文件重定义）
};

[numthreads(1, 1, 1)] void AdaptExposure(uint3 tid : SV_DispatchThreadID)
{
    const float target = max(gTargetLum.Load(int3(0, 0, 0)), 1e-4f);
    const float prev = max(gPrevAdapted.Load(int3(0, 0, 0)), 1e-4f);

    // 在 EV(log2) 空间比较与插值：感知均匀，且与曝光倍率语义一致
    const float evDelta = log2(target / prev);
    float result = prev;

    if (abs(evDelta) >= max(gDeadbandEV, 0.0f))
    {
        const float speed = (evDelta > 0.0f) ? gSpeedDarken : gSpeedBrighten;
        const float t = 1.0f - exp(-max(gDeltaTime, 0.0f) * max(speed, 0.01f));
        // 先按时域系数取本帧应走的 EV 距离，再做每帧步进限幅（两者取小）
        const float stepEV = clamp(evDelta * saturate(t), -max(gMaxStepEV, 0.001f), max(gMaxStepEV, 0.001f));
        result = prev * exp2(stepEV);
    }

    gAdaptedOut[uint2(0, 0)] = result;
}
