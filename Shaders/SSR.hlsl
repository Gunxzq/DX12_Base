// ========================================================================
// SSR.hlsl — 屏幕空间反射（Screen Space Reflection）全屏 Quad Pass
//
// 阶段：RenderPhase::SSR（Lighting 之后、Transparent 之前），2026-08-12
// 输入：
//   t0  G-buffer 法线（R16G16B16A16_FLOAT，编码值 N*0.5+0.5，读取须 *2-1 解码）
//   t1  G-buffer 深度（D32→R32_FLOAT SRV，Reversed-Z：1=近 0=远）
//   t2  G-buffer 材质（R8G8B8A8_UNORM，G 通道粗糙度）
//   t3  HZB 射线链（本阶段启用，用于空域跳过）：内容 = **NDC 原样值**（Reversed-Z：1=近 0=远），
//       Max 归约 = cell 内**最近面**。2026-12-01 定案：构建端不做深度线性化，
//       线性化只在本文件比较的那一刻做（LinearizeNdc）。
//   t4  场景颜色（Lighting 输出，反射交点采样）
//   b0  cbPass（gViewProj/gInvViewProj/gCameraPos）
//
// UV 约定（2026-12-01 修正）：本文件所有 UV 一律为 **纹理空间**（原点左上、+V 向下），
//   与 lighting.hlsl 一致。NDC→UV 用 `0.5 - ndc.y*0.5`，UV→NDC 用 `1 - uv.y*2`。
//   此前 VS 输出 `ndc*0.5+0.5`（未翻转）导致 G-buffer 上下镜像读取 + worldPos 混搭。
// 输出：半分辨率反射图（R8G8B8A8：RGB=反射色，A=命中掩码 1/0）
//
// 算法（纯屏幕空间步进，参考 UE/Frostbite SSR 的基础形态）：
//   1. 每像素从 G-buffer 取法线 N + 深度 → 重建世界位置 worldPos
//   2. 反射方向 R = reflect(-V, N)（V = normalize(cameraPos - worldPos)）
//   3. 起点/终点投影到屏幕 → 沿屏幕直线按固定像素步长推进（uv 线性、深度对 1/w 线性）
//   4. 深度符号翻转即命中 → 段内二分 5 次细化 → 厚度 + 背面剔除校验
//   5. 命中 → 采样 sceneColor（反射色）+ 命中掩码；未命中 → 0 + 掩码 0
//   6. 水/光滑表面在 Transparent 采样反射图
// ========================================================================

Texture2D gNormalMap : register(t0);   // G-buffer 法线
Texture2D gSceneDepth : register(t1);  // G-buffer 深度（NDC）
Texture2D gMaterialMap : register(t2); // G-buffer 材质（G 通道粗糙度）
// t3 HZB 射线链：NDC 原样值（Reversed-Z：1=近 0=远），Max 归约 = cell 内**最近面**。
// 采样后须用 LinearizeNdc 转成视空间距离（米），才能与射线的米制深度比较。
// slice 恒为 0（单视口）；完整层级数由 cbSSR.gHzbMipCount 下发。
Texture2DArray<float> gHzb : register(t3);
Texture2D gSceneColor : register(t4); // Lighting 输出（反射交点采样）
TextureCube gEnvMap : register(t12);  // 环境 Cubemap（未命中/出屏补偿；仅合成阶段采样）

// 合成 pass 输入（2026-08-12 全场景光滑表面）：
Texture2D gSceneColorBase : register(t13); // 合成基底（sceneColor 拷贝——SSR 前场景，避免 RTV/SRV 同资源冲突）
Texture2D gSsrReflection : register(t14);  // 反射图（半分辨率，SsrManager 生成）

// 静态采样器（对齐 SsrRenderer 根签名：s1 PointClamp / s3 LinearClamp——规则 6：根签名须完整声明）
SamplerState gSamplerPointClamp : register(s1);  // 深度/G-buffer 精确采样
SamplerState gSamplerLinearClamp : register(s3); // 场景颜色/反射图线性采样

cbuffer cbSSR : register(b0)
{
    row_major float4x4 gViewProj;    // 相机 ViewProj（世界 → clip）
    row_major float4x4 gInvViewProj; // 相机 InvViewProj（clip → 世界）
    float4 gCameraPos;               // 相机世界位置（xyz）
    float2 gScreenSize;              // 全分辨率视口尺寸（= HZB mip0 尺寸）
    float2 gHalfScreenSize;          // 半分辨率反射图尺寸
    float gHzbMipCount;              // HZB 完整层级数（<=0 → 未启用，退化为逐 texel 步进）
    float gHzbDepthMul;              // 投影矩阵 r[2].z（仅本消费端线性化用，构建端不再需要）
    float gHzbDepthAdd;              // 投影矩阵 r[3].z（同上）
    float gSsrPad0;                  // 对齐填充（C++ 端同名同布局——规则 13 四端同步）
    float gSsrMipCount;              // 反射图 mip 层级数（<=1 → 固定 mip0；粗糙度选层上界）
    float gSsrMipScale;              // 粗糙度→mip 缩放（1 = 粗糙度铺满整链）
    float gEnvEnabled;               // 1 = t12 环境 Cubemap 已绑定（未命中/出屏补偿）
    uint gSsrFrameIndex;             // 帧相位（= FrameCount）：随机采样的时间序列（2026-12-02）
    float gSsrConeScale;             // 锥抖动强度（粗糙度² × 该系数；0 = 关闭随机采样）
    float gSsrPad1;                  // 对齐填充
    float gSsrPad2;                  // 对齐填充
    float gSsrPad3;                  // 对齐填充（cbSSR = 208B = 13 × 16B）
};

// 纹理空间 UV（原点左上、+V 向下）→ NDC（+Y 向上）。与 lighting.hlsl:98 同式。
float2 UvToNdc(float2 uv)
{
    return float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
}

// Reversed-Z NDC → 视空间距离（米）。
// **构建端不再线性化**（HZB 存 NDC 原样值，2026-12-01 定案），因此线性化只发生在本文件：
// 场景深度与 HZB 采样值都必须经过本函数转成米，两者才在同一度量下比较（少一侧 = 必然全错）。
float LinearizeNdc(float ndcZ)
{
    // 投影行向量约定：ndc.z = vz * Mul + Add  ⇒  vz = Add / (ndc.z - Mul)
    // 传系数而非 near/far：公式不依赖 Reversed-Z / LH-RH / 无限远平面等约定。
    if (gHzbDepthAdd == 0.0f)
        return ndcZ; // 系数缺失（未下发）→ 原样返回，退化为"看起来能用"的保守行为
    const float denom = ndcZ - gHzbDepthMul;
    return (abs(denom) > 1e-9f) ? (gHzbDepthAdd / denom) : 1.0e9f;
}

// NDC 深度 → 世界位置（经 InvViewProj）
float3 WorldPosFromDepth(float2 uv, float depth)
{
    float4 ndc = float4(UvToNdc(uv), depth, 1.0f);
    float4 world = mul(ndc, gInvViewProj);
    return world.xyz / world.w;
}

// NDC 深度 → 线性 view-space Z（P0，2026-08-12：NDC 深度非线性（1/z），远处压缩到近 1.0，
// 直接做绝对差阈值会导致远处几乎不命中 → 大面积纯黑。线性化后远处也能精确命中）
float LinearDepth(float2 uv, float ndcZ)
{
    float4 p = mul(float4(UvToNdc(uv), ndcZ, 1.0f), gInvViewProj);
    return p.z / p.w;
}

// ========================================================================
// 分层 DDA 辅助（2026-12-01：替代"固定像素/世界步长"，每步恰好跨到 cell 边界）
// ========================================================================

// HZB 第 mip 级的网格尺寸——必须与构建端 `max(1, size >> mip)` 逐字一致，
// 否则 DDA 的 cell 边界与 HZB 的归约单元错位 → 跳过判据落在错误的格上。
float2 HzbGridSize(uint mip)
{
    return max(floor(gScreenSize * exp2(-(float)mip)), 1.0f);
}

// 射线在参数 t 处的视空间深度（米）。
// 屏幕空间对 1/w 线性（硬件透视同款）⇒ w = 1/lerp(1/ws, 1/we, t)。
float RayZAt(float t, float invWStart, float invWEnd)
{
    return 1.0f / lerp(invWStart, invWEnd, t);
}

// mip 网格上的 DDA：给出 [tCur, tExit] 所占据的 cell，以及离开该 cell 的参数 t。
// 取两个轴中"先到边界"的那个，因此一步正好跨一格（既不重叠也不会从格中间切过去）。
void DdaCellExit(float tCur, float2 uvStart, float2 uvDelta, float2 gridSize, out int2 cell, out float tExit)
{
    const float2 pos = uvStart + uvDelta * tCur;
    cell = (int2)clamp(floor(pos * gridSize), float2(0.0f, 0.0f), gridSize - 1.0f);
    tExit = 1.0f;
    [unroll] for (int a = 0; a < 2; ++a)
    {
        if (abs(uvDelta[a]) < 1e-8f)
            continue; // 该轴不动 → 不会从这个轴穿出
        // 前进方向的下一个整数边界（格子边界在 uv 空间的坐标）
        const float boundary =
            (uvDelta[a] > 0.0f) ? ((float)cell[a] + 1.0f) / gridSize[a] : (float)cell[a] / gridSize[a];
        const float tb = (boundary - uvStart[a]) / uvDelta[a];
        if (tb > tCur)
            tExit = min(tExit, tb);
    }
    tExit = min(tExit, 1.0f);
    // 退化防御：tExit 必须严格大于 tCur，否则循环不再前进（数值极限/贴边情形）
    if (tExit <= tCur)
        tExit = min(tCur + 1.0e-5f, 1.0f);
}

// 屏幕空间步进：反射方向 R → 屏幕交点（返回命中掩码）
// P1（2026-08-12）：屏幕空间像素步进（每步固定像素数，替代均匀 16 步世界插值——
//   世界均匀步进在屏幕空间不均匀 → 远处大步跨像素 → 交点粗糙 → 块状/马赛克）
// 2026-12-01：改为**分层 DDA**——粗层按 cell 边界整格跳过，格内按 mip0 逐 texel 精判
float TraceReflection(float3 worldPos, float3 N, float3 R, out float2 hitUV)
{
    hitUV = 0.0f;

    // ── 步进常量（必须在首个使用点之前声明：HLSL 无隐式声明提升，先用后声明 = X3004）──
    const uint kMaxSteps = 128u;        // 迭代上限（结构性防御；实际步长由分层 DDA 的 cell 边界决定）
    const uint kRefineIters = 5u;       // mip0 命中段内的二分次数
    const float kNormalBias = 0.15f;    // 起点沿法线偏置（米）
    const float kRayOffset = 0.02f;     // 再沿 R 微偏（米）
    const float kMinThickness = 0.01f;  // 最小厚度（米）——2026-12-02 由 0.5 下调：
                                        //   过厚会把"表面背后的物体"误判为命中（出现打到背后颜色的反射）
    const float kRelThickness = 0.005f; // 相对厚度（1% × 视空间深度，原 2%）

    // 起点：沿【法线】偏置（自相交防护；沿 R 偏置无保证）+ 沿 R 微偏
    float3 rayOrigin = worldPos + N * kNormalBias + R * kRayOffset;

    // 起点屏幕坐标：NDC→UV 必须翻转 Y（D3D NDC Y 向上、纹理 V 向下；
    // 既有结论见 Docs/bugs/BugFix_HZB_NDC_UV_YFlip.md）
    float4 clipStart = mul(float4(rayOrigin, 1.0f), gViewProj);
    if (clipStart.w <= 0.0f)
        return 0.0f;
    float3 ndcStart = clipStart.xyz / clipStart.w;
    float2 uvStart = float2(ndcStart.x * 0.5f + 0.5f, 0.5f - ndcStart.y * 0.5f);
    float wStart = clipStart.w; // 视空间深度（D3D 透视投影：w = view z）

    // ── 屏幕空间步进 + 视空间深度（2026-11-30 改）──
    // uv 在屏幕上线性插值；深度用【视空间深度 w】，其插值对 1/w 线性
    // （硬件光栅化同款：1/w 在屏幕空间线性 ⇒ w = 1/invW），保证射线在 3D 空间是直线。
    // 命中判定直接在视空间深度上做差（单位=米），不再做 NDC/距离换算。
    // 终点：依次尝试 1000 → 200 → 40 → 8 米，取第一个仍在相机前方且未极端出屏的
    // （射线朝相机时远端点会跑到相机背后，w <= 0 → 投影翻转）
    static const float kSearchDist[4] = {1000.0f, 200.0f, 40.0f, 8.0f};
    float2 uvEnd = 0.0f;
    float wEnd = 0.0f;
    bool foundEnd = false;
    [unroll] for (uint k = 0u; k < 4u; ++k)
    {
        const float4 cE = mul(float4(rayOrigin + R * kSearchDist[k], 1.0f), gViewProj);
        if (cE.w <= 0.0f)
            continue;
        const float3 nE = cE.xyz / cE.w;
        const float2 uE = float2(nE.x * 0.5f + 0.5f, 0.5f - nE.y * 0.5f); // 同样翻转 Y
        if (any(uE < -1.0f) || any(uE > 2.0f))
            continue;
        uvEnd = uE;
        wEnd = cE.w;
        foundEnd = true;
        break;
    }
    if (!foundEnd)
        return 0.0f;

    // ── 射线参数化 ──
    // uv 线性插值；视空间距离对 1/w 线性插值（硬件透视同款）——
    // 这两点保证射线在 3D 空间是直线，才能与 HZB 的线性视深度直接比较。
    const float2 uvDelta = uvEnd - uvStart;
    const float screenDist = length(uvDelta * gScreenSize);
    if (screenDist < 1.0f)
        return 0.0f; // 反射方向在屏幕上退化（正对平面/沿视线）
    const float invWStart = 1.0f / wStart;
    const float invWEnd = 1.0f / wEnd;

    // ── 分层 DDA 初始化（2026-12-01 重写）──
    // 粗层：cell = 全屏 2^m 像素（与构建端 max(1,size>>m) 一致）。起始层级按屏幕跨度选，
    // 并被「≤ 射线屏幕长度」与 maxMip 双重钳制——cell 比整条射线还大 ⇒ 一步跨过整个行程 ⇒ 必然漏检。
    const bool hzbUsable = (gHzbMipCount > 0.5f);
    const uint maxMip = hzbUsable ? (uint)(gHzbMipCount - 0.5f) : 0u;
    const float kInitialCells = 48.0f; // 起始层级：整条射线约切 48 格（≈ 迭代预算的一半留给精判）
    const float kSkipMargin = 0.999f;  // 跳过相对余量：要求"明显更近"，浮点误差不得吃掉保守性
    const uint kDenseRetryPx = 4u;     // 非空粗格内每前进 N 个 texel 重试一次粗层测试（掠过几何后恢复跳过）
    uint startMip = 0u;
    if (hzbUsable)
    {
        startMip = (uint)ceil(log2(max(screenDist / kInitialCells, 1.0f)));
        startMip = min(startMip, maxMip);
        startMip = min(startMip, (uint)floor(log2(max(screenDist, 1.0f))));
    }

    // ── 遍历状态 ──
    // ① 粗层空域跳过与 ② mip0 逐 texel 精判是两个独立的 DDA，互不干扰：
    //   ① 整格都在最近面之前 ⇒ 一次跨到 cell 边界（保守，绝不会跨过交点）；
    //   ② 粗格判定为"非空"后记住它，其内部改为逐 texel 前进 + 符号翻转精判（精度 = 1 像素）。
    // 跳过时**不需要任何额外采样**就能把命中基准标定为"射线在表面前方"（跳过条件本身就证明了这点），
    // 因此旧版"跳过区结束后的第一格必然漏检"（hasPrev 被清空）不复存在。
    const int2 kNoDenseCell = int2(-2147483647, -2147483647);
    int2 denseCell = kNoDenseCell; // 已判定非空的粗格（在其内部不再重复做粗层测试）
    uint denseSteps = 0u;          // 非空粗格内已前进的 texel 数（到 kDenseRetryPx 重试一次粗层）
    float tCur = 0.0f;             // 当前格入口参数（单调不减）
    float prevDelta = 0.0f;        // 上一 texel 的 rayZ - sceneZ（<0 = 射线仍在表面前方）
    float tPrevSample = 0.0f;      // 上一 texel 的出口参数（二分区间下端）
    bool hasPrev = false;          // 是否已有基准样本

    [loop] for (uint iter = 0u; iter < kMaxSteps; ++iter)
    {
        if (tCur >= 1.0f)
            break;

        // ── ① 粗层空域跳过：按 cell 边界 DDA 推进，整格无交点则一次跨过去 ──
        if (hzbUsable)
        {
            const float2 coarseGrid = HzbGridSize(startMip);
            int2 coarseCell;
            float tCoarseExit;
            DdaCellExit(tCur, uvStart, uvDelta, coarseGrid, coarseCell, tCoarseExit);

            // 非空粗格内部不重复测试（否则同一格每 texel 都要多采一次 HZB）；
            // 每前进 kDenseRetryPx 个 texel 重试一次，掠过几何后立刻恢复整格跳过能力。
            const bool newCell = (coarseCell.x != denseCell.x || coarseCell.y != denseCell.y);
            if (newCell || denseSteps >= kDenseRetryPx)
            {
                // 本格沿射线的**最远点**（w(t) 沿直线单调，取两端较大者）
                const float dFar = max(RayZAt(tCur, invWStart, invWEnd), RayZAt(tCoarseExit, invWStart, invWEnd));
                // t3 内容 = NDC 原样值（Max 归约 = cell 内最近面）；线性化就在比较这一刻做
                const float cellNearest = LinearizeNdc(gHzb.Load(int4(coarseCell, 0, (int)startMip)));
                // 整格都在最近面之前 ⇒ 格内不可能有交点（足迹完整覆盖，保守成立）
                if (dFar < cellNearest * kSkipMargin)
                {
                    tCur = tCoarseExit;
                    prevDelta = -1.0f; // 跳过条件已证明射线在该格所有表面前方 → 基准免费标定
                    tPrevSample = tCur;
                    hasPrev = true;
                    denseCell = kNoDenseCell;
                    denseSteps = 0u;
                    continue;
                }
                denseCell = coarseCell;
                denseSteps = 0u;
            }
        }

        // ── ② mip0：逐 texel 前进（格边界 DDA，1 像素/步）+ 符号翻转精判 ──
        int2 pixelCell;
        float tExit;
        DdaCellExit(tCur, uvStart, uvDelta, gScreenSize, pixelCell, tExit);
        const float tMid = 0.5f * (tCur + tExit);
        const float2 uvMid = uvStart + uvDelta * tMid;
        if (any(uvMid < 0.0f) || any(uvMid > 1.0f))
            break; // 出屏：屏幕空间反射的固有限制

        const float rayZ = RayZAt(tMid, invWStart, invWEnd);
        const float sceneNdc = gSceneDepth.SampleLevel(gSamplerPointClamp, uvMid, 0).r;
        if (sceneNdc <= 0.001f)
        {
            // 天空 / 未写深度（Reversed-Z 远值 = 0）→ 本 texel 无交点，基准标定后前进
            prevDelta = -1.0f;
            tPrevSample = tExit;
            hasPrev = true;
            tCur = tExit;
            ++denseSteps;
            continue;
        }

        const float delta = rayZ - LinearizeNdc(sceneNdc);
        if (hasPrev && prevDelta < 0.0f && delta >= 0.0f)
        {
            // ── 命中候选：在 [tPrevSample, tExit] 内二分 kRefineIters 次 ──
            // t 空间插值等价世界空间二分（uv 与 1/w 都是 t 的仿射函数），无需往返投影。
            float tLo = max(tPrevSample, tCur);
            float tHi = tExit;
            [unroll] for (uint b = 0u; b < kRefineIters; ++b)
            {
                const float tM = 0.5f * (tLo + tHi);
                const float2 uvM = uvStart + uvDelta * tM;
                const float rayZM = RayZAt(tM, invWStart, invWEnd);
                const float sceneDepthM = gSceneDepth.SampleLevel(gSamplerPointClamp, uvM, 0).r;
                if (sceneDepthM <= 0.001f)
                {
                    tLo = tM; // 中点仍是天空 → 交点更靠后
                    continue;
                }
                if (rayZM - LinearizeNdc(sceneDepthM) >= 0.0f)
                    tHi = tM; // 已越过表面 → 交点更靠前
                else
                    tLo = tM;
            }

            const float tHit = 0.5f * (tLo + tHi);
            const float2 uvHit = uvStart + uvDelta * tHit;
            const float rayZHit = RayZAt(tHit, invWStart, invWEnd);
            const float sceneDepthHit = gSceneDepth.SampleLevel(gSamplerPointClamp, uvHit, 0).r;

            if (sceneDepthHit > 0.001f)
            {
                const float sceneZHit = LinearizeNdc(sceneDepthHit);
                const float over = rayZHit - sceneZHit; // 米（视空间距离差）
                const float thickness = max(kMinThickness, kRelThickness * sceneZHit);
                if (over >= 0.0f && over <= thickness)
                {
                    // 背面剔除：命中面法线与反射方向同向 → 鬼影，跳过继续前进
                    const float3 hitN =
                        normalize(gNormalMap.SampleLevel(gSamplerPointClamp, uvHit, 0).xyz * 2.0f - 1.0f);
                    if (dot(hitN, R) <= 0.0f)
                    {
                        hitUV = uvHit;
                        return 1.0f;
                    }
                }
            }
            // 未接受（厚度/背面）→ 继续沿射线前进
        }

        prevDelta = delta;
        tPrevSample = tExit;
        hasPrev = true;
        tCur = tExit;
        ++denseSteps;
    }
    return 0.0f;
}

// ========================================================================
// VS：全屏 Quad（4 顶点 TRIANGLESTRIP，SV_VertexID 生成）
// ========================================================================
struct VSOut
{
    float4 PosH : SV_POSITION;
    float2 UV : TEXCOORD;
};

VSOut VS(uint vertexID : SV_VertexID)
{
    VSOut vout;
    // 全屏 quad（无 IA，SV_VertexID 生成——CullMode=NONE 必需，规则 5）
    vout.PosH = float4((vertexID == 1) ? 3.0f : -1.0f, (vertexID == 2) ? 3.0f : -1.0f, 0.0f, 1.0f);
    // 纹理空间 UV（原点左上、+V 向下）：屏幕顶 ndc.y=+1 → uv.y=0（与 lighting.hlsl:83 一致）。
    // 2026-12-01 修正：原 `PosH.xy*0.5+0.5` 未翻转 Y → G-buffer 上下镜像读取。
    vout.UV = float2(vout.PosH.x * 0.5f + 0.5f, 0.5f - vout.PosH.y * 0.5f);
    return vout;
}

// ========================================================================
// PS：屏幕空间反射 → 半分辨率反射图
// ========================================================================
// ============================================================================
// 随机采样工具（2026-12-02：stochastic SSR）
//   相位 = 全局帧号（gSsrFrameIndex = FrameCount）→ 与 TAA 的 Halton 相位同源；
//   像素 hash 再把同帧的各像素打散，避免整屏朝同一方向抖。
//   单帧只有 1 条射线（抖动后），噪点靠 TAA 时域累积收敛（见 TemporalAA.md §8）。
// ============================================================================
float HaltonSeq(uint index, uint base)
{
    float f = 1.0f, r = 0.0f;
    uint i = index;
    while (i > 0)
    {
        f /= (float)base;
        r += f * (float)(i % base);
        i /= base;
    }
    return r;
}

float Hash12(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031f);
    p3 += dot(p3, p3.yzx + 33.33f);
    return frac((p3.x + p3.y) * p3.z);
}

// Duff 等人的正交基（无分支、数值稳定）：由单位向量 R 造切线 T/B
void BuildTangentBasis(float3 R, out float3 T, out float3 B)
{
    const float s = (R.z >= 0.0f) ? 1.0f : -1.0f;
    const float a = -1.0f / (s + R.z);
    const float b = R.x * R.y * a;
    T = float3(1.0f + s * R.x * R.x * a, s * b, -s * R.x);
    B = float3(b, s + R.y * R.y * a, -R.y);
}

float4 PS(VSOut pin) : SV_Target
{
    float2 uv = pin.UV;

    // 从 G-buffer 取法线 + 深度 + 粗糙度（Material: R=Metallic, G=Roughness, B=AO——color.hlsl L142）
    // 法线是编码值（color.hlsl:164 写 N*0.5+0.5），此处解码一次
    float3 N = normalize(gNormalMap.Sample(gSamplerPointClamp, uv).xyz * 2.0f - 1.0f);
    float depth = gSceneDepth.Sample(gSamplerPointClamp, uv).r;
    float roughness = gMaterialMap.Sample(gSamplerPointClamp, uv).g;

    // 天空/未写 G-buffer → 无反射（掩码 0）
    if (depth <= 0.001f) // Reversed-Z：远值 = 0
        return float4(0.0f, 0.0f, 0.0f, 0.0f);

    // 重建世界位置 + 反射方向
    float3 worldPos = WorldPosFromDepth(uv, depth);
    float3 V = normalize(gCameraPos.xyz - worldPos);
    float3 R = reflect(-V, N);

    // ── 随机采样（stochastic，2026-12-02）──
    // 在粗糙度锥内抖动反射方向：相位来自全局帧号（与 TAA 同源），像素 hash 再打散。
    // 粗糙度=0（镜面）时锥角为 0 → 仍完全确定；粗糙表面靠 TAA 时域累积收敛噪点。
    if (gSsrConeScale > 0.0f)
    {
        const uint phase = gSsrFrameIndex & 15u; // 16 相位循环
        float2 jr = float2(HaltonSeq(phase + 1u, 2u), HaltonSeq(phase + 1u, 3u));
        jr = frac(jr + Hash12(uv * gHalfScreenSize)); // 同帧逐像素打散
        float3 T, B;
        BuildTangentBasis(R, T, B);
        const float cone = roughness * roughness * gSsrConeScale;
        R = normalize(R + (T * ((jr.x - 0.5f) * 2.0f) + B * ((jr.y - 0.5f) * 2.0f)) * cone);
    }

    // 掠射角回退（反射方向与视线接近平行 → 屏幕步进退化）
    float NdotV = saturate(dot(N, V));
    if (NdotV < 0.1f)
        return float4(0.0f, 0.0f, 0.0f, 0.0f);

    // 屏幕空间步进找交点（传入法线：起点需沿法线偏置以避免自相交）
    float2 hitUV;
    float hitMask = TraceReflection(worldPos, N, R, hitUV);

    if (hitMask > 0.5f)
    {
        // 命中 → 采样 sceneColor（反射色）+ 命中掩码 1
        float3 reflectColor = gSceneColor.SampleLevel(gSamplerLinearClamp, hitUV, 0).rgb;
        // 屏幕边缘淡出（2026-08-12 对齐 FlaxEngine RayAttenBorder：反射交点接近屏幕边界时
        // 掩码衰减——避免反射图边缘硬切黑/生硬边界；水采样时边缘平滑过渡到天空盒）
        float2 boundary = abs(hitUV - 0.5f) * 2.0f;
        float edgeFade = 1.0f - saturate((max(boundary.x, boundary.y) - 0.8f) * 5.0f);
        return float4(reflectColor, edgeFade);
    }
    // 未命中 → 掩码 0（水回退天空盒环境反射）
    return float4(0.0f, 0.0f, 0.0f, 0.0f);
}

// ========================================================================
// CompositePS：SSR 合成（全场景光滑表面，非仅水面）
//   基底(t13) + 反射图(t14，mip 链) + G-buffer(粗糙度/法线/深度) + 环境 Cubemap(t12)
//   = 联合双边上采样（半→全屏）→ 按粗糙度选 mip → 菲涅尔叠加
//   未命中/出屏（掩码 A 不足）的部分按 (1-A) 混入环境反射，消除硬切
// ========================================================================

// 联合双边上采样（joint bilateral）：2×2 半分辨率 tap，权重取自**同屏幕位置的全分辨率**
// 法线/深度（这正是它与普通双线性的区别），并按 tap 的命中掩码加权。
// 返回 float4(RGB 反射色, A = 加权平均命中掩码)。
//   深度容差随距离缩放（近处严、远处松），法线用 dot 幂——两者共同阻止跨边缘漏光。
float4 BilateralReflection(float2 uv, float centerZ, float3 centerN, float mip)
{
    const float2 halfTexel = 1.0f / max(gHalfScreenSize, 1.0f);
    const float2 origin = uv - halfTexel * 0.5f; // 全屏像素落在 4 个半分辨率 texel 之间
    const float zTol = max(0.05f, centerZ * 0.02f);

    float3 sumColor = 0.0f;
    float sumMask = 0.0f;
    float sumWeight = 0.0f;

    [unroll] for (int y = 0; y < 2; ++y)
    {
        [unroll] for (int x = 0; x < 2; ++x)
        {
            const float2 tapUV = origin + float2((float)x, (float)y) * halfTexel;
            const float4 tap = gSsrReflection.SampleLevel(gSamplerLinearClamp, tapUV, mip);

            const float tapNdc = gSceneDepth.SampleLevel(gSamplerPointClamp, tapUV, 0).r;
            const float3 tapN = normalize(gNormalMap.SampleLevel(gSamplerPointClamp, tapUV, 0).xyz * 2.0f - 1.0f);
            const float tapZ = LinearizeNdc(tapNdc);

            const float wDepth = exp(-abs(tapZ - centerZ) / zTol);
            const float wNormal = pow(saturate(dot(tapN, centerN)), 8.0f);
            const float wCase = wDepth * wNormal + 1e-4f; // 极小兜底，避免全零权重

            sumColor += tap.rgb * (wCase * tap.a); // 颜色只累计命中样本
            sumMask += tap.a * wCase;
            sumWeight += wCase;
        }
    }

    const float maskAvg = (sumWeight > 1e-5f) ? (sumMask / sumWeight) : 0.0f;
    const float3 color = (sumMask > 1e-5f) ? (sumColor / sumMask) : 0.0f;
    return float4(color, maskAvg);
}

float4 CompositePS(VSOut pin) : SV_Target
{
    float2 uv = pin.UV;

    // 基底 = SSR 前场景颜色（合成输入，非 RTV 直读——避免同资源读写冲突）
    float3 baseColor = gSceneColorBase.SampleLevel(gSamplerLinearClamp, uv, 0).rgb;

    float roughness = gMaterialMap.Sample(gSamplerPointClamp, uv).g;
    float metallic = gMaterialMap.Sample(gSamplerPointClamp, uv).r;

    // 天空无反射
    float depth = gSceneDepth.Sample(gSamplerPointClamp, uv).r;
    if (depth <= 0.001f) // Reversed-Z：远值 = 0
        return float4(baseColor, 1.0f);

    // Specular 颜色（FlaxEngine GetSpecularColor：金属 = albedo，非金属 = 0.04）
    float3 worldPos = WorldPosFromDepth(uv, depth);
    float3 V = normalize(gCameraPos.xyz - worldPos);
    // 法线是编码值（color.hlsl:164 写 N*0.5+0.5）——此处同样需要解码（2026-12-01 补）
    float3 N = normalize(gNormalMap.Sample(gSamplerPointClamp, uv).xyz * 2.0f - 1.0f);
    float NoV = saturate(dot(N, V));
    float3 specularColor = lerp(0.04f, baseColor.rgb, metallic);

    // ① 粗糙度选层：光滑面看 mip0（锐利），粗糙面看粗 mip（预滤波模糊）
    //    mip 链由 SsrMip.cs.hlsl 逐级 2×2 盒式降采样生成；掩码在粗层自然退化为覆盖率
    const float mipMax = max(gSsrMipCount - 1.0f, 0.0f);
    const float reflMip = saturate(roughness * gSsrMipScale) * mipMax;

    // ② 双边滤波上采样：半分辨率 → 全分辨率（法线/深度引导，抑制边缘漏光）
    const float centerZ = LinearizeNdc(depth);
    const float4 refl = BilateralReflection(uv, centerZ, N, reflMip);

    // ③ 屏幕外补偿：未命中/出屏（掩码不足）的部分混入环境反射，避免硬切黑边
    //    环境未绑定时 envColor = 0 → 退化为"仅 SSR 命中的部分有反射"
    float3 envColor = 0.0f;
    if (gEnvEnabled > 0.5f)
    {
        const float3 R = reflect(-V, N);
        envColor = gEnvMap.SampleLevel(gSamplerLinearClamp, R, roughness * 4.0f).rgb;
    }
    const float3 reflectionColor = lerp(envColor, refl.rgb, refl.a);

    // 反射合成（对齐 FlaxEngine SSR.shader PS_CombinePass）：
    //   light.rgb += reflections × EnvBRDF(specularColor, roughness, NoV)
    // 无 PreIntegratedGF 查找表 → Schlick 近似：F0 按金属度（非金属 0.04 / 金属 = albedo），
    // roughness 衰减 (1-roughness)²。正视时非金属反射极弱（0.04×fade），
    // 掠射角 Fresnel→1 才显著——这正是水泥/沥青该有的观感；金属 F0=albedo → 全程强反射。
    float3 fresnel = specularColor + (1.0f - specularColor) * pow(1.0f - NoV, 5.0f);
    float roughnessFade = (1.0f - roughness) * (1.0f - roughness);
    float3 envBRDF = fresnel * roughnessFade;

    // 反射强度控制（2026-12-01 修订，对齐现代引擎做法）：**不再对非金属打固定折扣**。
    // 强度完全由 Fresnel × 粗糙度衰减决定：
    //   非金属 F0≈0.04 → 正视时反射≈0（水泥/草木看着仍是哑光），掠射角 Fresnel→1 才出现倒影；
    //   金属   F0=albedo → 全程强反射。
    // 未命中处的 reflectionColor 已由 lerp(envColor, ssr, mask) 换成环境反射，
    // 等价于"用 SSR 替换命中部分的 specular IBL"，所以这里不需要额外的材质类型判别。
    // 只有粗糙度参与收束（粗糙表面不该有锐利 SSR，能量交给环境反射）。
    float reflectionStrength = 1.0f - roughness * 0.9f;

    float3 finalColor = baseColor + reflectionColor * envBRDF * reflectionStrength;
    return float4(finalColor, 1.0f);
}
