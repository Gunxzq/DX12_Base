// ============================================================================
// Tonemap.hlsl — HDR sceneColor → LDR 输出（2026-12-02）
//       本 pass 做 曝光 → 色调映射 → 饱和度 → sRGB 编码 → 对比度 → 写入 LDR 输出靶。
// ============================================================================

Texture2D gHdrColor : register(t0);
Texture2D<float> gAdaptedLuminance : register(t1); // 自动曝光的 1×1 适应亮度（AutoExposureManager）
Texture2D<float4> gBloom : register(t2);           // Bloom mip0（BloomManager）
SamplerState gSamplerLinearClamp : register(s0);

cbuffer TonemapParams : register(b0)
{
    float gExposure;      // 曝光系数（1.0 = 不额外增益）
    uint gOperator;       // 0 = ACES fitted；1 = Reinhard；2 = 仅 clamp（调试用）
    float gSaturation;    // 饱和度补偿（1.0 = 不变；>1 提升）
    float gContrast;      // 对比度（1.0 = 不变；显示空间拉伸，>1 增强）
    uint gSrgbEncode;     // 1 = tonemap 后做 LinearToSRGB（LDR 靶为 UNORM 时必须为 1）
    uint gDebugOverRange; // 1 = 过曝可视化：曝光后 >1 标红、>4 标黄（排查 HDR 动态范围用）
    float2 gPad0;
    uint gAutoEnabled;     // 1 = 自动曝光（与手动 exposure 叠乘）
    float gAutoKey;        // 目标中灰亮度
    float gAutoMinScale;   // 自动倍率下限（防过曝）
    float gAutoMaxScale;   // 自动倍率上限（防过暗）
    uint gBloomEnabled;    // 1 = 叠加 Bloom（2026-12-02）
    float gBloomIntensity; // Bloom 合成权重
    float2 gPadBloom;
    float4 gPad1;
};

struct VSOutput
{
    float4 PosH : SV_POSITION;
    float2 UV : TEXCOORD0;
};

// 全屏三角形：uv = (0,0) / (2,0) / (0,2)，裁剪后覆盖整屏
VSOutput VS(uint vertexID : SV_VertexID)
{
    VSOutput o;
    float2 uv = float2((vertexID << 1) & 2, vertexID & 2);
    o.PosH = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    o.UV = uv;
    return o;
}

// ── ACES 拟合版（Stephen Hill / sRGB → AP1 → RRT+ODT → AP1 → sRGB）──
static const float3x3 kAcesInputMat = float3x3(
    0.59719f, 0.35458f, 0.04823f,
    0.07600f, 0.90834f, 0.01566f,
    0.02840f, 0.13383f, 0.83777f);
static const float3x3 kAcesOutputMat = float3x3(
    1.60475f, -0.53108f, -0.07367f,
    -0.10208f, 1.10813f, -0.00605f,
    -0.00327f, -0.07276f, 1.07602f);

float3 RRTAndODTFit(float3 v)
{
    float3 a = v * (v + 0.0245786f) - 0.000090537f;
    float3 b = v * (0.983729f * v + 0.4329510f) + 0.238081f;
    return a / b;
}

float3 TonemapACESFitted(float3 color)
{
    color = mul(kAcesInputMat, color);
    color = RRTAndODTFit(color);
    color = mul(kAcesOutputMat, color);
    return saturate(color);
}

float3 TonemapReinhard(float3 x) { return saturate(x / (1.0f + x)); }

// 饱和度调整（线性亮度权重，符合 Rec.709）
float3 ApplySaturation(float3 c, float s)
{
    const float luma = dot(c, float3(0.2126f, 0.7152f, 0.0722f));
    return lerp(float3(luma, luma, luma), c, s);
}

// 线性 → sRGB 编码（IEC 61966-2-1）；靶为 _UNORM 时必须显式做
float3 LinearToSRGB(float3 c)
{
    c = saturate(c);
    return (c <= 0.0031308f) ? (c * 12.92f) : (1.055f * pow(abs(c), 1.0f / 2.4f) - 0.055f);
}

// 显示空间对比度（以 0.5 为轴；>1 增强层次）
float3 ApplyContrast(float3 c, float k)
{
    return saturate((c - 0.5f) * k + 0.5f);
}

float4 PS(VSOutput pin) : SV_Target
{
    // 自动曝光：把实测平均亮度折算成倍率，叠乘在手动曝光（已含 EV）之上
    float exposure = gExposure;
    if (gAutoEnabled != 0u)
    {
        const float adapted = gAdaptedLuminance.SampleLevel(gSamplerLinearClamp, float2(0.5f, 0.5f), 0).r;
        exposure *= clamp(gAutoKey / max(adapted, 1e-4f), gAutoMinScale, gAutoMaxScale);
    }

    float3 hdr = gHdrColor.SampleLevel(gSamplerLinearClamp, pin.UV, 0).rgb * exposure;

    // Bloom 合成（HDR 空间线性叠加，随后一起走色调映射；关闭时不采样 t2）
    if (gBloomEnabled != 0u)
        hdr += gBloom.SampleLevel(gSamplerLinearClamp, pin.UV, 0).rgb * gBloomIntensity;

    // ── 调试：过曝可视化（hdr.debugOverRange）──
    //   曝光后 >1 标红、>4 标黄、其余原样输出。用于判定"画面里到底有没有 HDR 高光可压缩"：
    //   整屏无红黄 → 场景动态范围太窄（问题在光照/天空盒亮度，不在 tonemap）；
    //   大片红黄 → 有高光但曲线压得不明显（调 exposure / 曲线）。
    if (gDebugOverRange != 0u)
    {
        const float m = max(hdr.r, max(hdr.g, hdr.b));
        if (m > 4.0f)
            return float4(1.0f, 1.0f, 0.0f, 1.0f); // 强高光（黄）
        if (m > 1.0f)
            return float4(1.0f, 0.0f, 0.0f, 1.0f); // 超过 LDR 上限（红）
        return float4(hdr, 1.0f);
    }

    // ① 色调映射（线性空间）
    float3 ldr;
    if (gOperator == 1u)
        ldr = TonemapReinhard(hdr);
    else if (gOperator == 2u)
        ldr = saturate(hdr);
    else
        ldr = TonemapACESFitted(hdr);

    // ② 饱和度补偿（线性空间，ACES 会压饱和）
    ldr = ApplySaturation(ldr, gSaturation);

    // ③ sRGB 编码（LDR 靶为 UNORM，缺这一步会整体发灰偏亮）
    if (gSrgbEncode != 0u)
        ldr = LinearToSRGB(ldr);

    // ④ 显示空间对比度（可选，默认 1.0 不改变）
    ldr = ApplyContrast(ldr, gContrast);

    return float4(ldr, 1.0f);
}
