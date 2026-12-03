#include "InstanceData.hlsl"

//==============================================================================
// 物体常量缓冲 (b0) — 点光源/聚光灯阴影 VS 使用
// 方向光阴影 VS 使用 InstanceData StructuredBuffer，不使用此 CBV
//==============================================================================
cbuffer cbShadowObject : register(b0)
{
    row_major float4x4 gWorld;
}

//==============================================================================
// 方向光阴影常量 (b1)
//==============================================================================
cbuffer cbDirShadow : register(b1)
{
    row_major float4x4 gDirLightViewProj;
}

//==============================================================================
// 点光源阴影常量 (b1)
//==============================================================================
cbuffer cbPointShadow : register(b1)
{
    row_major float4x4 gPointLightViewProj[6];
}

//==============================================================================
// 聚光灯阴影常量 (b1)
//==============================================================================
cbuffer cbSpotShadow : register(b1)
{
    row_major float4x4 gSpotLightViewProj;
}

// 点光源阴影面索引（root constant，b2）
// 2026-12-03 修复（**阴影间接抖动根因**）：裸全局 `uint x : register(b2);` 写法会被 fxc 编进
//   `$Globals`（隐式 cbuffer，绑定 **b0**），显式寄存器被忽略 → 根签名 `InitAsConstants(1, 2, …)`
//   写的是 b2，而着色器读的是 b0，值永远对不上。必须写成**显式 cbuffer** 才会生成 CB2。
cbuffer cbShadowLightIndexBuf : register(b2)
{
    uint gShadowLightIndex;
};

// 批起始偏移（root constant，b5，2026-12-02 间接阴影路径）：
//   命令签名 CONSTANT 参数 → 阴影根签名"新增 slot 6（InitAsConstants(1, 5)）"；
//   含义 = 本批在【紧凑实例列表 gInstanceData（t12 绑定 CompactInstanceData）】中的起始下标。
//   与主视口 color.hlsl 的 b4 gStartInstance 同语义，只是阴影根签名的 b4 已被 CullParamsL2c 占用。
//
// 2026-12-03 修复（**阴影间接抖动根因**）：此前写成裸全局 `uint gStartInstance : register(b5);`，
//   fxc 反汇编显示它被编进 `$Globals`（绑定 b0），**没有生成 CB5** →
//   命令签名 CONSTANT 写到 b5 无处落地，VS 实际从 b0（BeginOffscreen 绑的 light CB）偏移 4
//   读到垃圾值 → `gInstanceData[垃圾 + instanceID]` 越界/错位 → 每个批次画错实例，
//   而紧凑列表是**原子顺序**写入、逐帧排列不同 → 表现为"间接绘制逐帧抖动，直绘正常"。
//   color.hlsl 之所以正确，是因为它把 gStartInstance 放在 `cbuffer cbInstanceStart : register(b4)` 里。
cbuffer cbShadowInstanceStartBuf : register(b5)
{
    uint gStartInstance;
};

StructuredBuffer<InstanceData> gInstanceData : register(t12, space1);

// 2026-12-02 退役：gShadowAppend(t13) 属旧"桶分段"模型（shadowIndirectArgs + 桶偏移），
// 管线（无桶流程 2026-08-23 定案）已不再产出该缓冲；间接路径改读紧凑实例列表
// gInstanceData[gStartInstance + instanceID]。根签名 slot 4(t13) 暂留（未使用不影响运行）。
// StructuredBuffer<uint> gShadowAppend : register(t13, space1);

//==============================================================================
// L2c 桶参数 CBV（b4）— 2026-08-15 对齐主视口 color.hlsl CullParamsL2c：
//   阴影 VS 间接索引 gShadowAppend[gBucketBase + instanceID]——SV_InstanceID 是本桶内实例序号
//   （0..InstanceCount-1），须加本桶在 shadowAppend 的起始偏移（gBucketBase）才能取到本桶实例
//   （与主视口 2026-08-09 二度回退方案 A 同款：StartInstance 直索引依赖驱动不可靠 → 每桶 CBV 显式偏移）。
//   此前裸索引 gShadowAppend[instanceID]——SV_InstanceID 0..N-1 取全局第 0 起实例 → 世界矩阵错 → 阴影位置错乱。
//   gL2cEnabled 保留（阴影路径恒 1，间接索引无回退）。
cbuffer CullParamsL2c : register(b4)
{
    uint gL2cEnabled;          // 恒 1（阴影仅间接路径）
    uint gBucketBase;          // 本桶 shadowAppend 起始偏移（Editor 每桶上传，对齐主视口）
    uint gBucketMaterialIndex; // 保留（阴影无材质语义）
    uint gPadL2c3;
};

//==============================================================================
// 顶点输入/输出
//==============================================================================
struct VertexIn
{
    float3 PosL : POSITION;
};

struct VertexOut
{
    float4 PosH : SV_POSITION;
};

struct GeoOut
{
    float4 PosH : SV_POSITION;
    uint RTIndex : SV_RenderTargetArrayIndex;
};

//==============================================================================
// 方向光阴影 VS — 从 InstanceData 读取世界矩阵
//==============================================================================
VertexOut DirShadowVS(VertexIn vin, uint instanceID : SV_InstanceID)
{
    VertexOut vout;

    float4 worldPos = mul(float4(vin.PosL, 1.0f), gInstanceData[instanceID].World);
    vout.PosH = mul(worldPos, gDirLightViewProj);

    return vout;
}

//==============================================================================
// 方向光阴影 VS（GPU 驱动间接路径，2026-12-02 迁移到无桶流程）
//   旧实现：SV_InstanceID(桶内序号) → gShadowAppend[gBucketBase + instanceID] → gInstanceData[globalIdx]
//          （依赖 shadowAppend + 每桶 CBV 偏移 gBucketBase，属 2026-08-23 无桶定案前的桶分段模型）
//   现实现：命令签名 CONSTANT → b5 gStartInstance = 本批在紧凑实例列表中的起始下标，
//          t12 直接绑定 CompactInstanceData 段 → gInstanceData[gStartInstance + instanceID].World
//          与主视口 color.hlsl 的 gCompactInstanceList[gStartInstance + instanceID] 同约定。
//   SV_InstanceID 为批内序号（本机驱动下不含 StartInstanceLocation，见
//   Docs/todos/archived/InstanceCulling_L2c_Todo.md §7.4 三次实测）
//==============================================================================
VertexOut DirShadowVS_Indirect(VertexIn vin, uint instanceID : SV_InstanceID)
{
    VertexOut vout;

    InstanceData inst = gInstanceData[gStartInstance + instanceID];
    float4 worldPos = mul(float4(vin.PosL, 1.0f), inst.World);
    vout.PosH = mul(worldPos, gDirLightViewProj);

    return vout;
}

//==============================================================================
// 点光源阴影 VS — 只传递世界坐标给 GS
//==============================================================================
VertexOut PointShadowVS(VertexIn vin)
{
    VertexOut vout;

    float4 worldPos = mul(float4(vin.PosL, 1.0f), gWorld);
    vout.PosH = worldPos; // GS 中完成 6 面 VP 变换

    return vout;
}

//==============================================================================
// 点光源阴影 GS — 将三角形输出到立方体贴图 6 个面
//==============================================================================
[maxvertexcount(18)] void PointShadowGS(triangle VertexOut input[3], inout TriangleStream<GeoOut> triStream)
{
    for (int face = 0; face < 6; ++face)
    {
        GeoOut output;
        output.RTIndex = face;

        for (int v = 0; v < 3; ++v)
        {
            output.PosH = mul(input[v].PosH, gPointLightViewProj[face]);
            triStream.Append(output);
        }
        triStream.RestartStrip();
    }
}

//==============================================================================
// 点光源阴影 VS（GS 路径，实例化）— 输出世界坐标给 GS，由 GS 完成 VP 变换
//==============================================================================
VertexOut PointShadowVS_GS(VertexIn vin, uint instanceID : SV_InstanceID)
{
    VertexOut vout;
    float4 worldPos = mul(float4(vin.PosL, 1.0f), gInstanceData[instanceID].World);
    vout.PosH = worldPos; // GS 完成 6 面 VP 变换
    return vout;
}

//==============================================================================
// 聚光灯阴影 VS — 使用聚光灯 VP 矩阵
//==============================================================================
VertexOut SpotShadowVS(VertexIn vin)
{
    VertexOut vout;

    float4 worldPos = mul(float4(vin.PosL, 1.0f), gWorld);
    vout.PosH = mul(worldPos, gSpotLightViewProj);

    return vout;
}

//==============================================================================
// 阴影 PS (方向光/聚光灯) — 空函数，深度由 GPU 自动写入
//==============================================================================
void ShadowPS(VertexOut pin)
{
    // 不处理透明物体，无需 Alpha Test
    // 深度由 GPU 自动写入 DepthStencil
}

//==============================================================================
// 阴影 PS (点光源 GS 路径) — 深度自动写入，GeoOut 含 SV_RenderTargetArrayIndex
//==============================================================================
void ShadowPS_Point(GeoOut pin)
{
    // 同 ShadowPS，深度自动写入
}

//==============================================================================
// 点光源阴影 VS（实例化，单面）— 从 InstanceData 读 World + b1 为 cbPointShadow
//          gShadowLightIndex 为 root constant，决定使用哪个面的 VP 矩阵
//==============================================================================
VertexOut PointShadowVS_Instanced(VertexIn vin, uint instanceID : SV_InstanceID)
{
    VertexOut vout;
    float4 worldPos = mul(float4(vin.PosL, 1.0f), gInstanceData[instanceID].World);
    vout.PosH = mul(worldPos, gPointLightViewProj[gShadowLightIndex]);
    return vout;
}

//==============================================================================
// 聚光灯阴影 VS（实例化）— 从 InstanceData 读 World + b1 为 cbSpotShadow
//==============================================================================
VertexOut SpotShadowVS_Instanced(VertexIn vin, uint instanceID : SV_InstanceID)
{
    VertexOut vout;
    float4 worldPos = mul(float4(vin.PosL, 1.0f), gInstanceData[instanceID].World);
    vout.PosH = mul(worldPos, gSpotLightViewProj);
    return vout;
}
