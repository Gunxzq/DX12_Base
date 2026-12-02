//==============================================================================
// bone_lines.hlsl — 骨骼线框调试着色器（编辑器动画视口用）
//
// 用途：在预览 RT 上叠加绘制骨骼层级连线（父子骨骼之间），
//       用于动画调试查看骨骼姿态。极简：POSITION 输入 + 固定颜色输出。
//
// 输入布局：POSITION (float3)
// 根签名：  b0 = LineCB（viewProj）
// 拓扑：    D3D_PRIMITIVE_TOPOLOGY_LINELIST（顶点成对，每对一条线）
//==============================================================================

cbuffer LineCB : register(b0)
{
    row_major float4x4 gViewProj;   // 64B
};

struct VS_IN
{
    float3 pos : POSITION;
};

struct VS_OUT
{
    float4 posH : SV_POSITION;
};

VS_OUT VS(VS_IN vin)
{
    VS_OUT vout;
    vout.posH = mul(float4(vin.pos, 1.0f), gViewProj);
    return vout;
}

float4 PS(VS_OUT pin) : SV_Target
{
    // 骨骼线框固定颜色：青色（调试色，与场景网格区分）
    return float4(0.0f, 0.9f, 0.9f, 1.0f);
}
