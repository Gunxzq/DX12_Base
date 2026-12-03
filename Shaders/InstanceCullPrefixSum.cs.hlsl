// ============================================================================
// InstanceCullPrefixSum.cs.hlsl — L2b GPU 实例剔除【阶段二：前缀和】
//
// 三阶段 GPU 流式压缩（2026-08-23 用户定案，ThreePassCompact.md）：
//   阶段一（InstanceCulling.cs.hlsl）：剔除 + 计数（groupCounts + visibleList）
//   阶段二（本文件）：groupCounts 串行前缀和 → groupOffsets[groupId]（每组在紧凑列表中的起始）
//   阶段三（InstanceCullCompact.cs.hlsl）：遍历 visibleList → groupOffsets[groupId] + 组内原子
//              → 将源实例数据直接拷贝到紧凑列表 compactList 连续位置；回填命令组起始。
//
// 前缀和输入规模 = 批数（= 命令数，BatchKey 聚合），通常几十~几百，单线程串行足够
// （远小于实例数——不构成性能瓶颈；并行 Blelloch 无必要）。
//
// 输入：
//   b0: CullParams.gBatchCount（批数 = 命令数——FrameSync 上传时填充）
//   u1: RWStructuredBuffer<uint> gGroupCounts（每批可见计数——阶段一输出）
// 输出：
//   u4: RWStructuredBuffer<uint> gGroupOffsets（每批紧凑列表起始偏移——前缀和结果）
//   u5: RWStructuredBuffer<uint> gGroupAtomic（组内原子计数器，清零——阶段三使用）
// ============================================================================

RWStructuredBuffer<uint> gGroupCounts : register(u1);
RWStructuredBuffer<uint> gGroupOffsets : register(u4);
RWStructuredBuffer<uint> gGroupAtomic : register(u5);

cbuffer CullParams : register(b0)
{
    float2 gScreenSize;     // 视口尺寸（mip 选择 + 屏幕坐标换算）
    uint gInstanceCount;    // 实例总数
    uint gViewCount;        // 视口总数
    uint gSegmentCount;     // 构建器段数（0/1 = 单段退化：groupId 即全局命令索引）
    uint gBatchCount;       // 批次数（命令数）
    uint gCullingViewIndex; // 24-27（2026-12-02 M1：0xFFFFFFFF = 全部视口；具体值 = 只服务该视口）
    float gMaxViewDistance; // 28-31（2026-12-03：雾最大可见距离；本阶段不使用，保持 cbuffer 布局一致）
};

// 单线程串行前缀和（2026-12-02 Step 2 多视口分段）：
//   对每个视口 v 独立做：gGroupOffsets[v*B + g] = Σ_{i<g} gGroupCounts[v*B + i]，
//   并清零 gGroupAtomic[v*B + g]（阶段三组内原子）。
//   offsets 是**相对本视口区段**的起点；紧凑列表里视口区段 = v * 实例数上限。
[numthreads(1, 1, 1)] void CSMain(uint3 dtid : SV_DispatchThreadID)
{
    // ── 2026-12-02 M2（每视口独立资源）：只服务 `gCullingViewIndex` 时，缓冲按视口独立 → 索引 [cmd] ──
    if (gCullingViewIndex != 0xFFFFFFFFu)
    {
        // 2026-12-03 方案 A：只对本视口切片做前缀和与原子清零（`[v*B + g]`）。
        const uint baseM2 = gCullingViewIndex * gBatchCount;
        uint totalM2 = 0u;
        for (uint g2 = 0u; g2 < gBatchCount; ++g2)
        {
            gGroupOffsets[baseM2 + g2] = totalM2;
            gGroupAtomic[baseM2 + g2] = 0u;
            totalM2 += gGroupCounts[baseM2 + g2];
        }
        return;
    }

    // 2026-12-02 清理：共享段的 `v * gBatchCount` 分段前缀和已删除。
    //   每视口一次 dispatch → 走上面的单段路径（索引 [g]），函数到此结束。
}
