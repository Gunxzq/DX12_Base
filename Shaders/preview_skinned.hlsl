//==============================================================================
// preview_skinned.hlsl — 蒙皮预览着色器（编辑器动画视口用）
//
// 单 RTV 输出（R8G8B8A8_UNORM），复用 skinned.hlsl 的蒙皮 VS 逻辑：
//   顶点按 boneWeights/boneIndices 加权变换（gBoneTransforms），
//   与 SkinnedRenderer 的蒙皮公式一致（offset * toRoot，行向量乘法）。
//
// 输入布局（与 DxMeshSkinnedVertex 完全匹配）：
//   POSITION(0) TANGENT(12) NORMAL(24) TEXCOORD(36)
//   BLENDWEIGHTS(44, float4) BLENDINDICES(60, R8G8B8A8_UINT)
//
// 根签名：b0 = PreviewCB（viewProj + 简单光照）
//         t0,space1 = gBoneTransforms（StructuredBuffer<float4x4>，Root SRV）
//==============================================================================

cbuffer PreviewCB : register(b0)
{
    row_major float4x4 gViewProj;      // 64B
    float4 gLightDir;                   // xyz = 方向光方向（世界空间）
    float4 gLightColor;                 // xyz = 光色 * 强度
    float4 gBaseColor;                  // 网格底色
};

StructuredBuffer<float4x4> gBoneTransforms : register(t0, space1);

struct VSInput
{
    float3 PosL : POSITION;
    float3 TangentU : TANGENT;
    float3 NormalL : NORMAL;
    float2 TexC : TEXCOORD;
    float4 BoneWeights : BLENDWEIGHTS;
    uint4 BoneIndices : BLENDINDICES;
};

struct VSOutput
{
    float4 PosH : SV_POSITION;
    float3 PosW : POSITION;
    float3 NormalW : NORMAL;
    float2 TexC : TEXCOORD;
};

VSOutput VS(VSInput vin)
{
    VSOutput vout;

    // 蒙皮：加权骨骼变换（与 skinned.hlsl 一致）
    float3 posL = 0, normalL = 0, tangentL = 0;
    [unroll] for (int i = 0; i < 4; i++)
    {
        float w = vin.BoneWeights[i];
        if (w > 0)
        {
            float4x4 bm = gBoneTransforms[vin.BoneIndices[i]];
            posL += w * mul(float4(vin.PosL, 1.0f), bm).xyz;
            normalL += w * mul(vin.NormalL, (float3x3)bm);
            tangentL += w * mul(vin.TangentU, (float3x3)bm);
        }
    }

    // 顶点已烘焙到绑定世界坐标（fbxs2dxmesh），此处 no World（单位矩阵）
    float3 posW = posL;
    vout.PosH = mul(float4(posW, 1.0f), gViewProj);
    vout.PosW = posW;
    vout.NormalW = normalize(normalL);
    vout.TexC = vin.TexC;
    return vout;
}

float4 PS(VSOutput pin) : SV_Target
{
    // 简单方向光 + 底色（编辑器预览用，无贴图）
    float3 N = normalize(pin.NormalW);
    float3 L = normalize(-gLightDir.xyz);
    float ndl = saturate(dot(N, L));
    float3 color = gBaseColor.rgb * (gLightColor.rgb * ndl + 0.25f); // 漫反射 + 环境
    return float4(color, 1.0f);
}
