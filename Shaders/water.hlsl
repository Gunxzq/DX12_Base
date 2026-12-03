// water.hlsl - 水面着色器（材质槽模式）
#include "Common_PBR.hlsl"

// 解析雾（2026-12-03）：水面是唯一透明几何 → 必须单独加雾，否则远处的"雾中水面"会露出清晰边缘。
//   本 pass 的 b3 被 cbWater 占用，故雾常量放 b4（根签名 slot 11）。
#include "Fog.hlsl"
cbuffer cbFog : register(b4)
{
    FogParams gFog;
};

// 水纹理通过材质系统的纹理堆访问，不再使用硬编码 t0

// 场景深度（岸线渐隐用，根签名 slot 7 绑定，D32→R32_FLOAT SRV）
Texture2D gSceneDepth : register(t11);

// HZB（水面反射层级粗判定，根签名 slot 8 绑定——HzbManager 全链 SRV；2026-08-12：
// ray 深度 >= HZB 最远面 = 候选命中（HZB 存 max，粗 mip 大步跳过空区域），
// 命中后 gSceneDepth t11 精确复核防"偷看"）
Texture2DArray<float> gHzb : register(t12); // HZB 数组视图（HzbManager 统一数组形态；废弃路径用 slice 0）
// 预水场景颜色快照（水面反射交点采样，根签名 slot 9 绑定——画水前从 SceneColor 拷贝，不含水，
// 断开自反馈回响；2026-08-12）
Texture2D gSceneColor : register(t13);
// SSR 反射图（半分辨率，根签名 slot 10 绑定——SsrManager 生成：RGB 反射色 + A 命中掩码，
// RenderPhase::SSR 在 Lighting 后生成；水采样替换内嵌步进，2026-08-12）
Texture2D gSsrReflection : register(t14);

// NDC 深度 → 线性 view-space Z（DX 透视投影：z/w，负数越远越负）
// ps_5_1 不支持 lambda，用文件级辅助函数
float LinearDepthFromNDC(float2 ndcXY, float ndcZ)
{
    float4 p = mul(float4(ndcXY, ndcZ, 1.0f), gInvProj);
    return p.z / p.w;
}

// ========================================================================
// HZB 水面反射（简化 SSR，2026-08-12）：屏幕空间层级步进找反射交点
//
// 反射方向 R 在屏幕空间逐步前进：每步用 HZB（gHzb mip 链）做层级粗判定——
// ray 深度 >= HZB 最远面 = 候选命中（HZB 存 max，粗 mip 大步跳过空区域），
// 再用 gSceneDepth 精确深度验证（防 HZB max 归约"偷看"被遮挡物体 → 层层叠叠）。
// 四项要点：
//   ① 层级步进：前 8 步细 mip（mip0/1）精确定位近反射，后 8 步粗 mip 大步覆盖远处
//   ② 深度验证：|rayDepth - exactDepth| < 阈值 = ray 落在真实表面 → 最终命中
//      （HZB 粗判定后精确复核，防"偷看"）
//   ③ 掠射角回退：反射方向与视线接近平行（水面边缘）→ 步进退化，直接回退天空盒
//   ④ 俯仰角稳定：反射距离按 NdotV 缩放——俯仰角大（NdotV 小）缩短步进距离，
//      减少大步穿越屏幕导致的反射内容剧烈变化
// 采样源 gSceneColor = 预水快照（画水前从 SceneColor 拷贝，不含水——断开自反馈回响）
// ========================================================================
// ⚠️ 已废弃（2026-11-30 Reversed-Z 迁移后确认）：本函数全仓【无调用者】——水面已改为采样
//    SSR 反射图（gSsrReflection，见下方 PS）；内部 `hzbDepth < 0.999f`、`exactDepth < 0.999f`
//    等判断是正常 Z 时代语义，与当前 Reversed-Z（近=1 远=0）不再一致，HZB 亦已改 min 归约。
//    保留仅为历史参考；物理删除待独立一次机械清理（git 有完整历史）。
float3 HZBScreenSpaceReflection(float3 worldPos, float3 R)
{
    // ③ 掠射角回退：水面法线向上 (0,1,0)，NdotV 小 = 视线几乎平行水面 → 反射退化
    float3 V = normalize(gCameraPos - worldPos);
    float NdotV = saturate(dot(float3(0.0f, 1.0f, 0.0f), V));
    if (NdotV < 0.15f)
        return 0.0f; // 掠射 → 回退天空盒环境反射

    // 起点（水面像素世界位置）→ 屏幕 UV
    float4 clipStart = mul(float4(worldPos, 1.0f), gViewProj);
    if (clipStart.w <= 0.0f)
        return 0.0f;
    float2 uv0 = clipStart.xy / clipStart.w * 0.5f + 0.5f;

    // ④ 俯仰角稳定：反射距离随 NdotV 缩放（掠射/俯仰大 → 短距，步进稳定）
    float maxDist = 200.0f * (0.3f + 0.7f * NdotV);

    // 反射终点（worldPos + R * maxDist）→ 屏幕方向
    float4 clipEnd = mul(float4(worldPos + R * maxDist, 1.0f), gViewProj);
    if (clipEnd.w <= 0.0f)
        return 0.0f;
    float2 uvEnd = clipEnd.xy / clipEnd.w * 0.5f + 0.5f;
    float2 dirUV = uvEnd - uv0;

    const uint kSteps = 16;
    float tPrev = 0.0f; // 上一步 t（二分细化区间起点）
    for (uint i = 1; i <= kSteps; ++i)
    {
        float t = (float)i / (float)kSteps;
        float2 uv = uv0 + dirUV * t;
        if (any(uv < 0.0f) || any(uv > 1.0f))
            break; // 出屏幕 → 无交点（回退天空盒）

        // 该步 ray 世界位置 → 深度（NDC z，0=近 1=远）
        float4 clipRay = mul(float4(worldPos + R * maxDist * t, 1.0f), gViewProj);
        if (clipRay.w <= 0.0f)
            break;
        float rayDepth = clipRay.z / clipRay.w;

        // ① HZB 层级粗判定：选 mip（前 8 步细 mip0/1 精确定位，后 8 步粗 mip 大步覆盖）
        //    ray 深度 >= HZB 最远面 → 候选命中（ray 穿过了该区域表面）；非天空（< 0.999）
        uint mip = (i <= 8) ? 0u : 1u;
        float hzbDepth = gHzb.SampleLevel(gSamplerPointClamp, float3(uv, 0.0f), mip).r;
        if (rayDepth >= hzbDepth && hzbDepth < 0.999f)
        {
            // ② 深度验证：HZB max 归约会"偷看"被遮挡物体（层层叠叠主因），
            //    用全分辨率 gSceneDepth 精确复核——|rayDepth - exactDepth| 小 = 真实表面
            float exactDepth = gSceneDepth.SampleLevel(gSamplerPointClamp, uv, 0).r;
            if (abs(rayDepth - exactDepth) < 0.05f && exactDepth < 0.999f)
            {
                // ③ 二分细化（方案 C，2026-08-12）：在 [tPrev, t] 之间二分 3 次，
                //    按 rayM >= exactM 收缩区间定位精确交点（消除均匀步进的层次感）
                float t0 = tPrev, t1 = t;
                for (uint b = 0; b < 3; ++b)
                {
                    float tm = 0.5f * (t0 + t1);
                    float2 uvM = uv0 + dirUV * tm;
                    if (any(uvM < 0.0f) || any(uvM > 1.0f))
                        break;
                    float4 clipM = mul(float4(worldPos + R * maxDist * tm, 1.0f), gViewProj);
                    if (clipM.w <= 0.0f)
                        break;
                    float rayM = clipM.z / clipM.w;
                    float exactM = gSceneDepth.SampleLevel(gSamplerPointClamp, uvM, 0).r;
                    // 保持 t0 未穿透（ray < exact）、t1 已穿透（ray >= exact）
                    if (rayM >= exactM)
                        t1 = tm;
                    else
                        t0 = tm;
                }
                float tHit = 0.5f * (t0 + t1);
                float2 uvHit = uv0 + dirUV * tHit;
                float4 clipHit = mul(float4(worldPos + R * maxDist * tHit, 1.0f), gViewProj);
                float rayHit = clipHit.z / clipHit.w;
                float exactHit = gSceneDepth.SampleLevel(gSamplerPointClamp, uvHit, 0).r;
                if (abs(rayHit - exactHit) < 0.05f && exactHit < 0.999f)
                    return gSceneColor.SampleLevel(gSamplerLinearClamp, uvHit, 0).rgb;
                return 0.0f; // 细化后不满足 → 回退天空盒（防层次感）
            }
        }
        tPrev = t; // 更新上一步（仅未命中时前进）
    }
    return 0.0f; // 未命中 → 回退天空盒环境反射
}

cbuffer cbWater : register(b3)
{
    float gTime;                  // 时间
    float gWaveAmplitude;         // 波幅
    float gWaveFrequency;         // 波频
    float gWaveSpeed;             // 波速
    float gRefractionStrength;    // 折射强度
    float gFresnelPower;          // 菲涅尔功率
    float gFoamIntensity;         // 泡沫强度
    uint gReflectionTextureIndex; // 反射纹理索引
    uint gRefractionTextureIndex; // 折射纹理索引
    uint gDepthTextureIndex;      // 深度纹理索引
    uint gNormalTextureIndex;     // 法线纹理索引
    float gFadeRange;             // 岸线渐隐距离（深度空间，gPad1 复用）
    float gUVTiling;              // 世界 UV 平铺（worldPos.xz * gUVTiling，纹理跨块连续）
    float gPad2;                  // 填充
    float gPad3;                  // 填充
    float gPad4;                  // 填充（16 字段 = 64B，对齐 C++ WaterConstants）
}

struct VertexIn
{
    float3 PosL : POSITION;
    float3 NormalL : NORMAL;
    float3 TangentL : TANGENT;
    float2 TexCoord : TEXCOORD;
};

struct VertexOut
{
    float4 PosH : SV_POSITION;
    float3 WorldPos : POSITION;
    float3 WorldNormal : NORMAL;
    float3 WorldTangent : TANGENT;
    float2 TexCoord : TEXCOORD;
};

VertexOut VS(VertexIn vin)
{
    VertexOut vout;

    // 波形必须使用世界坐标（同一世界位置在任何水块上算出一致的位移，
    // 否则多块水面边界相位断裂 → 运行时缝隙）。先算世界坐标再求波形。
    float4 worldPos = mul(float4(vin.PosL, 1.0f), gWorld);

    float time = gTotalTime * gWaveSpeed;

    float y = 0.0f;
    y += sin(worldPos.x * gWaveFrequency + time) * cos(worldPos.z * gWaveFrequency * 0.8f + time * 0.7f) * gWaveAmplitude;
    y += sin(worldPos.x * gWaveFrequency * 2.0f - time * 1.3f) * 0.3f * gWaveAmplitude;
    y += cos(worldPos.z * gWaveFrequency * 1.5f + time * 0.9f) * 0.2f * gWaveAmplitude;
    y += sin((worldPos.x * 0.5f + worldPos.z * 0.5f) * gWaveFrequency * 1.2f + time * 1.1f) * 0.15f * gWaveAmplitude;

    float3 posL = vin.PosL;
    posL.y += y;

    worldPos = mul(float4(posL, 1.0f), gWorld);
    vout.WorldPos = worldPos.xyz;
    vout.PosH = mul(worldPos, gViewProj);

    float3 normalL = vin.NormalL;
    normalL.y += y * 0.5f;
    vout.WorldNormal = normalize(mul(normalL, (float3x3)gWorldInvTrans));
    vout.WorldTangent = normalize(mul(vin.TangentL, (float3x3)gWorld));
    // 世界坐标 UV（跨块连续——同一世界位置在任何水块上采样到相同纹素，
    // 对齐波形世界坐标；gUVTiling 控制平铺密度，纹理 WRAP 平铺不受块边界影响）
    vout.TexCoord = worldPos.xz * gUVTiling;

    return vout;
}

float4 PS(VertexOut pin) : SV_Target
{
    MaterialData matData = gMaterialData[gMaterialIndex];

    // 岸线深度渐隐（UE DepthFade 同款）：采样场景深度，浅水区透明度衰减
    // gFadeRange <= 0 时禁用（不绑定深度 SRV 的降级路径）
    //
    // 深度缓冲是 NDC 深度（1/z 非线性，远处≈1、近处≈0），直接用差值计算水深
    // 会在远距离被压缩失真（水底/地面深度差极小 → shoreFade 恒满）。必须先经
    // gInvProj 还原为线性 view-space Z 再求差（对齐 UE DepthFade 线性化）。
    float shoreFade = 1.0f;
    [branch] if (gFadeRange > 0.0f)
    {
        uint sw, sh;
        gSceneDepth.GetDimensions(sw, sh);
        float2 depthUV = pin.PosH.xy / float2(float(sw), float(sh));
        float2 ndcXY = depthUV * 2.0f - 1.0f;

        float sceneDepth = gSceneDepth.Sample(gSamplerPointClamp, depthUV).r;
        float sceneLinear = LinearDepthFromNDC(ndcXY, sceneDepth);
        float waterLinear = LinearDepthFromNDC(ndcXY, pin.PosH.z);
        // 水深 = |场景线性深度 - 水面线性深度|（水面在场景上方时场景更远，取绝对值）
        float waterDepth = abs(sceneLinear - waterLinear);
        shoreFade = saturate(waterDepth / gFadeRange);
    }

    float2 texCoord = pin.TexCoord;
    texCoord.x += gTotalTime * 0.1f;
    texCoord.y += gTotalTime * 0.05f;

    // 材质纹理通过 gTextureMaps[] 采样（与 PBR 着色器一致）
    float4 texColor = 1.0f;
    [branch] if (matData.BaseColorTexIndex != 0xFFFFFFFF)
        texColor = gTextureMaps[matData.BaseColorTexIndex].Sample(gSamplerAnisotropicWrap, texCoord);
    float3 albedo = matData.BaseColor.rgb * texColor.rgb;
    float metallic = matData.Metallic;
    float roughness = matData.Roughness;
    float ao = matData.Ambient;
    float3 emissive = matData.Emissive.rgb * matData.Emissive.w;

    float3 N = normalize(pin.WorldNormal);
    float3 V = normalize(gCameraPos - pin.WorldPos);

    Material mat;
    mat.BaseColor = float4(albedo, matData.BaseColor.a);
    mat.Metallic = metallic;
    mat.Roughness = roughness;
    mat.Ambient = ao;
    mat.Emissive = float4(emissive, 1.0f);
    mat.Alpha = matData.Alpha;
    mat.AlphaCutoff = matData.AlphaCutoff;

    float3 ambient = gAmbientLight.xyz * gAmbientLight.w * albedo * ao;

    float3 directLight = 0;
    uint totalLights = gNumDirLights + gNumPointLights + gNumSpotLights;
    for (uint i = 0; i < totalLights; ++i)
        directLight += ComputeLightContribution(gLights[i], albedo, metallic, roughness, N, V, pin.WorldPos);
    // 方案 A（2026-08-12）：反射方向用固定水面法线 (0,1,0) 做镜像反射——不用扰动法线 N
    // （VS 波形扰动 normalL.y += y*0.5 使 N 偏离竖直 → R 非镜像 → 反射内容扭曲成"纹理复制"）。
    // 波浪扭曲通过采样 UV 偏移叠加（gUVTiling 时序偏移，L195），不污染反射方向
    float3 R = reflect(-V, float3(0.0f, 1.0f, 0.0f));
    float3 reflection = ComputeEnvironmentReflection(R, albedo, metallic, roughness, N, V);
    // SSR 反射图采样【已停用（2026-12-01）】：水面反射需要特殊处理——SSR 在水面屏幕区域拿到的
    // 是水下地面数据（水面单 RTV + DepthWriteMask=ZERO + SSR 在 Transparent 之前），
    // 因此在"按水面自身法线/深度重算"的方案落地前，水面先退回纯环境（天空盒）反射，
    // 避免与其它表面的 SSR 合成互相干扰。恢复方式：#if 0 改回 #if 1（代码保持原样，仅编译期关闭）。
#if 0
    // SSR 反射图采样（2026-08-12 替换内嵌 HZB 步进）：RenderPhase::SSR 已在 Lighting 后生成
    // 半分辨率反射图（gSsrReflection：RGB=反射色 + A=命中掩码）。命中 → 反射色覆盖天空盒；
    // 未命中（A<1）→ 按 (1-A) 保留天空盒环境反射（屏幕外补偿，降级路径）。
    // 2026-12-01：反射图已有 mip 链（SsrMip.cs.hlsl 逐级降采样），粗糙度 → 层级选层。
    // P3：反射图半分辨率 2×2 平均平滑（全分辨率水采样半分辨率反射图，单点采样放大后块状）
    {
        // 大型引擎参数（2026-08-12 修正）：水面物理接近镜面——SSR 权重**不依赖材质 roughness**。
        // 原实现用 `ssrMask = (roughness < 0.4f)` 阈值拒绝，但水面材质未显式配置时 roughness≥0.4
        // → ssrMask=0 → ssrWeight=0 → 水完全无倒影（用户反馈根因）。改为：命中掩码 × 镜面常数。
        const float kWaterRoughness = 0.05f; // 水面镜面粗糙度（低粗糙度 → 强反射）

        // 4 参 GetDimensions（mip, out w, out h, out levels）——取整链层级数用于选层
        float ssrW = 0.0f, ssrH = 0.0f, ssrLevels = 1.0f;
        gSsrReflection.GetDimensions(0, ssrW, ssrH, ssrLevels);
        const float ssrMip = saturate(kWaterRoughness) * max(ssrLevels - 1.0f, 0.0f);

        // 反射图采样必须用【屏幕空间 UV】——不能用 pin.TexCoord（世界平铺 UV，L194 worldPos.xz*gUVTiling，
        // WRAP 无限平铺）：用它采样屏幕空间反射图完全错位 → 掩码 0 → 水面无效果（2026-08-12 根因修复）。
        // 屏幕 UV 从 SV_Position 计算（对齐岸线渐隐 L214 模式）：PosH 全分辨率像素 / 全分辨率尺寸（= 反射图×2）
        float2 screenUV = pin.PosH.xy / float2(ssrW * 2.0f, ssrH * 2.0f);
        float2 ssrTexel = float2(1.0f / ssrW, 1.0f / ssrH);
        float4 ssrSample = (gSsrReflection.SampleLevel(gSamplerLinearClamp, screenUV, ssrMip) +
                            gSsrReflection.SampleLevel(gSamplerLinearClamp, screenUV + float2(ssrTexel.x, 0.0f), ssrMip) +
                            gSsrReflection.SampleLevel(gSamplerLinearClamp, screenUV + float2(0.0f, ssrTexel.y), ssrMip) +
                            gSsrReflection.SampleLevel(gSamplerLinearClamp, screenUV + ssrTexel, ssrMip)) *
                           0.25f;
        float ssrWeight = ssrSample.a * saturate(1.0f - kWaterRoughness * 1.2f); // ≈ 0.94 × 命中掩码
        // lerp 的第二项为"天空盒环境反射"→ 权重 (1-ssrWeight) 即 (1-A) 环境补偿
        reflection = lerp(reflection, ssrSample.rgb, ssrWeight);
    }
#endif // 水面 SSR 采样停用（2026-12-01）

    // 使用 WaterConstants 中的参数
    float waterReflectionStrength = 0.6f;
    float waterDiffuseStrength = 0.3f;
    // 泡沫效果（基于波浪高度 y，只在波峰出现）
    float foam = saturate(pin.WorldPos.y - 9.8f) * gFoamIntensity;
    float3 foamColor = float3(0.9f, 0.9f, 0.8f);

    // 光照合成：ambient + 直射光 + 环境反射（天空盒采样）+ 自发光
    // reflection 此前计算但未加入 litColor——水面发黑主因。水是高反射材质，
    // 环境反射权重高于漫反射（菲涅尔驱动，见 waterDiffuseStrength 削弱直射）。
    float3 litColor = ambient + directLight * waterDiffuseStrength + reflection * waterReflectionStrength + emissive;

    // 叠加泡沫
    litColor = lerp(litColor, foamColor, foam * 0.3f);

    // ── 屏幕空间折射扰动（2026-12-01）──────────────────────────────────────
    // 目标：从水面外观察时，水面应透出水下场景，并随波浪产生**肉眼可见**的折射扰动。
    // 采样源 = 预水快照（t13，画水前从 SceneColor 拷贝，不含水 → 无自反馈回响）。
    // 扰动源用世界 XZ 驱动的两层滚动正弦梯度（不依赖法线/噪声纹理，缺资产也能出效果）：
    //   低频大尺度 + 高频小尺度叠加，避免规则条纹；随时间平移产生流动感。
    // 偏移量以屏幕 UV 计：kRefractUVScale × gRefractionStrength，其余参数在 WaterManager 侧给。
    {
        // GetDimensions 的 out 参数必须是 uint（传 float 分量会编译失败）
        uint scW = 1u, scH = 1u;
        gSceneColor.GetDimensions(scW, scH);
        float2 screenUV = pin.PosH.xy / float2(max(scW, 1u), max(scH, 1u));

        float2 p = pin.WorldPos.xz;
        float tt = gTime;
        float2 g1 = float2(sin(p.y * 0.35f + tt * 1.30f), cos(p.x * 0.31f - tt * 1.10f));
        float2 g2 = float2(sin(p.x * 0.85f - tt * 2.10f), cos(p.y * 0.90f + tt * 1.70f));
        float2 distort = (g1 * 0.65f + g2 * 0.35f) * gRefractionStrength;

        const float kRefractUVScale = 0.040f; // ≈ 最大 1.8% 屏宽（1920 下约 35px），明显可见
        float2 offsetUV = distort * kRefractUVScale;

        float3 refracted = gSceneColor.SampleLevel(gSamplerLinearClamp, saturate(screenUV + offsetUV), 0).rgb;

        // 混入权重：水越透明（材质 alpha × 岸线渐隐）看到的折射越强；
        // 掠射角（NdotV 小）时减弱——掠射主要看到反射，正视才看到水下。
        float ndv = saturate(dot(N, V));
        float refractWeight =
            saturate(mat.BaseColor.a * shoreFade * 2.0f) * (1.0f - pow(ndv, gFresnelPower)) * 0.85f;
        litColor = lerp(litColor, refracted, refractWeight);
    }

    // 岸线渐隐应用到最终透明度（浅水区透明露出地面）
    float alpha = mat.BaseColor.a * shoreFade;

    // 解析雾：水面颜色按视线距离/高度混入雾色（与 lighting/sky 同一套参数，观感一致）
    litColor = ApplyAnalyticFog(gFog, litColor, pin.WorldPos);

    return float4(litColor, alpha);
}