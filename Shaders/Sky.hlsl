//=============================================================================
// Sky.hlsl - 天空盒着色器
// 基于 Frank Luna 的实现，适配当前 PBR 渲染管线
//=============================================================================

#include "Common_PBR.hlsl"

// =================================================================================================
// 顶点输入/输出
// =================================================================================================

struct VertexIn
{
	float3 PosL : POSITION;
	float3 NormalL : NORMAL;
	float2 TexC : TEXCOORD;
};

struct VertexOut
{
	float4 PosH : SV_POSITION;
	float3 PosL : POSITION; // 局部位置作为立方体贴图采样方向
};

// =================================================================================================
// 顶点着色器
// =================================================================================================

VertexOut VS(VertexIn vin)
{
	VertexOut vout;

	// 使用局部顶点位置作为立方体贴图采样方向
	vout.PosL = vin.PosL;

	// 变换到世界空间
	float4 posW = mul(float4(vin.PosL, 1.0f), gWorld);

	// 始终让天空盒围绕相机 (天空盒随相机移动)
	posW.xyz += gCameraPos;

	// 关键技巧：把深度钉在【远平面】，天空盒才不会被其他物体遮挡。
	// Reversed-Z（2026-11-30 迁移）：近=1 / 远=0，因此这里必须置 z = 0；
	//   正常 Z 时代用的是 `.xyww`（z/w = 1 = 远平面），迁移后 1 变成近平面 →
	//   天空盒会以最近深度通过 GREATER_EQUAL 并（深度写入 ALL）覆盖整个场景。
	//   w 保持不变，透视插值/裁剪行为与原来一致。
	float4 clipPos = mul(posW, gViewProj);
	clipPos.z = 0.0f; // 远平面（Reversed-Z）
	vout.PosH = clipPos;

	return vout;
}

// =================================================================================================
// 解析雾（2026-12-03）：天空不整体加雾（会丢失天空细节），只在地平线带融入雾色，
//   让"远端地形 → 雾 → 天空"无缝衔接，从而可以更激进地压低可见距离（剔除截断）。
#include "Fog.hlsl"
cbuffer cbFog : register(b3)
{
    FogParams gFog;
};

// 天空亮度乘子：LDR 天空贴图 ≤1，乘上后进入 HDR 区间，tonemap 才有高光可压
cbuffer SkyParams : register(b2)
{
	float gSkyIntensity; // 1.0 = 原样；游戏常用 2~5
	float3 gSkyPad;
};

// 像素着色器
// =================================================================================================

float4 PS(VertexOut pin) : SV_Target
{
	// 使用局部位置作为方向向量采样立方体贴图
	// 注意: 使用各向异性或线性采样，避免马赫带
	float3 skyColor = gEnvMap.Sample(gSamplerAnisotropicWrap, pin.PosL).rgb * gSkyIntensity;

	// 地平线带融雾（2026-12-03）：权重按 |dir.y| 衰减，天顶保持原样；
	//   雾强度取基础密度的温和映射，避免天空被整体染成雾色。
	if (gFog.SunColor.w > 0.5f)
	{
		const float3 dir = normalize(pin.PosL);
		const float horizon = saturate(1.0f - abs(dir.y));
		const float fogAmount = horizon * horizon * saturate(gFog.ColorDensity.w * 20.0f);
		skyColor = lerp(skyColor, gFog.ColorDensity.rgb, fogAmount);
	}
	return float4(skyColor, 1.0f);
}