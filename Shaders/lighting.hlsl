// lighting.hlsl — 延迟渲染光照 Pass
#include "LightingUtil.hlsl"

// 阴影比较采样器（ShadowSampling.hlsl 依赖此声明）
SamplerComparisonState gShadowSampler : register(s11);

#include "ShadowSampling.hlsl"

// 解析雾（距离 + 高度 + 太阳前向散射，2026-12-03）：b3 cbFog，由 FogManager 每帧上传。
//   sky.hlsl / water.hlsl 复用同一份头文件，保证三处雾参数与观感完全一致。
#include "Fog.hlsl"

// 雾参数：本 pass 的 b3 空闲（b1=cbPass、b2=cbLights），根签名 slot 13 绑定
// `FogManager::GetCBAddress()`；解析雾参数与剔除截断距离同源（见 FogManager.h）。
cbuffer cbFog : register(b3)
{
    FogParams gFog;
};

cbuffer cbPass : register(b1)
{
    row_major float4x4 gView;
    row_major float4x4 gProj;
    row_major float4x4 gViewProj;
    row_major float4x4 gInvView;
    row_major float4x4 gInvProj;
    row_major float4x4 gInvViewProj;
    row_major float4x4 gPrevViewProj;
    float3 gCameraPos;
    float gTotalTime;
    float gDeltaTime;
    float gNearPlane;
    float gFarPlane;
    float gAspectRatio;
    uint gFrameCount;
    float4 gPad[3];
}

cbuffer cbLights : register(b2)
{
    Light gLights[256];
    float4 gAmbientLight;
    uint gNumDirLights;
    uint gNumPointLights;
    uint gNumSpotLights;
    //   gHasShadow >0.5 → 采样 gShadowParams/gShadowMaps（无阴影系统时跳过，避免根参数未绑定 → GBV #935）
    // 默认纹理（SSAO→white2D 采样 .r=1、EnvMap→blackCube 采样=0），着色器直采，无需标志分支
    float gHasShadow;
    uint gLightsPad[4];
}

Texture2D gAlbedoRT : register(t20);
Texture2D gNormalRT : register(t21);
Texture2D gMaterialRT : register(t22);
Texture2D gWorldPosRT : register(t23); // 仅占位（保持描述符表/根签名对齐），PS 不采样；
                                       // 世界坐标由 PS 内 L97-100 从 gDepthMap + gInvViewProj 重建
Texture2D gEmissiveRT : register(t24);
Texture2D gDepthMap : register(t25); // 主相机深度（2026-08-13：worldPos 深度重建——标准延迟光照，光照 PASS 输入主深度）
Texture2D gSsaoMap : register(t16);

SamplerState gSamplerPointClamp : register(s3);

// 环境反射贴图（从天空盒产生）
TextureCube gEnvMap : register(t10);
SamplerState gEnvSampler : register(s10);

// 动态反射探针 Cubemap Array
TextureCubeArray gReflectionCubemapArray : register(t15);

// 环境反射（延迟渲染专用，支持反射探针 Cubemap Array 与天空盒回退）
float3 ComputeEnvironmentReflectionDeferred(float3 reflectDir, float3 albedo, float metallic, float roughness, float3 N, float3 V, uint probeIndex)
{
    float3 reflection = 0;
    // 2026-12-02 修复（GBV #935 ROOT_ARGUMENT_UNINITIALIZED @ Root Parameter 9 / lighting.hlsl(64)）：
    //   上层用 `probeIndex = UINT32_MAX` 表示"无反射探针"，但这里只判 `> 0` → UINT32_MAX 也进了
    //   cubemap array 分支 → 采样未绑定的 t15 表 → GBV 报未初始化根参数。
    if (probeIndex > 0 && probeIndex != 0xFFFFFFFFu)
        reflection = gReflectionCubemapArray.Sample(gEnvSampler, float4(reflectDir, probeIndex - 1)).rgb;
    else
        reflection = gEnvMap.Sample(gEnvSampler, reflectDir).rgb; // 2026-08-10：直采——无天空盒时 gEnvMap 为 blackCube fallback（采样=0 无反射）
    float3 F0 = lerp(0.04f, albedo, metallic);
    float NdotV = max(dot(N, V), 0.0f);
    float3 fresnel = F0 + (1.0f - F0) * pow(1.0f - NdotV, 5.0f);
    return reflection * fresnel * (1.0f - roughness * 0.5f);
}

struct QuadOut
{
    float4 PosH : SV_POSITION;
    float2 UV : TEXCOORD;
};

QuadOut VS(uint vertexID : SV_VertexID)
{
    QuadOut v;
    float2 uv = float2(vertexID & 1, (vertexID >> 1) & 1);
    v.UV = float2(uv.x, 1.0f - uv.y);
    v.PosH = float4(uv * 2.0f - 1.0f, 0.0f, 1.0f);
    return v;
}

float4 PS(QuadOut pin) : SV_Target
{
    float3 albedo = gAlbedoRT.Sample(gSamplerPointClamp, pin.UV).rgb;
    float3 N = normalize(gNormalRT.Sample(gSamplerPointClamp, pin.UV).xyz * 2.0f - 1.0f);
    float4 mat = gMaterialRT.Sample(gSamplerPointClamp, pin.UV);
    float metallic = mat.r, roughness = mat.g, ao = mat.b;

    // NDC 坐标（UV→[-1,1] Y 翻转 + 深度 z∈[0,1]）经 gInvViewProj 逆变换 → 世界坐标。
    // 替代 gWorldPosRT 读取（保留声明兼容，半精度 RT 精度有限 + 标准做法需深度输入）
    // 注意：湿润/涟漪要用 worldPos.xz，因此**世界坐标重建必须排在这两个效果之前**。
    float depth = gDepthMap.Sample(gSamplerPointClamp, pin.UV).r;
    float4 ndc = float4(pin.UV.x * 2.0f - 1.0f, 1.0f - pin.UV.y * 2.0f, depth, 1.0f);
    float4 worldPosH = mul(ndc, gInvViewProj);
    float3 worldPos = worldPosH.xyz / worldPosH.w;
    float3 V = normalize(gCameraPos - worldPos);

    // ── 雨天湿润（2026-12-03）──
    //   只对"朝上"的表面生效（世界法线 Y）——路面/广场/屋顶会湿，墙面基本不受影响。
    //   wetness 走 `cbFog.SurfaceParams.x`（2026-12-03 起是**显式字段**，不再借用 CameraPos.w）；
    //   该 CB 已绑在光照 pass 的 b3，不必为湿润再开一套 CB/根参数。
    //   效果：湿表面 roughness 大幅降低（高光拉长、反射变强）+ albedo 略压暗（湿沥青/湿石材观感）。
    {
        const float wetness = saturate(gFog.SurfaceParams.x);
        if (wetness > 0.001f)
        {
            const float upness = smoothstep(0.55f, 0.90f, saturate(N.y));
            const float w = wetness * upness;
            roughness = lerp(roughness, 0.08f, w);
            albedo *= lerp(1.0f, 0.72f, w);
            metallic = lerp(metallic, max(metallic, 0.12f), w);

            // ── 积水遮罩（Puddles，2026-12-03）──
            //   程序化：世界 XZ 两层噪声混合 → smoothstep 阈值化成"成片水洼"（不是均匀湿润）。
            //   水洼区：roughness 压到镜面级、去金属感、albedo 更暗更青（水色）；涟漪幅度随后放大。
            //   无需纹理资产；斑块尺度用常量，**阈值来自雾常量 `SurfaceParams.z`**
            //   （2026-12-03 P2-1：由 `sceneEnvironment.weather.puddleThreshold` 驱动，越大积水越少）。
            float puddle = 0.0f;
            {
                const float2 pp = worldPos.xz * 0.11f; // 斑块尺度：约 9 米一片
                const float pn =
                    FogValueNoise(pp) * 0.65f + FogValueNoise(pp * 2.7f + float2(13.7f, 7.3f)) * 0.35f;
                const float lo = gFog.SurfaceParams.z; // 积水阈值（WeatherManager → FogManager）
                puddle = smoothstep(lo, lo + 0.12f, pn) * w;
                if (puddle > 0.001f)
                {
                    roughness = lerp(roughness, 0.015f, puddle);
                    metallic = lerp(metallic, 0.0f, puddle);
                    albedo = lerp(albedo, albedo * 0.5f + float3(0.015f, 0.02f, 0.025f), puddle);
                }
            }

            // ── 雨天涟漪（2026-12-03）：湿表面上的程序化扩散环 → 扰动法线 ──
            //   零额外 pass、零纹理：按世界 XZ 分格（每格随机相位），格内生成向外扩散的环，
            //   用环的径向梯度轻微推动法线 → 高光/反射随时间"跳动"，雨滴打在水面的感觉。
            //   时间用 cbFog.MistParams.w（与贴地水雾共用同一时钟）；**水洼区幅度放大**（水面更活）。
            {
                const float t = gFog.MistParams.w;
                const float2 p = worldPos.xz * 1.4f; // 密度：约 1.4 个涟漪/米
                const float2 cell = floor(p);
                const float2 local = frac(p) - 0.5f;
                const float rnd = frac(sin(dot(cell, float2(12.9898f, 78.233f))) * 43758.5453f);
                const float phase = frac(t * 0.85f + rnd);
                const float r = length(local);
                // 环：正弦波 × 径向衰减 × 相位淡出（越接近寿命末端越弱）
                const float ring = sin(r * 26.0f - phase * 6.2831853f) * exp(-r * 5.0f) * (1.0f - phase);
                const float2 grad = (r > 1e-4f ? local / r : float2(0.0f, 0.0f)) * ring;
                const float rippleAmp = 0.30f * w * (1.0f + puddle * 1.8f);
                N = normalize(N + float3(grad.x, 0.0f, grad.y) * rippleAmp);
            }
        }
    }

    float ssao = gSsaoMap.SampleLevel(gSamplerPointClamp, pin.UV, 0.0f).r;
    float3 ambient = gAmbientLight.xyz * gAmbientLight.w * albedo * ao * ssao;
    float3 direct = 0;

    uint totalLights = gNumDirLights + gNumPointLights + gNumSpotLights;
    for (uint i = 0; i < totalLights; ++i)
    {
        Light light = gLights[i];
        float3 lightContrib = 0;

        [branch] if (light.Type == 0) // Directional
        {
            lightContrib = ComputeDirectionalLightDeferred(light, albedo, metallic, roughness, N, V);
            if (light.CastShadow > 0.5f && gHasShadow > 0.5f)
                lightContrib *= SampleShadow(light, worldPos, N);
        }
        else if (light.Type == 1) // Point
        {
            lightContrib = ComputePointLightDeferred(light, albedo, metallic, roughness, N, V, worldPos);
            if (light.CastShadow > 0.5f && gHasShadow > 0.5f)
                lightContrib *= SampleShadow(light, worldPos, N);
        }
        else // Spot
        {
            lightContrib = ComputeSpotLightDeferred(light, albedo, metallic, roughness, N, V, worldPos);
            if (light.CastShadow > 0.5f && gHasShadow > 0.5f)
                lightContrib *= SampleShadow(light, worldPos, N);
        }

        direct += lightContrib;
    }

    // 环境反射（由 G-buffer Material.a 编码的 probeIndex 控制）
    uint probeIndex = (uint)(mat.a * 255.0f);
    float3 reflection = ComputeEnvironmentReflectionDeferred(reflect(-V, N), albedo, metallic, roughness, N, V, probeIndex);

    // 自发光（G-buffer Emissive 通道，HDR，不参与光照直接叠加）
    float3 emissive = gEmissiveRT.Sample(gSamplerPointClamp, pin.UV).rgb;

    // 解析雾（距离 + 高度 + 太阳前向散射）：在 HDR 空间直接合成到最终颜色。
    //   参数来自 b3 cbFog（FogManager 每帧上传）；`gFogSunColor.w < 0.5` 时原样返回（雾关闭）。
    //   与"雾距离 = 剔除截断距离"配套：雾把远端吃掉，剔除把远端实例裁掉（CullParams.gMaxViewDistance）。
    float3 finalColor = ambient + direct + reflection + emissive;
    finalColor = ApplyAnalyticFog(gFog, finalColor, worldPos);
    return float4(finalColor, 1.0f);
}
