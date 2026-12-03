// ShadowSampling.hlsl
// 阴影采样函数库

#pragma enable_unbounded_descriptor_tables

#ifndef SHADOW_SAMPLING_HLSL
#define SHADOW_SAMPLING_HLSL

// ============================================================================
// 阴影常量（从 CPU 上传的 StructuredBuffer）
// ============================================================================

struct ShadowParams
{
    uint Type;                        // 0=Directional, 1=Point (2=Spot 预留)
    uint ShadowMapIndex;              // gShadowMaps[] 纹理索引
    float ShadowMapSize;              // PCF 纹素步长
    float ShadowStrength;             // 阴影强度
    float Bias;                       // 深度偏移
    float NormalBias;                 // 法线偏移（点光源=0）
    float2 Pad1;                      // 对齐到 16 字节边界
    float3 LightPosition;             // 点光源位置（方向光=0）
    float Range;                      // 点光源衰减范围（方向光=0）
    row_major float4x4 LightViewProj; // 方向光 VP 矩阵（点光源填 0）
};

// ============================================================================
// 资源绑定
// ============================================================================

StructuredBuffer<ShadowParams> gShadowParams : register(t11, space1);
Texture2DArray gShadowMaps[] : register(t14, space1);

// ============================================================================
// 辅助函数
// ============================================================================

// 计算阴影贴图 UV 和深度比较值
float2 ComputeShadowUV(float4 shadowPos)
{
    // 透视除法
    float3 proj = shadowPos.xyz / shadowPos.w;
    // 从 [-1,1] 映射到 [0,1]
    float2 uv = float2(proj.x * 0.5f + 0.5f, 1.0f - (proj.y * 0.5f + 0.5f));
    return uv;
}

// 方向光阴影采样
float SampleDirShadow(uint shadowIdx, float3 worldPos, float3 normal, float3 lightDir)
{
    ShadowParams shadow = gShadowParams[shadowIdx];

    // 法线偏移（Normal Offset Shadows，变换前应用）
    // 2026-12-03 修正：此前沿 **lightDir** 偏移——对竖直墙面（法线水平）语义无效，只是把
    //   采样点沿光射线推移；结果屋顶（面向光）与墙体（掠射）被"两种不同方式"处理，
    //   贴面处（屋顶压在墙体上）最脆弱，正是"上下关系错乱"的观感来源之一。
    //   正确做法：沿接收面**法线**推向光源（墙面水平前移、屋顶竖直前移）。
    float3 nrmSafe = dot(normal, normal) > 1e-8f ? normalize(normal) : float3(0.0f, 1.0f, 0.0f);
    float3 offsetWorldPos = worldPos + nrmSafe * shadow.NormalBias;
    float4 shadowPos = mul(float4(offsetWorldPos, 1.0f), shadow.LightViewProj);

    // 透视除法
    float3 projCoords = shadowPos.xyz / shadowPos.w;

    // 超出阴影范围检查（使用归一化后的坐标）
    if (projCoords.z < 0.0f || projCoords.z > 1.0f)
    {
        return 1.0f;
    }

    // UV 坐标：从 [-1,1] 映射到 [0,1]，且翻转 Y（因为 DX 纹理坐标原点在左上角）
    float2 uv = ComputeShadowUV(shadowPos);
    const float texelSize = 1.0f / shadow.ShadowMapSize;

    // 边界淡出（2026-08-15 P0，用户定案）：UV 距 [0,1] 边界 < fadeRange（2 texel）时
    // 平滑过渡到无阴影（1.0）——消除"相机角度导致某些子网格阴影硬切消失"（正交盒边缘）。
    // 真正越界（edgeDist < 0）仍 return 1.0，但 fadeRange 内已衰减到接近 1.0，跳变不可见。
    const float fadeRange = texelSize * 2.0f;
    float edgeDist = min(min(uv.x, 1.0f - uv.x), min(uv.y, 1.0f - uv.y));
    if (edgeDist < 0.0f)
    {
        return 1.0f;
    }
    float fadeFactor = saturate(edgeDist / fadeRange); // 0=贴边界（无阴影）→ 1=远离边界（正常）

    // 2026-12-03 修正：方向光采样此前**完全没用 Bias**（`LightManager` 配了 0.005，但只有
    //   点光分支读到它）→ 屋顶/墙体这类贴面几何缺接收侧容差。
    //   Reversed-Z 下"越近数值越大"，比较用 GREATER（lit = 接收值 ≥ 遮挡值），
    //   因此偏置要**加**在接收值上（把接收点推向光源），等价于标准 Z 下的 z - bias。
    //   `shadow.Bias` 由 CPU 端按「2 texel 世界尺寸 ÷ 正交深度跨度」换算成 NDC（见 LightManager）。
    //
    // ── 2026-12-03 补充：**接收侧斜率缩放容差**（对齐大型引擎，UE VSM receiver-plane bias 思路）──
    //   只给常数容差不够：阴影一个 texel 内可能横跨很大一段深度（掠射面），接收像素与 texel 存的
    //   深度差值随之放大 → 掠射面出现自阴影（"正对光源的面/墙脚出现一层多余阴影"）。
    //   大型引擎把消 acne 的主导权放在接收侧：按该像素所在平面在光空间的深度变化率给容差——
    //   正对光源（NL≈1，slope≈0）只需常数项；掠射（NL→0，slope=tanθ 大）容差成比例放大。
    //   这里用**解析式**而非 ddx/ddy：本函数在 `[branch]` 分歧流内被调用，硬件导数结果未定义。
    //   tanθ = sqrt(1-NL²)/NL，NL 下限 0.15 防止放大失控（≈6.6 倍封顶）。
    const float kSlopeBiasScale = 1.0f; // 每单位 tanθ 追加一个基础容差
    float3 LtoLight = normalize(-lightDir); // light.Direction = 光传播方向 → 取反为指向光源
    float ndl = saturate(dot(nrmSafe, LtoLight));
    float tangent = sqrt(max(0.0f, 1.0f - ndl * ndl)) / max(ndl, 0.15f);
    float receiverBias = shadow.Bias * (1.0f + kSlopeBiasScale * tangent);
    float compareDepth = projCoords.z + receiverBias;

    // PCF 采样
    float shadowFactor = 0.0f;

    for (int x = -1; x <= 1; ++x)
    {
        for (int y = -1; y <= 1; ++y)
        {
            float2 offsetUV = uv + float2(x, y) * texelSize;
            shadowFactor += gShadowMaps[NonUniformResourceIndex(shadow.ShadowMapIndex)].SampleCmpLevelZero(
                gShadowSampler, float3(offsetUV, 0), compareDepth);
        }
    }

    shadowFactor /= 9.0f;
    // 边缘淡出混合：贴边界时衰减到无阴影（1.0）
    shadowFactor = lerp(1.0f, shadowFactor, fadeFactor);
    return lerp(1.0f, shadowFactor, shadow.ShadowStrength);
}

// 点光源阴影采样（6 独立面，gShadowMaps[ShadowMapIndex + face]）
// nearZ 必须与 CPU 端 LightManager::ComputePointShadowMatrices 一致
static const float kPointShadowNearZ = 1.0f;

float SamplePointShadow(uint index, float3 worldPos)
{
    ShadowParams shadow = gShadowParams[index];
    float3 L = worldPos - shadow.LightPosition;
    float distance = length(L);

    if (distance >= shadow.Range)
        return 1.0f;

    float3 dir = L / distance;
    float3 absDir = abs(dir);

    // 确定 cube 面 + 计算 UV + 获取 view_z（沿面视线方向的距离）
    uint face;
    float viewZ;
    float2 uv;

    [branch] if (absDir.x >= absDir.y && absDir.x >= absDir.z)
    {
        viewZ = abs(L.x);
        if (dir.x >= 0)
        {
            face = 0;
            uv = float2(-dir.z, dir.y) / absDir.x;
        } // +X
        else
        {
            face = 1;
            uv = float2(dir.z, dir.y) / absDir.x;
        } // -X
    }
    else if (absDir.y >= absDir.z)
    {
        viewZ = abs(L.y);
        if (dir.y >= 0)
        {
            face = 2;
            uv = float2(dir.x, -dir.z) / absDir.y;
        } // +Y
        else
        {
            face = 3;
            uv = float2(dir.x, dir.z) / absDir.y;
        } // -Y
    }
    else
    {
        viewZ = abs(L.z);
        if (dir.z >= 0)
        {
            face = 4;
            uv = float2(dir.x, dir.y) / absDir.z;
        } // +Z
        else
        {
            face = 5;
            uv = float2(-dir.x, dir.y) / absDir.z;
        } // -Z
    }

    // [-1, 1] → [0, 1], flip Y for DX
    uv = uv * 0.5f + 0.5f;
    uv.y = 1.0f - uv.y;

    // 计算与阴影贴图存储深度一致的比较值——**Reversed-Z**（引擎全链约定，见 Depth/DepthConvention.h）
    //   标准 Z：z_std = Q * (1 - n/z)，Q = f/(f-n)（近 0 远 1）
    //   反向 Z：z_rev = 1 - z_std = Q * (n/z) - (Q - 1)（近 1 远 0）
    //   自检：z = n → 1；z = f → 0，与 2048 阴影图的写入端（Depth::PerspectiveFovLH）一致。
    //   bias 符号：反向 Z 下"越近数值越大"，比较用 GREATER_EQUAL，因此要**加** bias 把比较值推向近处，
    //   才等价于标准 Z 下 "z - bias" 的消除 acne 效果（此前沿用了标准 Z 的减号，方向相反）。
    float farZ = shadow.Range;
    float Q = farZ / (farZ - kPointShadowNearZ);
    float compareDepth = Q * (kPointShadowNearZ / viewZ) - (Q - 1.0f) + shadow.Bias;

    uint shadowIdx = shadow.ShadowMapIndex;
    float sampled = gShadowMaps[NonUniformResourceIndex(shadowIdx)].SampleCmpLevelZero(
        gShadowSampler, float3(uv, face), compareDepth);

    return lerp(1.0f, sampled, shadow.ShadowStrength);
}

// 聚光灯阴影采样（透视投影，通过 gShadowParams 统一读取参数）
float SampleSpotShadow(uint index, float3 worldPos, float3 normal)
{
    ShadowParams shadow = gShadowParams[index];

    // 变换到光源裁剪空间（透视投影）
    float4 shadowPos = mul(float4(worldPos, 1.0f), shadow.LightViewProj);

    // 透视除法
    float3 projCoords = shadowPos.xyz / shadowPos.w;

    if (projCoords.z < 0.0f || projCoords.z > 1.0f)
        return 1.0f;

    float2 uv = ComputeShadowUV(shadowPos);

    if (uv.x < 0.0f || uv.x > 1.0f || uv.y < 0.0f || uv.y > 1.0f)
        return 1.0f;

    // 法线偏移
    float3 offsetWorldPos = worldPos + normalize(shadow.LightPosition - worldPos) * shadow.NormalBias;
    shadowPos = mul(float4(offsetWorldPos, 1.0f), shadow.LightViewProj);
    uv = ComputeShadowUV(shadowPos);

    float compareDepth = shadowPos.z / shadowPos.w;

    // PCF 采样
    float shadowFactor = 0.0f;
    const float texelSize = 1.0f / shadow.ShadowMapSize;

    for (int x = -1; x <= 1; ++x)
    {
        for (int y = -1; y <= 1; ++y)
        {
            float2 offsetUV = uv + float2(x, y) * texelSize;
            shadowFactor += gShadowMaps[NonUniformResourceIndex(shadow.ShadowMapIndex)].SampleCmpLevelZero(
                gShadowSampler, float3(offsetUV, 0), compareDepth);
        }
    }

    shadowFactor /= 9.0f;
    return lerp(1.0f, shadowFactor, shadow.ShadowStrength);
}

// ============================================================================
// 统一阴影采样入口 — 根据 Light.Type 分派到对应子方法
// ============================================================================
float SampleShadow(Light light, float3 worldPos, float3 normal)
{
    [branch]
    if (light.Type == 0) // Directional
    {
        return SampleDirShadow(light.ShadowMapIndex, worldPos, normal, light.Direction.xyz);
    }
    else if (light.Type == 1) // Point
    {
        return SamplePointShadow(light.ShadowMapIndex, worldPos);
    }
    else // Spot
    {
        return SampleSpotShadow(light.ShadowMapIndex, worldPos, normal);
    }
}

#endif // SHADOW_SAMPLING_HLSL