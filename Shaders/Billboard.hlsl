// ============================================================================
// Billboard.hlsl — 公告牌（VS 展开四边形 + PBR 光照）
//
// 2026-12-01：几何展开由 **Geometry Shader 改为 Vertex Shader**。
//   原 GS 版本（[maxvertexcount(8)]，龙书教学用法）已移除——GS 在「海量实例 × 小图元」下
//   是已知吞吐瓶颈，现代引擎（UE/Unity）一律用 VS 展开实例 quad。
//   每实例固定 12 个顶点 = 2 个平面 × 6 顶点（2 三角形）：
//     plane 0 = 主平面（AxisY / Full / Spherical / XCross 的第一面）
//     plane 1 = XCross 的第二面；其它模式退化（顶点全重合 → 零面积，不产生像素）
//   保持「一次 DrawInstanced(12, instanceCount)」→ 单个 PSO、单批提交。
//
// 数据形态：**统一 InstanceData**（`InstanceData.hlsl`，160B）——与不透明实体同一布局与同一条
// 剔除/紧缩/间接绘制链路；公告牌专属参数走 `BillboardParams`（宽/高/模式/纹理切片）。
// 历史：2026-08-26 定案"数据纹理 → 着色器解码"为错误方向，标准几何数据（实例缓冲）是正确方向。
// ============================================================================

#include "Common_PBR.hlsl"
#include "InstanceData.hlsl" // 统一实例结构（与不透明实体同一布局，CS 阶段三整体拷贝）

// ============================================================================
// 公告牌专用纹理数组（独立于 gSharedTextures 无界数组）——当前未启用（无供给链）
// ============================================================================
Texture2DArray gBillboardTextures : register(t20);

// ============================================================================
// 实例来源（2026-12-01 改为与不透明实体同链路）：CS 三阶段紧缩后的**紧凑实例列表**
//   · t12 space1 = gCompactInstanceList（StructuredBuffer<InstanceData>，与非透明同一契约）
//   · b4 gStartInstance = 命令签名 INDIRECT_CONSTANT 写入的批起始偏移
//   · 公告牌参数：InstanceData.World 第 4 行 = 位置；BillboardParams = (Width, Height, Mode, TexIndex)
// ============================================================================
StructuredBuffer<InstanceData> gCompactInstanceList : register(t12, space1);

cbuffer InstanceStart : register(b4)
{
    uint gStartInstance; // 批在紧凑列表中的起始偏移（间接绘制时由命令签名回填）
};

// ============================================================================
// 顶点着色器输入/输出（VS 展开，无 GS）
// ============================================================================
struct VSOutput
{
    float4 PosH : SV_POSITION;
    float3 WorldPos : POSITION;
    float3 WorldNormal : NORMAL;
    float2 TexCoord : TEXCOORD;
    uint TexIndex : TEXCOORD1;
    uint InstanceID : TEXCOORD2;
    nointerpolation uint Mode : TEXCOORD3;
};

// 四角点 UV（0=左下 1=右下 2=左上 3=右上）——与偏移公式一一对应
static const float2 kQuadCornerUV[4] = {float2(0.0f, 1.0f), float2(1.0f, 1.0f), float2(0.0f, 0.0f), float2(1.0f, 0.0f)};
// 三角形列表的角点顺序（两个三角形：LB-RB-LT / LT-RB-RT；CullMode=NONE 故绕序无关）
static const uint kQuadTriCorner[6] = {0u, 1u, 2u, 2u, 1u, 3u};

VSOutput VS(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
    // 紧凑实例列表索引（批起始偏移由命令签名 CONSTANT → b4 回填，与 color.hlsl 同一契约）
    const uint instIndex = gStartInstance + instanceID;
    const InstanceData inst = gCompactInstanceList[instIndex];

    const uint plane = vertexID / 6u;               // 0 = 主平面；1 = XCross 第二平面
    const uint corner = kQuadTriCorner[vertexID % 6u];

    const float3 center = inst.World[3].xyz; // 行主序：第 4 行 = 平移
    const float bbWidth = inst.BillboardParams.x;
    const float bbHeight = inst.BillboardParams.y;
    const uint mode = (uint)inst.BillboardParams.z;        // BillboardMode 枚举值
    const uint texIndex = (uint)inst.BillboardParams.w;    // 专用纹理数组切片（当前未启用）
    const float halfW = bbWidth * 0.5f;

    float3 right;
    float3 up;

    if (mode == 3u)
    {
        // XCross：固定 0°/90° 双平面（不朝向相机）——任意角度至少一面朝向
        right = (plane == 1u) ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
        up = float3(0.0f, 1.0f, 0.0f);
    }
    else
    {
        float3 look = gCameraPos.xyz - center;
        const float lookLen = length(look);
        look = (lookLen > 1e-5f) ? (look / lookLen) : float3(0.0f, 0.0f, 1.0f);

        if (mode == 0u)
        {
            // AxisY：绕竖直轴朝向相机
            look.y = 0.0f;
            const float lenXZ = length(look.xz);
            look = (lenXZ > 1e-5f) ? float3(look.x / lenXZ, 0.0f, look.z / lenXZ) : float3(0.0f, 0.0f, 1.0f);
            right = normalize(cross(float3(0.0f, 1.0f, 0.0f), look));
        }
        else if (mode == 1u)
        {
            // Full：完全朝向相机
            right = normalize(cross(float3(0.0f, 1.0f, 0.0f), look));
        }
        else
        {
            // Spherical：以球心法为参考上方向
            const float3 upRef = normalize(center);
            right = normalize(cross(upRef, look));
        }
        up = normalize(cross(look, right));
    }

    // 非 XCross 模式的第二平面退化：所有顶点重合 → 零面积三角形（不产生像素，仅多跑 VS）
    if (plane == 1u && mode != 3u)
    {
        right = float3(0.0f, 0.0f, 0.0f);
        up = float3(0.0f, 0.0f, 0.0f);
    }

    const float2 uv = kQuadCornerUV[corner];
    // 垂直方向**底部对齐**：实例位置在树根，因此从 position 起向上展开
    // （uv.y=1 为底 → 0，uv.y=0 为顶 → +height），否则以中心展开会把半棵树埋进地面。
    float3 offset = right * ((uv.x * 2.0f - 1.0f) * halfW) + up * ((1.0f - uv.y) * bbHeight);

    // ── 风摆（2026-12-03）──
    //   只摆动上部（根部固定），摆幅 ∝ 高度²（越靠树冠摆得越大）；
    //   相位按**实例世界位置 hash** 区分，整片树林不会同步晃动。
    //   纯数学、无纹理、零额外数据通道；风强/频率暂为常量（后续可挂 WeatherManager 的风力参数）。
    {
        const float heightT = 1.0f - uv.y; // 0 = 根部，1 = 顶部
        const float bend = heightT * heightT;
        const float phase = frac(sin(dot(center.xz, float2(12.9898f, 78.233f))) * 43758.5453f) * 6.2831853f;
        const float sway = sin(gTotalTime * 1.7f + phase) * 0.045f * bbHeight * bend;
        const float tilt = cos(gTotalTime * 1.13f + phase * 1.7f) * 0.03f * bbHeight * bend;
        offset += right * sway + up * tilt;
    }

    const float3 posW = center + offset;

    VSOutput output;
    output.PosH = mul(float4(posW, 1.0f), gViewProj);
    output.WorldPos = posW;
    output.WorldNormal = normalize(gCameraPos.xyz - center); // 面向相机（CullMode NONE 双面）
    output.TexCoord = uv;
    output.TexIndex = texIndex;
    output.InstanceID = instIndex; // 紧凑列表索引（PS 用同一索引取 MaterialIndex）
    output.Mode = mode;
    return output;
}

// ============================================================================
// 像素着色器
// ============================================================================
float4 PS(VSOutput pin) : SV_Target
{
    // 从材质数组读取材质（与 color.hlsl 一致）——先取材质，纹理从材质槽的 baseColor 取：
    // 公告牌专用 Texture2DArray（t20）目前没有供给链（无 provider），因此纹理统一走共享纹理堆
    // gTextureMaps[MaterialData.BaseColorTexIndex]；材质无贴图时用纯色（白）兜底，避免未绑定访问。
    uint matIndex = gCompactInstanceList[pin.InstanceID].MaterialIndex;
    MaterialData matData = gMaterialData[matIndex];

    float4 texColor = float4(1.0f, 1.0f, 1.0f, 1.0f);
    [branch] if (matData.BaseColorTexIndex != 0xFFFFFFFF)
    {
        texColor = gTextureMaps[matData.BaseColorTexIndex].Sample(gSamplerLinearWrap, pin.TexCoord);
    }

    // Alpha 裁剪：丢弃几乎透明的像素（阈值 0.1f）
    clip(texColor.a - 0.1f);

    // 重新归一化插值后的法线
    float3 N = normalize(pin.WorldNormal);

    // 视线方向
    float3 V = normalize(gCameraPos - pin.WorldPos);

    float3 albedo = matData.BaseColor.rgb * texColor.rgb;
    float metallic = matData.Metallic;
    float roughness = matData.Roughness;
    float ao = matData.Ambient;
    float3 emissive = matData.Emissive.rgb * matData.Emissive.w;

    // PBR 贴图采样（使用纹理堆 gTextureMaps）
    [branch] if (matData.MetallicRoughnessTexIndex != 0xFFFFFFFF)
    {
        float2 mr = gTextureMaps[matData.MetallicRoughnessTexIndex].Sample(gSamplerLinearWrap, pin.TexCoord).rg;
        metallic = mr.r;
        roughness = mr.g;
    }
    [branch] if (matData.OcclusionTexIndex != 0xFFFFFFFF)
    {
        ao = gTextureMaps[matData.OcclusionTexIndex].Sample(gSamplerLinearWrap, pin.TexCoord).r;
    }

    // 环境光
    float3 ambient = gAmbientLight.xyz * gAmbientLight.w * albedo * ao;

    // 直接光照（统一光源入口按 light.Type 分派，与延迟光照同源）
    float3 directLight = 0;
    uint totalLights = gNumDirLights + gNumPointLights + gNumSpotLights;
    for (uint i = 0; i < totalLights; ++i)
        directLight += ComputeLightContribution(gLights[i], albedo, metallic, roughness, N, V, pin.WorldPos);

    float3 litColor = ambient + directLight + emissive;

    return float4(litColor, texColor.a);
}
