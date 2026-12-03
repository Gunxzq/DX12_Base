// ============================================================================
// VolumetricFog.hlsl — Froxel 体积雾共享参数与工具函数（2026-12-03）
//
// 方案（现代 / DX12 时代做法，对齐 UE4.16+ Physically Based Volumetric Fog 的简化版）：
//   ① 注入 CS：逐 froxel 计算介质——高度密度 + 距离淡出 → 消光；太阳单次散射用
//      解析 Henyey-Greenstein 相位函数 + 方向光阴影可见性（阴影图 Load 手比较，无采样器）；
//   ② 积分 CS：沿 Z（视深度）前向累加 → (inscatterRGB, transmittance)；
//   ③ 合成 PS：全屏，按像素世界距离映射到 froxel Z，三线性采样 LUT，
//      用两次混合（乘法 *= T，加法 += inscatter）直接改 HDR 场景色——**不需要拷贝场景色**。
//
// froxel 网格：XY = 屏幕 UV 的固定分辨率，Z = **对数分布的视深度切片**（近疏远密），
//   因此单元在屏幕空间是均匀的、在深度上近似等距——这是 froxel 方案能"一处算、全屏用"的关键。
//
// 与既有链路的顺序：Transparent / PostProcess(天空) 之后、TAA 之前（HDR 空间），
//   这样雾会被 TAA 抗锯齿、被 Bloom/Tonemap 统一处理。
// ============================================================================
#ifndef VOLUMETRIC_FOG_HLSL
#define VOLUMETRIC_FOG_HLSL

cbuffer FroxelFogParams : register(b0)
{
    row_major float4x4 gInvViewProj; // 视锥反投影（世界坐标重建）
    float4 gCameraPos;               // xyz = 世界相机位置；w = 近平面
    float4 gSunDirIntensity;         // xyz = **指向光源**的单位方向；w = 太阳辐照强度
    float4 gSunColorAniso;           // rgb = 太阳颜色（线性）；w = HG 各向异性 g
    float4 gMedium;                  // x=基础密度 1/m；y=高度基准；z=高度衰减 1/m；w=距离淡出距离 m
    float4 gFroxelDimNear;           // xy=froxel 宽高；z=切片数；w=最近切片距离 m
    float4 gFroxelFarShadow;         // x=最远切片距离 m；y=阴影强度 0..1；z=阴影纹素尺寸；w=启用标志
    row_major float4x4 gLightViewProj; // 方向光阴影矩阵（注入时算光空间 uv）
};

static const float kPi = 3.14159265359f;

// ── Z 切片 <-> 世界距离（对数分布：近处分辨率高，远处覆盖广）──
float SliceToDistance(float slice)
{
    const float nearD = gFroxelDimNear.w;
    const float farD = gFroxelFarShadow.x;
    const float t = saturate(slice / max(gFroxelDimNear.z, 1.0f));
    return nearD * pow(max(farD, nearD + 1e-3f) / max(nearD, 1e-3f), t);
}

float DistanceToSlice(float dist)
{
    const float nearD = gFroxelDimNear.w;
    const float farD = gFroxelFarShadow.x;
    const float ratio = max(farD, nearD + 1e-3f) / max(nearD, 1e-3f);
    return (log(max(dist, nearD) / max(nearD, 1e-3f)) / log(ratio)) * max(gFroxelDimNear.z, 1.0f);
}

// ── 高度密度：指数衰减（earth-like），返回相对密度系数 ──
float HeightDensityFactor(float worldY)
{
    const float falloff = max(gMedium.z, 1e-5f);
    return exp(-(worldY - gMedium.y) * falloff);
}

// ── 距离淡出：让雾在 far slice 前平滑收敛到 0，避免"雾墙"硬边 ──
float DistanceFade(float dist)
{
    const float fade = gMedium.w;
    if (fade <= 0.0f)
        return 1.0f;
    const float farD = gFroxelFarShadow.x;
    return saturate((farD - dist) / max(fade, 1e-3f));
}

// ── Henyey-Greenstein 相位函数（归一化到 4π）：前向散射为主 ──
float PhaseHG(float cosTheta, float g)
{
    const float gg = g * g;
    const float denom = 1.0f + gg - 2.0f * g * cosTheta;
    return (1.0f - gg) / (4.0f * kPi * pow(max(denom, 1e-4f), 1.5f));
}

// ── 世界坐标重建（反向 Z：near=1 / far=0；与 lighting.hlsl 同口径）──
float3 ReconstructWorldPos(float2 uv, float depth)
{
    float4 ndc = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f);
    float4 world = mul(ndc, gInvViewProj);
    return world.xyz / max(world.w, 1e-6f);
}

// ── 从 froxel(x,y) 得到该列的世界视线方向（近平面点 - 相机）──
float3 ViewRayDirection(float2 uvFroxel)
{
    float3 nearPoint = ReconstructWorldPos(uvFroxel, 1.0f); // 反向 Z：近平面 = 1
    return normalize(nearPoint - gCameraPos.xyz);
}

#endif // VOLUMETRIC_FOG_HLSL
