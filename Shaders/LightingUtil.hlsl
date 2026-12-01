//***************************************************************************************
// LightingUtil.hlsl - PBR 版本
//***************************************************************************************
//
// 光源计算大一统（2026-11-30）：
//   * 类型判别唯一依据 = Light.Type（0=Directional / 1=Point / 2=Spot）。
//     历史实现 ComputePBR 用 `if (L.FalloffEnd > 0.0f)` 推断类型，该约定已废弃——
//     方向光一旦携带 falloff（如 City 场景 Sun 的 1.0/30.0）就会被误判成点光源，
//     进而用 Position(0,0,0) 算距离 → 距离衰减截断为 0 → 方向光贡献恒 0。
//   * FalloffStart/FalloffEnd 保留，但只参与点光/聚光的衰减曲线，
//     不再承担任何类型判别职责（方向光侧由 C++ 统一置 0，含义为「未使用」）。
//   * 逐光源计算只有一条实现：ComputeDirectionalLightDeferred / ComputePointLightDeferred /
//     ComputeSpotLightDeferred，由 ComputeLightContribution 按 Type 分派；
//     原 ComputePBR 与 ComputeDirectionalLight/ComputePointLight/ComputeSpotLight 三个封装已删除。
//
//***************************************************************************************

#ifndef LIGHTING_UTIL_HLSL
#define LIGHTING_UTIL_HLSL

#define PI 3.14159265359f

struct Light
{
    float4 Strength;
    float4 Direction;
    float4 Position;
    float FalloffStart;
    float FalloffEnd;
    float SpotPower;
    float Range;
    float CastShadow;
    float ShadowBias;
    float ShadowMapIndex;
    float Type; // 0=Directional, 1=Point, 2=Spot
};

struct Material
{
    float4 BaseColor;  // offset 0-15
    float Metallic;    // offset 16-19
    float Roughness;   // offset 20-23
    float Ambient;     // offset 24-27
    float Alpha;       // offset 28-31
    float4 Emissive;   // offset 32-47
    float AlphaCutoff; // offset 48-51
    float Padding[3];  // offset 52-63
};

// 法线分布函数 (GGX/Trowbridge-Reitz)
float DistributionGGX(float3 N, float3 H, float roughness)
{
    float a = roughness * roughness;
    float a2 = a * a;
    float NdotH = max(dot(N, H), 0.0f);
    float NdotH2 = NdotH * NdotH;

    float nom = a2;
    float denom = (NdotH2 * (a2 - 1.0f) + 1.0f);
    denom = PI * denom * denom;

    return nom / denom;
}

// 几何函数 (Smith-Schlick-GGX)
float GeometrySchlickGGX(float NdotV, float roughness)
{
    float r = (roughness + 1.0f);
    float k = (r * r) / 8.0f;
    float nom = NdotV;
    float denom = NdotV * (1.0f - k) + k;
    return nom / denom;
}

float GeometrySmith(float3 N, float3 V, float3 L, float roughness)
{
    float NdotV = max(dot(N, V), 0.0f);
    float NdotL = max(dot(N, L), 0.0f);
    float ggx2 = GeometrySchlickGGX(NdotV, roughness);
    float ggx1 = GeometrySchlickGGX(NdotL, roughness);
    return ggx1 * ggx2;
}

// 菲涅尔函数 (Schlick近似)
float3 FresnelSchlick(float cosTheta, float3 F0)
{
    return F0 + (1.0f - F0) * pow(1.0f - cosTheta, 5.0f);
}

// 从金属度和反照率计算 F0
float3 GetF0(float3 albedo, float metallic)
{
    return lerp(0.04f, albedo, metallic);
}

// 方向光 PBR（延迟渲染专用，参数来自 G-buffer，不含 Material 结构体）
float3 ComputeDirectionalLightDeferred(Light light, float3 albedo, float metallic, float roughness, float3 N, float3 V)
{
    float3 L = -light.Direction;
    float NdotL = max(dot(N, L), 0.0f);
    float3 H = normalize(V + L);
    float NdotH = max(dot(N, H), 0.0f);
    float NdotV = max(dot(N, V), 0.0f);
    float3 radiance = light.Strength;
    float3 F0 = lerp(0.04f, albedo, metallic);
    float3 F = F0 + (1.0f - F0) * pow(1.0f - NdotH, 5.0f);
    float a = roughness * roughness;
    float a2 = a * a;
    float NdotH2 = NdotH * NdotH;
    float D = a2 / (3.14159f * (NdotH2 * (a2 - 1.0f) + 1.0f) * (NdotH2 * (a2 - 1.0f) + 1.0f));
    float k = (roughness + 1.0f) * (roughness + 1.0f) / 8.0f;
    float G = (NdotV / (NdotV * (1.0f - k) + k)) * (NdotL / (NdotL * (1.0f - k) + k));
    float3 specular = D * G * F / (4.0f * max(NdotV, 0.01f) * max(NdotL, 0.01f) + 0.0001f);
    float3 kD = (1.0f - F) * (1.0f - metallic);
    float3 diffuse = kD * albedo / 3.14159f;
    return (diffuse + specular) * radiance * NdotL;
}

// 点光源 PBR（延迟渲染专用）
float3 ComputePointLightDeferred(Light light, float3 albedo, float metallic, float roughness, float3 N, float3 V, float3 worldPos)
{
    float3 L = light.Position.xyz - worldPos;
    float dist = length(L);
    L /= dist;
    float atten = saturate((light.FalloffEnd - dist) / (light.FalloffEnd - light.FalloffStart));
    if (atten <= 0.0f)
        return 0.0f;

    float NdotL = max(dot(N, L), 0.0f);
    float3 H = normalize(V + L);
    float NdotH = max(dot(N, H), 0.0f);
    float NdotV_local = max(dot(N, V), 0.0f);
    float NdotH2 = NdotH * NdotH;
    float3 radiance = light.Strength * atten;
    float3 F0 = lerp(0.04f, albedo, metallic);
    float3 F = F0 + (1.0f - F0) * pow(1.0f - NdotH, 5.0f);
    float a = roughness * roughness;
    float a2 = a * a;
    float D = a2 / (3.14159f * (NdotH2 * (a2 - 1.0f) + 1.0f) * (NdotH2 * (a2 - 1.0f) + 1.0f));
    float k = (roughness + 1.0f) * (roughness + 1.0f) / 8.0f;
    float G = (NdotV_local / (NdotV_local * (1.0f - k) + k)) * (NdotL / (NdotL * (1.0f - k) + k));
    float3 specular = D * G * F / (4.0f * max(NdotV_local, 0.01f) * max(NdotL, 0.01f) + 0.0001f);
    float3 kD = (1.0f - F) * (1.0f - metallic);
    float3 diffuse = kD * albedo / 3.14159f;
    return (diffuse + specular) * radiance * NdotL;
}

// 聚光灯 PBR（延迟渲染专用）
float3 ComputeSpotLightDeferred(Light light, float3 albedo, float metallic, float roughness, float3 N, float3 V, float3 worldPos)
{
    float3 L = light.Position.xyz - worldPos;
    float dist = length(L);
    L /= dist;
    float3 spotDir = normalize(light.Direction.xyz);
    float cosAngle = max(dot(-L, spotDir), 0.0f);
    float spotCone = light.SpotPower > 0.0f ? pow(cosAngle, light.SpotPower) : 1.0f;
    if (spotCone <= 0.0f)
        return 0.0f;
    float atten = saturate((light.FalloffEnd - dist) / (light.FalloffEnd - light.FalloffStart));
    if (atten <= 0.0f)
        return 0.0f;

    float NdotL = max(dot(N, L), 0.0f);
    float3 H = normalize(V + L);
    float NdotH = max(dot(N, H), 0.0f);
    float NdotV_local = max(dot(N, V), 0.0f);
    float NdotH2 = NdotH * NdotH;
    float3 radiance = light.Strength * atten * spotCone;
    float3 F0 = lerp(0.04f, albedo, metallic);
    float3 F = F0 + (1.0f - F0) * pow(1.0f - NdotH, 5.0f);
    float a = roughness * roughness;
    float a2 = a * a;
    float D = a2 / (3.14159f * (NdotH2 * (a2 - 1.0f) + 1.0f) * (NdotH2 * (a2 - 1.0f) + 1.0f));
    float k = (roughness + 1.0f) * (roughness + 1.0f) / 8.0f;
    float G = (NdotV_local / (NdotV_local * (1.0f - k) + k)) * (NdotL / (NdotL * (1.0f - k) + k));
    float3 specular = D * G * F / (4.0f * max(NdotV_local, 0.01f) * max(NdotL, 0.01f) + 0.0001f);
    float3 kD = (1.0f - F) * (1.0f - metallic);
    float3 diffuse = kD * albedo / 3.14159f;
    return (diffuse + specular) * radiance * NdotL;
}

// ============================================================================
// 统一光源计算入口 —— 所有逐光源路径（延迟光照 / 水面 / 公告牌 / 探针捕获 /
// 地形 / 材质预览）共用，保证类型判别与 BRDF 只有一处实现。
//
// 分派依据：light.Type（唯一依据）
//   0 → Directional（无衰减，读 Direction）
//   1 → Point      （衰减读 FalloffStart/FalloffEnd，位置读 Position）
//   2 → Spot       （衰减 + 锥体，锥体指数读 SpotPower）
// 其它值按 Spot 处理（与 lighting.hlsl 的 else 分支保持一致）。
// ============================================================================
float3 ComputeLightContribution(Light light, float3 albedo, float metallic, float roughness,
                                float3 N, float3 V, float3 worldPos)
{
    [branch] if (light.Type == 0.0f)
    {
        return ComputeDirectionalLightDeferred(light, albedo, metallic, roughness, N, V);
    }
    else if (light.Type == 1.0f)
    {
        return ComputePointLightDeferred(light, albedo, metallic, roughness, N, V, worldPos);
    }
    else
    {
        return ComputeSpotLightDeferred(light, albedo, metallic, roughness, N, V, worldPos);
    }
}

#endif // LIGHTING_UTIL_HLSL
