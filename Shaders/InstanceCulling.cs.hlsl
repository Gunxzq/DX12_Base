// ============================================================================
// InstanceCulling.cs.hlsl — L2b GPU 实例剔除【阶段一：剔除 + 计数 + 写可见列表】
//
// 三阶段 GPU 流式压缩（2026-08-23 用户定案，ThreePassCompact.md）：
//   阶段一（本文件）：逐实例剔除 → 可见 → 累计组计数 groupCounts + 写可见列表
//                     visibleList（(groupId, 源槽位) 对）。
//                     ——2026-08-23 精简：间接绘制参数（instanceCount）处理已迁移到阶段三
//                     （合并阶段统一回填 InstanceCount/StartInstanceLocation/startInst），
//                     阶段一不再访问 gDrawCommands（u0 移除），纯剔除+计数+写列表。
//   阶段二（InstanceCullPrefixSum.cs.hlsl）：groupCounts 前缀和 → groupOffsets[groupId]
//   阶段三（InstanceCullCompact.cs.hlsl）：遍历 visibleList → 按 groupOffsets[groupId] +
//                     组内原子计数器 → 将源实例数据直接拷贝到紧凑列表 compactList 连续位置；
//                     回填命令 instanceCount=groupCounts / startInst/StartInstanceLocation=
//                     groupOffsets[groupId]。
//   VS（color.hlsl）改读 gCompactInstanceList[gStartInstance + instanceID]（紧凑列表直接存
//   实例数据，无间接寻址）——解决"剔除后批内可见实例不连续 → 连续读取错位"。
//
// 输入：
//   t0: StructuredBuffer<CullData> gCullData（剔除输入——worldPos/boundingRadius/AABB/
//       groupId/srcSlot，80B；groupId = 合批命令索引，srcSlot = 合并段源槽位）
//   t1: Texture2D<float> gHzb（L3 HZB 遮挡测试输入，上一帧深度 mip 链；gHzbMipCount==0 禁用）
//   b0: CullParams（视锥 6 平面 + 实例总数 + 任务标记）
// 输出：
//   u1: RWStructuredBuffer<uint> gGroupCounts（每批可见计数——阶段二前缀和输入）
//   u2: RWStructuredBuffer<uint2> gVisibleList（可见 (groupId, srcSlot) 对——阶段三输入）
//   u3: RWBuffer<uint> gVisibleCount（可见实例总数——原子计数器，阶段三遍历上限）
// ============================================================================

struct CullData
{
    float4 worldPos;  // 0-15B 世界坐标 xyz（w 预留）
    uint viewMask;    // 16-19B 全局可见性位掩码（Bit0=主视口，Bit1-15=CSM，Bit16-31=光源）
    uint flags;         // 20-23B 标志位：bit0=投射阴影；bit1=允许雾距离截断（opt-in）
    uint groupId;     // 24-27B 合批命令段内索引（CS 经 批次段表[seg] + groupId 定位命令）
    uint srcSlot;     // 28-31B 合并段源槽位（阶段三按此从源实例段拷贝到紧凑列表）

    float4 aabbMin; // 32-47B 世界空间 AABB 最小角（HZB 遮挡测试 8 角点投影）
    float4 aabbMax; // 48-63B 世界空间 AABB 最大角（w 复用为 boundingRadius）
}; // 64B（与 C++ CullData 逐字节一致；两个 float4 天然 16B 对齐，无需填充字段）

struct ViewFrustumData
{
    float4 planes[6];            // 当前视口的视锥平面
    row_major float4x4 viewProj; // 当前视口矩阵（用于 HZB 投影和光源锥体）
    float4 lightPosRange;        // 光源位置 xyz + 范围 w（可选，供点光剔除优化）
    uint hzbIndex;               // 对应 HZB 的 Slice 索引；0xFFFFFFFF = 无HZB（如阴影）
    uint hzbMipCount;            // 该 HZB 的 Mip 层级数；0 = 禁用
    uint viewBit;                // 该视口对应的位掩码（如 1u << 5）
    uint ViewFrustumDataPad0;    // Padding 补齐（4B）
};

cbuffer CullParams : register(b0)
{
    float2 gScreenSize;     // 视口尺寸（mip 选择 + 屏幕坐标换算）
    uint gInstanceCount;    // 实例总数
    uint gViewCount;        // 视口总数
    uint gSegmentCount;     // 构建器段数（0/1 = 单段退化：groupId 即全局命令索引）
    uint gBatchCount;       // 批次数（命令数）
    // 2026-11-01：原为 `uint CullParamsPad0[2];` —— 数组在 DXBC 下按 16B 元素对齐，
    // 会被放到 offset 32（元素 32/48），总长被撑到 64B，而 C++ 侧 CullParams 是 32B →
    // RenderDoc 报 “64 bytes needed, 32 provided”。已用两个标量替代，保持 32B。
    uint gCullingViewIndex; // 24-27（2026-12-02 M1：0xFFFFFFFF = 全部视口；具体值 = 只服务该视口）
    float gMaxViewDistance; // 28-31（2026-12-03：雾的最大可见距离 m；0 = 禁用截断，仅主视口生效）
};

StructuredBuffer<CullData> gCullData : register(t0);
Texture2DArray<float> gHzbArray : register(t1); // HZB 数组（Slice 索引 = 视口索引）
StructuredBuffer<ViewFrustumData> gViewFrustums : register(t4);

// 2026-08-23 三阶段：阶段一输出（流式压缩中间量——CPU 每帧清零/上传，见 FrameSync 接线）
RWStructuredBuffer<uint> gGroupCounts : register(u1);  // 每批可见计数（大小 = 批数 = 命令数；阶段二前缀和输入）
RWStructuredBuffer<uint3> gVisibleList : register(u2); // 可见 (groupId, srcSlot, viewBit) 对（大小 = 全实例列表；阶段三输入）
RWBuffer<uint> gVisibleCount : register(u3);           // 可见实例总数（原子计数器；阶段三遍历上限）

// 2026-08-18 段区定位（不假定单段）：两张段表 SRV——
//   t2 gCullSegmentTable：culldata 段表（每段 culldata 起始偏移前缀和，如 [300,400,500]：
//     段0 起始 0 隐含、段1 起始 300、段2 起始 400、总 500）——CS 用 SV_DispatchThreadID.x
//     （全局 culldata 索引）比较定位所属段区 seg
//   t3 gBatchSegmentTable：批次段表（每段命令起始偏移前缀和，同构）——命令全局索引 = 批次段表[seg] + groupId
StructuredBuffer<uint> gCullSegmentTable : register(t2);
StructuredBuffer<uint> gBatchSegmentTable : register(t3);

// 视锥球测试（保守：球心到平面距离 < -expandedRadius 才剔除）
bool FrustumCullSphere(float3 center, float radius, float4 planes[6])
{
    const float expandedRadius = radius * 1.15f;
    for (int i = 0; i < 6; ++i)
    {
        float d = dot(planes[i].xyz, center) + planes[i].w;
        if (d < -expandedRadius)
            return false; // 完全在平面外 → 剔除
    }
    return true;
}

// ── HZB 遮挡测试（L3，2026-08-12）：包围盒投影 → NDC → 屏幕范围选 mip → 采样 HZB 取最大深度 → 比较 ──
// 保守方向：HZB 存 max（最远面，HzbBuild.cs.hlsl），测试"物体最近深度 ≥ 足迹内最远遮挡面 → 完全被挡"。
// 所有物体（含大物体）都参与——保守性由 max 归约保证：足迹含天空/远值（1.0）→ objNear < 1.0 不剔；
// 只有足迹内全部为更近的遮挡面才剔。不需要"只剔小物体"阈值（2026-08-12 移除）。
// mip0 = 深度图 1:1 拷贝（有效层级）——选层从 mip0 起，小物体用全分辨率最精确
// 两趟 HZB 定案（2026-08-12，S5_HZBOcclusion.md）：朴素遮挡测试——早期 HZB = 上一帧 HZB，
// 本帧剔除直接消费；新进入视野物体区域 HZB 采样 0.0（Reversed-Z 远值）→ objNear 恒 > 0 → 不剔（天然安全）。
// @return true = 完全被挡（应剔除）；false = 可见/保守保留
bool HZBOcclusionTest(CullData inst, ViewFrustumData viewData)
{

    if (viewData.hzbIndex == 0xFFFFFFFF || viewData.hzbMipCount == 0)
        return false;

    if (gScreenSize.x <= 0.0f || gScreenSize.y <= 0.0f)
        return false;

    // ── AABB 8 角点投影（方案 A，2026-08-12）──
    // 世界 AABB → clip → NDC → 屏幕包围盒 + 最近深度。
    // Reversed-Z（2026-11-30）：深度近=1 远=0，objNear = 8 角点 z/w 的【最大值】（真实前表面）。
    float3 corners[8] = {
        inst.aabbMin.xyz,
        float3(inst.aabbMax.x, inst.aabbMin.y, inst.aabbMin.z),
        float3(inst.aabbMin.x, inst.aabbMax.y, inst.aabbMin.z),
        float3(inst.aabbMax.x, inst.aabbMax.y, inst.aabbMin.z),
        float3(inst.aabbMin.x, inst.aabbMin.y, inst.aabbMax.z),
        float3(inst.aabbMax.x, inst.aabbMin.y, inst.aabbMax.z),
        float3(inst.aabbMin.x, inst.aabbMax.y, inst.aabbMax.z),
        inst.aabbMax.xyz,
    };

    // 近裁剪面防御常量（2026-08-13 写死）：物体 AABB 贴近/穿过近裁剪面（视空间 z <= near）
    // 时投影不稳定（角点 cp.w 极小 → ndc 巨大 → 足迹异常 → 近处物体频闪）——任一角点
    // 视空间 z <= 阈值 → 跳过遮挡测试保守保留（不剔，落到存活逻辑）。
    const float kHZBNearPlane = 0.5f; // 对齐 Camera.h NearPlane=0.5（远近裁剪面上下限）
    bool nearClip = false;
    float2 ndcMin = 1e9f, ndcMax = -1e9f;
    float objNear = -1e9f; // 最近点深度（Reversed-Z：8 角点 z/w 最大值 = 真实前表面）
    for (int c = 0; c < 8; ++c)
    {
        float4 cp = mul(float4(corners[c], 1.0f), viewData.viewProj);

        // 近裁剪面相交 → 保守保留
        if (cp.w <= kHZBNearPlane)
        {
            nearClip = true;
            break;
        }

        // 相机背后角点：cp.xy/cp.w 符号翻转/极大 → 污染 ndcMin/ndcMax/objNear
        if (cp.w <= 0.0f)
            continue;

        float2 ndc = cp.xy / cp.w; // [-1,1]
        ndcMin = min(ndcMin, ndc);
        ndcMax = max(ndcMax, ndc);
        objNear = max(objNear, cp.z / cp.w); // [0,1]（Reversed-Z：1=近 0=远）
    }

    if (nearClip)
        return false; // 近裁剪面相交 → 保守保留（不剔）

    if (ndcMin.x > ndcMax.x || ndcMin.y > ndcMax.y)
        return true; // 全部角点都在相机背后 → AABB 不可见，剔除

    // NDC→UV 转换（2026-08-13 修复 Y 轴翻转）：D3D NDC 的 Y 向上（+1=屏幕顶部），
    // 纹理 V 向下（0=顶部 1=底部）——必须翻转 Y：v = 0.5 - ndcY * 0.5。
    // uvMin = 屏幕左上（x 取 ndcMin.x，y 取翻转后的 ndcMax.y=顶部）
    // uvMax = 屏幕右下（x 取 ndcMax.x，y 取翻转后的 ndcMin.y=底部）
    float2 uvMin = float2(ndcMin.x * 0.5f + 0.5f, 0.5f - ndcMax.y * 0.5f);
    float2 uvMax = float2(ndcMax.x * 0.5f + 0.5f, 0.5f - ndcMin.y * 0.5f);
    int2 minPx = int2(clamp(uvMin * gScreenSize, 0.0f, gScreenSize - 1.0f));
    int2 maxPx = int2(clamp(uvMax * gScreenSize, 0.0f, gScreenSize - 1.0f));

    // 极小投影（< 3×3 像素）**直接跳过遮挡测试**（2026-12-03）：
    //   这类物体的 4 个采样点几乎全部落在它自己上一帧的像素上 → HZB 采到自身深度 → 自遮挡误剔；
    //   而它们的遮挡收益本来就接近 0（屏幕占比极小），跳过是纯保守化。
    if ((maxPx.x - minPx.x) < 2 || (maxPx.y - minPx.y) < 2)
        return false;

    // 采样足迹**外扩 1 像素**（2026-12-03）：让采样更容易落到包围盒外的背景/更远面，
    //   降低"4 个采样全命中自身深度"的概率（保守方向，代价是遮挡收益略降）。
    minPx = max(minPx - int2(1, 1), int2(0, 0));
    maxPx = min(maxPx + int2(1, 1), int2(gScreenSize) - int2(1, 1));

    // 选 mip：屏幕包围盒尺寸 → 对应 HZB 层级（每级尺寸减半）。
    uint boxPx = max(maxPx.x - minPx.x + 1, maxPx.y - minPx.y + 1);
    uint mip = 0;

    while (boxPx > 2u && mip + 1u < viewData.hzbMipCount)
    {
        boxPx = (boxPx + 1u) >> 1;
        ++mip;
    }

    // HZB mip 层坐标（mip0 像素 >> mip）+ 尺寸上限 clamp 防越界
    int2 mipMin = minPx >> mip;
    int2 mipMax = maxPx >> mip;
    uint2 mipDim = max(1u, (uint2)gScreenSize >> mip);
    mipMin = min(mipMin, (int2)mipDim - 1);
    mipMax = min(mipMax, (int2)mipDim - 1);

    // 采样覆盖像素 2×2，取 min（最远遮挡面）——Reversed-Z 下数值越小越远，min = 该区域最远面；
    // objNear ≤ 它才剔，保守不误剔（足迹含天空/空隙：该处 HZB=0 → objNear 恒 > 0 → 保留）
    float h00 = gHzbArray.Load(int4(mipMin.x, mipMin.y, viewData.hzbIndex, mip));
    float h10 = gHzbArray.Load(int4(mipMax.x, mipMin.y, viewData.hzbIndex, mip));
    float h01 = gHzbArray.Load(int4(mipMin.x, mipMax.y, viewData.hzbIndex, mip));
    float h11 = gHzbArray.Load(int4(mipMax.x, mipMax.y, viewData.hzbIndex, mip));

    float hzbOccluder = min(min(h00, h10), min(h01, h11));

    // HZB 空数据/极端值防御（2026-08-13）：Reversed-Z 下清屏远值 = 0.0（无物体写入时 mip0 全 0）——
    // 全可见渲染后下一帧又可能全 1（近值），HZB 在极端视角下会触发"全黑↔全白"2 帧振荡。
    // 防御：采样极端值（≥0.999 全近 / ≤0.001 全远）→ HZB 无有效遮挡信息 →
    // 跳过遮挡测试保守可见（不剔）——宁可多画不可漏画。
    if (hzbOccluder >= 0.999f || hzbOccluder <= 0.001f)
        return false; // 极端值：保守可见

    // Reversed-Z：数值更小 = 更远。objNear < 最远遮挡面 → 物体整体在遮挡物之后 → 剔除
    //
    // 2026-12-03 修「静止物体隔帧互剔」：朴素两趟 HZB 下（早期 HZB = **上一帧**），
    //   静止物体的上一帧深度就是它自己 → `objNear == hzbOccluder` 命中旧的 `<=` 判定 →
    //   本帧被剔 → 本帧 HZB 里没有它 → 下一帧又可见 → **稳定的 1 帧有 1 帧无振荡**
    //   （现象：暂停态也在闪，与物理/ECS 更新时序无关）。
    //   防御：要求"明显更远"才剔除。Reversed-Z 近处精度高、远处精度低 →
    //   相对 bias（hzbOccluder * 1e-4）为主、绝对下限 1e-5 兜底；相等/差一 ULP 一律保留。
    //   方向安全：bias 让 hzbOccluder 更小（更远）→ 更保守，不会漏画。
    const float kOcclusionBias = max(1e-5f, hzbOccluder * 1e-4f);
    if (objNear < hzbOccluder - kOcclusionBias)
        return true; // 完全被挡 → 剔除

    return false;
}

// CullData.flags 位定义（与 CullData.h 逐位一致，2026-12-03）
static const uint kCullFlagCastsShadow = 1u << 0;  // 投射阴影
static const uint kCullFlagFogCullOptIn = 1u << 1; // 允许雾距离截断（opt-in）

// ============================================================================
// 2026-08-18 段区定位（不假定单段——定案见讨论）：SV_DispatchThreadID.x = 合并后 CullData 数组的
// 全局元素索引。culldata 段表 = 每段 culldata 起始偏移前缀和（如 [300,400,500]：段0 起始 0 隐含、
// 段1 起始 300、段2 起始 400、总 500）——比较定位段区 seg；命令全局索引 = 批次段表[seg] + groupId
// （groupId = 构建器段内命令索引，不做全局化）。单段（gSegmentCount<=1）退化：groupId 即全局索引。
// ============================================================================
uint FindSegment(uint globalIndex)
{
    uint seg = 0;
    for (uint s = 1; s < gSegmentCount; ++s)
    {
        if (globalIndex >= gCullSegmentTable[s - 1])
            seg = s;
        else
            break;
    }
    return seg;
}

// 可见计数（2026-08-18 合批化：按 CullData.groupId 定位合批命令，原子累计 InstanceCount——
// 剔除逐实例 ↔ 合批逐批次（N:1 映射）。
// 2026-08-23 三阶段扩展：可见时同时累计 gGroupCounts[cmd]（阶段二前缀和输入）并写
// gVisibleList[visIdx] = (cmdGlobalIndex, inst.srcSlot)（阶段三按组前缀和+组内原子
// 将源实例数据拷贝到紧凑列表）。srcSlot 由构建器填充（合并段批前缀和 + 批内序号）。
void CountVisible(CullData inst, uint globalCullIndex, uint visibleMask)
{
    uint cmdGlobalIndex = inst.groupId; // 单段退化（gSegmentCount<=1）：groupId 即全局命令索引
    if (gSegmentCount > 1u)
    {
        const uint seg = FindSegment(globalCullIndex);
        const uint segBatchStart = (seg == 0) ? 0u : gBatchSegmentTable[seg - 1];
        cmdGlobalIndex = segBatchStart + inst.groupId; // 批次段表[seg]（命令段起始）+ 段内命令索引
    }

    // 2026-08-23 精简：间接绘制参数（instanceCount）已迁移到阶段三合并阶段统一回填——
    // 阶段一不再写 gDrawCommands（u0 已移除），只做计数 + 写可见列表。
    // 2026-11-01 边界防护：cmdGlobalIndex 源自 CullData.groupId（上游若错位就是垃圾值），
    // 越界原子写会打穿 gGroupCounts / gGroupAtomic → GPU 页错误 → 设备移除（TDR）。
    // 越界即丢弃该实例：最坏是少画，但绝不会越界写。
    if (cmdGlobalIndex >= gBatchCount)
        return;

    // ── 2026-12-02 M2（每视口独立资源）：本 dispatch 只服务 `gCullingViewIndex` 时 ──
    //   计数索引退化为 [cmdGlobalIndex]（缓冲按视口独立，无 v*B），且只统计**含本视口位**的实例。
    //   可见列表仍一条/实例（供阶段三过滤），与旧路径语义一致。
    // 2026-12-02 清理：共享段模式已废弃 → 必须由调用方指定视口。
    if (gCullingViewIndex == 0xFFFFFFFFu)
        return;
    {
        if ((visibleMask & (1u << gCullingViewIndex)) == 0u)
            return;
        // 2026-12-03 方案 A（共享分配 + 每视口切片）：
        //   计数/可见列表/可见计数按 `gCullingViewIndex` 切片，与"每视口独立输出缓冲"对齐。
        //   切片基数用**本帧实际规模**（gBatchCount / gInstanceCount），同一帧内三阶段一致。
        const uint vBase = gCullingViewIndex * gBatchCount;
        const uint visBase = gCullingViewIndex * gInstanceCount;
        InterlockedAdd(gGroupCounts[vBase + cmdGlobalIndex], 1u);

        uint visIdxM2;
        InterlockedAdd(gVisibleCount[gCullingViewIndex], 1u, visIdxM2);
        gVisibleList[visBase + visIdxM2] = uint3(cmdGlobalIndex, inst.srcSlot, visibleMask);
        return;
    }

    // 2026-12-02 清理：共享段的"按掩码逐视口计数 + 重复写可见列表"已删除
    //   （每视口一次 dispatch，计数与可见列表写在上面的单视口分支里）。
}

// ============================================================================
// CSMain — 按 gCullTask 分流（外部文档两段模式：阶段一剔除，2026-08-17 简化）
//   三任务共用同一输出（2026-08-23 精简：间接绘制参数已迁移到阶段三合并阶段回填，
//   CountVisible 只累计 gGroupCounts + 写 gVisibleList；u0 gDrawCommands 已移除）：
//   gCullTask==0 主视口：视锥（gPlanes）+ HZB → CountVisible（计数 + 写可见列表）
//   gCullTask==1 阴影：光源视锥球测试（gPlanes，无 HZB）+ castsShadow 过滤 → CountVisible
//   gCullTask==2 光源：主视锥球测试（gViewPlanes）→ CountVisible（可见光源）
// 共用工具：FrustumCullSphere（三任务）/ HZBOcclusionTest（仅主视口）
// ============================================================================
[numthreads(64, 1, 1)] void CSMain(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= gInstanceCount)
        return;

    // t0 gCullData 读取（含 groupId——RenderDoc 检查越界候选的关键字段）
    CullData inst = gCullData[dtid.x];
    float3 center = inst.worldPos.xyz;
    float radius = inst.aabbMax.w;

    // 初始化全局掩码，用于记录该实例被哪些视口看到
    uint aggregatedMask = 0;

    // ── 2026-12-02 M2（每视口独立资源）：只评估**本视口** ──
    //   RenderDoc 观察到的"第二阶段用主视口 HZB"根因：旧写法每次 dispatch 都循环全部视口，
    //   于是阴影视口那次 dispatch 也会对 frustum[0]（主视口）跑 HZBOcclusionTest。
    //   每视口模式下各 dispatch 只产出自己的输出，因此只需评估 `gCullingViewIndex` 这一个视锥。
    // 2026-12-02 清理：**共享段模式已废弃** → 必须由调用方指定视口（每视口一次 dispatch）。
    if (gCullingViewIndex == 0xFFFFFFFFu)
        return;
    {
        ViewFrustumData selfView = gViewFrustums[gCullingViewIndex];

        // 2026-12-03：索引 == 视口 key（按 key 固定占位）。**viewBit==0 表示该槽无对应视口**
        //   （CPU 侧写入的禁用占位），直接跳过——否则会用错位/空视锥做剔除。
        if (selfView.viewBit == 0u)
            return;

        // 非主视口（bit != 1）只收投影体（**按 bit0 判**，flags 其它位不得参与）
        if ((selfView.viewBit != 1u) && (inst.flags & kCullFlagCastsShadow) == 0u)
            return;

        // ── 2026-12-03：雾距离截断（**仅主视口**）──
        //   距离雾把 maxViewDistance 之外的物体完全遮蔽 → 这些实例不必进入绘制列表，
        //   直接减少 gGroupCounts / 紧凑实例数 / ExecuteIndirect 的 InstanceCount（环形缓冲压力同步下降）。
        //   w 的取法必须用 **乘积的 w 分量**（`mul(v, M).w`），不是矩阵第 4 行：
        //   行向量约定下 w = dot(v, M 的**第 3 列**)；写成 `dot(v, M[3])` 得到的是投影 z 行，
        //   其值随相机旋转剧烈变化 → 会表现为"相机稍微一转就全被剔除"（2026-12-03 实际踩坑）。
        //   阴影视口（viewBit != 1）**不能**用：光空间的 w 与相机距离无关，会误砍投射体。
        //   **opt-in**：只有 flags.bit1 置位的实例才参与（显式声明了可见距离的对象）。
        //   地形 / map 区块 / 程序化地面 / 水没有 cullDistance，默认豁免——否则升高度或远距离
        //   会把"必须一直画"的连续几何剔掉，露出空洞（2026-12-03 实测 381 个地块被误剔）。
        if (selfView.viewBit == 1u && gMaxViewDistance > 0.0f && (inst.flags & kCullFlagFogCullOptIn) != 0u)
        {
            const float clipW = mul(float4(center, 1.0f), selfView.viewProj).w;
            // clipW <= 0 表示在相机后方/退化，交给视锥剔除处理，这里不做距离判定
            if (clipW > 0.0f && clipW > gMaxViewDistance + radius)
                return;
        }

        bool selfVisible = FrustumCullSphere(center, radius, selfView.planes);
        // 仅当该视口**自身**带 HZB 时才做遮挡测试（阴影视口 hzbIndex=0xFFFFFFFF → 跳过）
        if (selfVisible && selfView.hzbIndex != 0xFFFFFFFF)
            selfVisible = !HZBOcclusionTest(inst, selfView);

        if (selfVisible)
            CountVisible(inst, dtid.x, selfView.viewBit);
        return;
    }

    // 2026-12-02 清理：共享段的"遍历所有视口 + aggregatedMask"已删除。
    //   现在每次 dispatch 只服务 `gCullingViewIndex` 一个视口（见上），函数到此结束。
}
