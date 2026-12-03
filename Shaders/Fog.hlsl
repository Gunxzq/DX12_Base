// ============================================================================
// Fog.hlsl — 解析距离雾 + 高度雾（降级 / Fallback 档，2026-12-03）
//
// 定位（与 Froxel 体积雾共用同一套参数，见 FrameResourceTypes.h 的 FogConstants）：
//   · 极轻量：纯 PS 内解析积分，**零额外 pass、零显存、零阴影采样** → 低端硬件的保底档；
//   · 关键作用之一：`HeightParams.w` = **最大可见距离**，它同时喂给 GPU 剔除
//     （`CullParams.gMaxViewDistance`）→ 雾"吞掉"的远处实例直接从绘制列表里消失，
//     远处 popping 被雾合理掩盖，间接绘制/环缓冲压力同步下降；
//   · 雾色应与天空盒/远裁剪色对齐，才能放心把可见距离压近（"无限远"错觉）。
//
// 用法（**本文件不声明 register 绑定**，避免与各 pass 已有的 cbuffer 抢槽）：
//   #include "Fog.hlsl"
//   cbuffer cbFog : register(b3) { FogParams gFog; };   // 用该 pass 空闲的 b 槽
//   ... color = ApplyAnalyticFog(gFog, color, worldPos);
//   槽位约定：lighting/sky → b3（各自空闲）；water 因 cbWater 占 b3 → 用 b4。
//   对应根签名参数由各 Renderer 自己声明，C++ 侧统一喂 FogManager::GetCBAddress()。
// ============================================================================
#ifndef FOG_HLSL
#define FOG_HLSL

// 与 C++ FogConstants（96B）逐字段一致（float4 对齐，HLSL 不会二次打包）
struct FogParams {
    float4 ColorDensity;   // rgb = 雾色（线性）；w = 基础密度 1/m
    float4 Distances;      // x = 起始距离；y = 终止距离；z = 高度基准 y；w = 高度衰减 1/m
    float4 HeightParams;   // x = 高度密度倍率；y = 太阳散射强度；z = 各向异性 g；w = 最大可见距离(0=禁用)
    float4 SunColor;       // rgb = 太阳散射色（线性）；w = 启用标志（>0.5 生效）
    float4 CameraPos;      // xyz = 世界相机位置；w = 预留
    float4 SunDirection;   // xyz = **指向光源**的单位方向；w = 预留
    /// 大气表面参数（2026-12-03 显式字段）：x = 地表湿润度；y = 闪电闪光倍率（1.0 = 无闪电）；z/w 预留
    float4 SurfaceParams;
    /// 贴地水雾：x = 高度带厚度 m；y = 密度（0 = 关闭）；z = 噪声世界尺度；w = 时间 s
    float4 MistParams;
    /// 第二层高度雾：x = 层密度 1/m；y = 层衰减 1/m（越大越贴地）；z = 层色偏移权重；w = 启用
    float4 MistLayerParams;
};

static const float kFogPi = 3.14159265359f;

// 与 Froxel 共用同一 HG 相位函数（归一化到 4π）
float FogPhaseHG(float cosTheta, float g)
{
    const float gg = g * g;
    const float denom = 1.0f + gg - 2.0f * g * cosTheta;
    return (1.0f - gg) / (4.0f * kFogPi * pow(max(denom, 1e-4f), 1.5f));
}

// ── 程序化值噪声（贴地水雾用；零纹理、零额外 pass）──
float FogHash21(float2 p)
{
    p = frac(p * float2(123.34f, 345.45f));
    p += dot(p, p + 34.345f);
    return frac(p.x * p.y);
}

float FogValueNoise(float2 p)
{
    const float2 i = floor(p);
    const float2 f = frac(p);
    const float2 s = f * f * (3.0f - 2.0f * f);
    const float a = FogHash21(i);
    const float b = FogHash21(i + float2(1.0f, 0.0f));
    const float c = FogHash21(i + float2(0.0f, 1.0f));
    const float d = FogHash21(i + float2(1.0f, 1.0f));
    return lerp(lerp(a, b, s.x), lerp(c, d, s.x), s.y);
}

// 前向声明：贴地水雾定义在本函数之后，但解析雾结尾要串它（顺序 = 距离雾 → 贴地水雾）
float3 ApplyGroundMist(FogParams fog, float3 color, float3 worldPos);

// 解析雾：返回已混合的 HDR 颜色。
//   光学厚度 ≈ 密度(高度加权) × 距离 × 距离淡出；T = exp(-τ)
//   颜色 = src*T + 雾色*(1-T) + 太阳前向散射*(1-T)
float3 ApplyAnalyticFog(FogParams fog, float3 color, float3 worldPos)
{
    // 距离雾关闭时，贴地水雾仍可独立生效（两者参数独立）
    if (fog.SunColor.w < 0.5f)
        return ApplyGroundMist(fog, color, worldPos);

    const float3 toEye = worldPos - fog.CameraPos.xyz;
    const float dist = max(length(toEye), 1e-3f);

    // 距离淡出：起始→终止线性放大（终止处 = 完全遮蔽，也对应剔除截断距离）
    const float distT = saturate((dist - fog.Distances.x) / max(fog.Distances.y - fog.Distances.x, 1e-3f));

    // ── 第一层：全局高度雾（指数衰减，基准高度以下不再变浓）──
    const float heightFactor = exp(-max(worldPos.y - fog.Distances.z, 0.0f) * fog.Distances.w);
    const float density = fog.ColorDensity.w * (0.5f + 0.5f * fog.HeightParams.x) * heightFactor;
    const float opticalDepth = density * dist * distT;

    // ── 第二层：贴地高度雾（衰减更快、更浓 → "地面浓、高处清晰"的分层）──
    //   两层各自贡献光学厚度与颜色权重；层色偏冷灰蓝，MistLayerParams.z 控制偏移量。
    float layerOD = 0.0f;
    float3 layerColor = fog.ColorDensity.rgb;
    if (fog.MistLayerParams.w > 0.5f)
    {
        const float layerFalloff = max(fog.MistLayerParams.y, 1e-4f);
        const float layerHeight = exp(-max(worldPos.y - fog.Distances.z, 0.0f) * layerFalloff);
        layerOD = fog.MistLayerParams.x * layerHeight * dist * distT;
        layerColor = lerp(fog.ColorDensity.rgb, fog.ColorDensity.rgb * float3(0.74f, 0.84f, 1.0f),
                          saturate(fog.MistLayerParams.z));
    }

    const float totalOD = opticalDepth + layerOD;
    const float transmittance = exp(-totalOD);
    // 两层颜色按光学厚度加权（层越浓越吃层色）
    const float3 mixedFogColor = lerp(layerColor, fog.ColorDensity.rgb, opticalDepth / max(totalOD, 1e-4f));

    // ── 太阳方向对雾色的影响（两者都只用点积，零额外通道）──
    //   逆光（视线指向太阳）：HG 相位 → 雾发亮发暖（廉价丁达尔）；
    //   背光：雾色向冷色偏移，避免"死板纯色"。
    const float cosTheta = dot(toEye / dist, fog.SunDirection.xyz);
    const float phase = FogPhaseHG(cosTheta, fog.HeightParams.z);
    float3 sunScatter = fog.SunColor.rgb * (fog.HeightParams.y * phase * (1.0f - transmittance) * 12.566f);

    const float backLit = saturate(-cosTheta);
    const float3 coolTint = mixedFogColor * float3(0.78f, 0.88f, 1.05f);
    float3 finalFogColor = lerp(mixedFogColor, coolTint, backLit * 0.35f);

    // ── 闪电闪光（2026-12-03）：WeatherManager → FogManager → `SurfaceParams.y`（1.0 = 无闪电）──
    //   雾色与太阳散射按倍率短暂提亮，让"闪电照亮整片雨幕"成立；不新增根参数/通道。
    const float flash = saturate(fog.SurfaceParams.y - 1.0f);
    if (flash > 0.0f)
    {
        finalFogColor *= (1.0f + flash * 1.5f);
        sunScatter *= (1.0f + flash * 2.0f);
    }

    const float3 fogged = color * transmittance + finalFogColor * (1.0f - transmittance) + sunScatter;
    // 顺序：距离/高度雾（两层）→ 贴地水雾噪声（近景薄雾叠在远处雾之上，路面"冒烟"感）
    return ApplyGroundMist(fog, fogged, worldPos);
}

// 贴地水雾（ground mist，2026-12-03）：近地高度带 × 近景衰减 × 程序化噪声滚动。
//   零额外 pass、零纹理；参数来自 FogConstants.MistParams（y = 0 时关闭）。
//   用途：让路面"冒烟"，与距离雾/雨丝衔接成完整雨天氛围。
float3 ApplyGroundMist(FogParams fog, float3 color, float3 worldPos)
{
    if (fog.MistParams.y <= 0.0f)
        return color;

    const float dist = max(length(worldPos - fog.CameraPos.xyz), 1e-3f);
    const float band = max(fog.MistParams.x, 0.05f);
    const float heightMask = saturate(1.0f - (worldPos.y - fog.Distances.z) / band); // 地面往上 band 米
    const float nearMask = saturate(1.0f - dist / max(fog.Distances.y * 0.25f, 1.0f)); // 只影响近景
    const float2 np = worldPos.xz * max(fog.MistParams.z, 1e-3f) +
                      float2(fog.MistParams.w * 0.11f, fog.MistParams.w * 0.07f);
    const float n = FogValueNoise(np) * 0.65f + FogValueNoise(np * 2.3f) * 0.35f;
    const float weight = saturate(heightMask * nearMask * n * fog.MistParams.y);
    return lerp(color, fog.ColorDensity.rgb * 1.15f, weight * 0.55f);
}

#endif // FOG_HLSL
