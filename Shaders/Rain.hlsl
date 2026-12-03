// ============================================================================
// Rain.hlsl — 实例化雨丝（T1：GPU 回绕 + 程序化轮廓，**不依赖任何纹理资产**）
//
// 形态与语义（Docs/architecture/rendering/VfxRoadmap.md §二 T1）：
//   · 每实例 = 一根雨丝（4 顶点四边形，`SV_VertexID` 直接生成，**无 VB/IB、无 input layout**）；
//   · 位置在"跟随相机的盒"内，竖直方向按 `frac(seed - t*speed/boxH)` **GPU 回绕** → 零 CPU 模拟、
//     零每帧上传；盒随相机移动，雨丝自然铺满视野；
//   · 朝向：沿"下落方向（含风倾角）"拉伸，宽度方向取 `cross(下落方向, 视线)` → 永远侧对相机；
//   · 轮廓：PS 内**解析生成**（两侧软边 + 首尾淡出），因此不需要雨丝纹理；
//   · soft particle：采样主深度，雨丝落后于不透明表面时按 NDC 深度差淡出（避免穿透地面硬切）；
//   · 雾：include `Fog.hlsl`（`cbFog` 走 **b3**），与 lighting/sky/water 同一套参数与观感。
//
// 相位：RenderPhase::Transparent（**水之后**），深度测试开、深度写关，HDR 场景色上做 alpha 混合。
// ============================================================================
#include "Fog.hlsl"

// 每实例数据（32B，StructuredBuffer 通道：根签名 root SRV）
struct RainInstance {
    float4 SeedPos; // xyz = 盒内归一化位置 [0,1)；w = 相位（打破竖直方向整齐感）
    float4 Params;  // x = 速度倍率；y = 长度倍率；z = 宽度倍率；w = 随机亮度
};

StructuredBuffer<RainInstance> gRainInstances : register(t0);
Texture2D gSceneDepth : register(t1); // 主相机深度（soft particle）
// 静态采样器（根签名必须声明 s0 = PointClamp，规则 6：缺采样器会 PSO 创建失败且无编译错误提示）
SamplerState gRainPointClamp : register(s0);

cbuffer RainParams : register(b0)
{
    row_major float4x4 gRainViewProj; // 主相机 viewProj
    float4 gRainBoxCenter;            // xyz = 盒中心（跟相机）；w = 水平半宽 m
    float4 gRainMotion;               // x = 下落速度 m/s；y = 盒高 m；z = 风向倾角(rad)；w = 时间 s
    float4 gRainShape;                // x = 雨丝长度 m；y = 雨丝宽度 m；z = 不透明度；w = 长度随机上限
    float4 gRainViewport;             // x = 1/宽；y = 1/高；z = NDC 深度淡出范围；w = 启用标志
    float4 gLensParams;               // 镜头水滴：x = 预留；y = 尺寸(NDC 半径)；z = 不透明度；w = 启用
};

cbuffer cbFog : register(b3)
{
    FogParams gFog;
};

struct VSOut
{
    float4 PosH : SV_POSITION;
    float2 UV : TEXCOORD0;
    float3 WorldPos : TEXCOORD1;
    float4 Clip : TEXCOORD2; // 用于 PS 里取自身 NDC 深度（soft particle 比较）
    float Bright : TEXCOORD3;
};

VSOut VS(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    VSOut o = (VSOut)0;

    // 4 顶点 → 四边形角点（TRIANGLESTRIP）：0=(0,0) 1=(1,0) 2=(0,1) 3=(1,1)
    const float2 uv = float2((vid == 1u || vid == 3u) ? 1.0f : 0.0f, (vid >= 2u) ? 1.0f : 0.0f);

    RainInstance inst = gRainInstances[iid];
    const float3 boxCenter = gRainBoxCenter.xyz;
    const float halfW = gRainBoxCenter.w;
    const float boxH = max(gRainMotion.y, 1.0f);
    const float t = gRainMotion.w;

    // 水平位置固定在盒内；竖直方向按时间回绕（GPU 端 frac，无 CPU 模拟）
    const float2 xz = boxCenter.xz + (inst.SeedPos.xz * 2.0f - 1.0f) * halfW;
    const float speed = max(gRainMotion.x, 0.1f) * max(inst.Params.x, 0.05f);
    const float phase = frac(inst.SeedPos.y + inst.SeedPos.w - t * speed / boxH);
    const float y = boxCenter.y - boxH * 0.5f + phase * boxH;

    // 下落方向（含风倾角）；宽度方向 = cross(下落方向, 指向相机) → 永远侧对相机
    const float3 fallDir = normalize(float3(sin(gRainMotion.z) * 0.45f, -1.0f, 0.0f));
    const float3 basePos = float3(xz.x, y, xz.y);
    const float3 toCam = normalize(boxCenter - basePos + float3(0.0f, 0.0f, 1e-4f));
    float3 right = cross(fallDir, toCam);
    right = (dot(right, right) < 1e-6f) ? float3(1.0f, 0.0f, 0.0f) : normalize(right);

    const float len = gRainShape.x * lerp(1.0f, max(gRainShape.w, 0.1f), inst.Params.w) * inst.Params.y;
    const float wid = gRainShape.y * inst.Params.z;

    // 沿下落方向从基点向下延伸（uv.y=0 在尾部、1 在头部），宽度沿 right 展开
    const float3 pos = basePos - fallDir * (uv.y * len) + right * (uv.x - 0.5f) * wid;

    o.PosH = mul(float4(pos, 1.0f), gRainViewProj);
    o.WorldPos = pos;
    o.Clip = o.PosH;
    o.UV = uv;
    o.Bright = lerp(0.75f, 1.15f, inst.Params.w); // 随机亮度，避免整齐感
    return o;
}

float4 PS(VSOut pin) : SV_Target
{
    if (gRainViewport.w < 0.5f)
        discard;

    // ── 程序化雨丝轮廓（无纹理）──
    //   横向：中心亮、两侧软边；纵向：首尾各留 25% 淡出，避免断头断尾的硬边
    const float side = saturate(1.0f - abs(pin.UV.x * 2.0f - 1.0f));
    const float headTail = smoothstep(0.0f, 0.25f, pin.UV.y) * smoothstep(1.0f, 0.75f, pin.UV.y);
    float alpha = side * side * headTail * gRainShape.z * pin.Bright;

    // ── soft particle：落后于不透明表面时淡出（NDC 深度比较，反向 Z：数值越大越近）──
    const float2 screenUV = pin.PosH.xy * gRainViewport.xy;
    const float sceneNDC = gSceneDepth.SampleLevel(gRainPointClamp, screenUV, 0).r;
    const float selfNDC = pin.Clip.z / max(pin.Clip.w, 1e-5f);
    const float behind = saturate((sceneNDC - selfNDC) / max(gRainViewport.z, 1e-4f)); // 雨丝在表面之后
    alpha *= (1.0f - behind);

    if (alpha <= 0.001f)
        discard;

    // 雨丝颜色（偏冷的亮灰）；参与同一套解析雾，远处雨丝自然融入雾中
    float3 color = float3(0.72f, 0.78f, 0.88f) * pin.Bright;
    color = ApplyAnalyticFog(gFog, color, pin.WorldPos);

    return float4(color, saturate(alpha));
}

// ============================================================================
// 镜头水滴（screen-space 实例化，2026-12-03）
//
// 为什么不做"读 sceneColor 再折射"的全屏 pass：那需要先把场景色拷一份（读+写同一 RT 不允许），
//   一次全屏 copy + 一次全屏 draw ≈0.4ms 且要多一张 RT。这里改成**屏幕空间实例化贴片**：
//   每滴一个 4 顶点小四边形（SV_VertexID 生成），画在与雨丝同一个 pass 里（不新增 pass、不读场景色），
//   用 alpha 混合叠出"镜头上挂水珠"的观感。代价是折射为近似（没有真实 UV 偏移），但成本几乎为零。
// ============================================================================
struct LensOut
{
    float4 PosH : SV_POSITION;
    float2 UV : TEXCOORD0;
    float Seed : TEXCOORD1;
};

LensOut LensDropVS(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    LensOut o = (LensOut)0;
    const float2 corner = float2((vid == 1u || vid == 3u) ? 1.0f : -1.0f, (vid >= 2u) ? 1.0f : -1.0f);

    // 每滴位置/大小/相位都由 hash 决定（零实例缓冲）
    const float h1 = frac(sin(float(iid) * 12.9898f) * 43758.5453f);
    const float h2 = frac(sin(float(iid) * 78.233f) * 12345.6789f);
    const float h3 = frac(sin(float(iid) * 37.719f) * 9876.5432f);

    const float t = gRainMotion.w;
    float2 center = float2(h1, h2) * 1.8f - 0.9f;
    // 缓慢漂移，像水珠在镜面上滑动
    center += float2(sin(t * 0.21f + h3 * 6.2831853f), cos(t * 0.17f + h3 * 4.7123890f)) * 0.06f;

    // 保持圆形：NDC 的 x 需要按 h/w 缩放（gRainViewport.x/y = (1/w)/(1/h) = h/w）
    const float hOverW = gRainViewport.x / max(gRainViewport.y, 1e-6f);
    const float size = max(gLensParams.y, 0.001f) * (0.6f + 0.8f * h3);
    o.PosH = float4(center + corner * float2(size * hOverW, size), 0.0f, 1.0f);
    o.UV = corner * 0.5f + 0.5f;
    o.Seed = h3;
    return o;
}

float4 LensDropPS(LensOut pin) : SV_Target
{
    if (gLensParams.w < 0.5f)
        discard;

    const float2 c = pin.UV * 2.0f - 1.0f;
    const float r = length(c);
    if (r > 1.0f)
        discard;

    const float body = smoothstep(1.0f, 0.72f, r);                       // 水滴主体
    const float rim = exp(-pow((r - 0.80f) * 8.0f, 2.0f));               // 边缘高光环
    const float spec = exp(-pow(length(c - float2(-0.32f, 0.34f)) * 5.5f, 2.0f)); // 高光点
    const float alpha = saturate((body * 0.30f + rim * 0.45f + spec * 0.70f) * gLensParams.z);
    if (alpha <= 0.002f)
        discard;

    const float3 color = float3(0.82f, 0.88f, 1.0f) * (0.55f + 0.9f * spec);
    return float4(color, alpha);
}

// ============================================================================
// 湿镜头暗角 / 通光下降（2026-12-03）
//
// 与镜头水滴同一个 pass（复用同一根签名/常量），只多一次全屏 draw：
//   边缘按半径压暗（暗角）+ 极淡的冷灰蓝叠加（雨天镜头"发雾/挂水"的通光下降感）。
// 强度复用 `gLensParams.x`（原"预留"通道，0 = 关闭），无需新增 CB 字段。
// ============================================================================
struct VignetteOut
{
    float4 PosH : SV_POSITION;
    float2 UV : TEXCOORD0;
};

VignetteOut LensVignetteVS(uint vid : SV_VertexID)
{
    VignetteOut o = (VignetteOut)0;
    const float2 uv = float2((vid == 1u || vid == 3u) ? 1.0f : 0.0f, (vid >= 2u) ? 1.0f : 0.0f);
    o.PosH = float4(uv * 2.0f - 1.0f, 0.0f, 1.0f);
    o.UV = uv;
    return o;
}

float4 LensVignettePS(VignetteOut pin) : SV_Target
{
    const float strength = gLensParams.x; // 0 = 关闭
    if (strength <= 0.001f)
        discard;

    const float2 c = pin.UV * 2.0f - 1.0f;
    const float r = length(c);
    // 只在边缘区域起效（smoothstep 收口，中心保持通透）
    const float vignette = smoothstep(0.55f, 1.30f, r) * 0.60f * strength;
    if (vignette <= 0.001f)
        discard;

    // 暗角颜色偏冷灰蓝（湿镜头的通光下降），alpha 混合把画面边缘压暗
    const float3 color = float3(0.12f, 0.14f, 0.18f);
    return float4(color, saturate(vignette));
}
