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
    uint CullParamsPad0[2]; // Padding 补齐（4B）
};

// 单线程串行前缀和：groupOffsets[g] = Σ_{i<g} groupCounts[i]；同时清零组内原子计数器。
[numthreads(1, 1, 1)] void CSMain(uint3 dtid : SV_DispatchThreadID)
{
    uint total = 0u;
    for (uint g = 0u; g < gBatchCount; ++g)
    {
        gGroupOffsets[g] = total;
        gGroupAtomic[g] = 0u; // 阶段三组内原子计数器清零（随前缀和一并完成，免额外 pass）
        total += gGroupCounts[g];
    }
}
