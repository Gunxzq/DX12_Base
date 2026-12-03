#include "InstanceData.hlsl"

// ============================================================================
// InstanceCullCompact.cs.hlsl — L2b GPU 实例剔除【阶段三：填充紧凑列表】
//
// 三阶段 GPU 流式压缩（2026-08-23 用户定案，ThreePassCompact.md）：
//   阶段一（InstanceCulling.cs.hlsl）：剔除 + 计数（groupCounts + visibleList）
//   阶段二（InstanceCullPrefixSum.cs.hlsl）：groupCounts 前缀和 → groupOffsets[groupId]
//   阶段三（本文件）：遍历 visibleList（(groupId, srcSlot) 对）→ 组内原子计数器 →
//              gCompactInstanceList[groupOffsets[groupId] + 组内序号] = 源实例数据[srcSlot]
//              （直接拷贝 InstanceData——紧凑列表即最终绘制数据源）；
//              每批首实例回填命令 startInst/StartInstanceLocation = groupOffsets[groupId]
//              （ExecuteIndirect 后 VS 读 gCompactInstanceList[gStartInstance + instanceID]，
//              组内连续——彻底解决"剔除后批内可见实例不连续 → 连续读取错位"）。
//
// 输入（注：visibleList/groupOffsets 由阶段一/二以 UAV 写出——阶段三经 UAV 槽位读（CS 可读 UAV），
// 不额外建 SRV 描述符；gSourceInstanceData 经 root SRV 直绑源实例段固定地址）：
//   t0: gSourceInstanceData（root SRV——CPU 上传源实例段，固定地址）
// 输出/读写：
//   u0: RWStructuredBuffer<uint> gVisibleCount（可见总数——读，遍历上限）
//   u1: RWStructuredBuffer<uint> gGroupAtomic（组内原子计数器——阶段二清零）
//   u2: RWStructuredBuffer<OpaqueIndirectCommand> gDrawCommands（回填组起始 startInst/StartInstanceLocation）
//   u3: RWStructuredBuffer<InstanceData> gCompactInstanceList（紧凑列表——大小 = 全实例列表）
//   u4: RWStructuredBuffer<uint2> gVisibleList（(groupId, srcSlot)——阶段一输出，UAV 读）
//   u5: RWStructuredBuffer<uint> gGroupOffsets（组前缀和——阶段二输出，UAV 读）

struct VBView
{
    uint2 address;
    uint size;
    uint stride;
}; // 16B（address = GPU 地址高/低 32 位）
struct IBView
{
    uint2 address;
    uint size;
    uint format;
}; // 16B
struct DrawIndexedArgs
{
    uint indexCount;
    uint instanceCount;
    uint startIndex;
    int baseVertex;
    uint startInstance;
}; // 20B
struct OpaqueIndirectCommand
{
    VBView vbView;            // 16B（offset 0）
    IBView ibView;            // 16B（offset 16）
    uint startInst;           // 4B（offset 32——CONSTANT 读值 1 → b4 gStartInstance，唯一偏移通道）
    DrawIndexedArgs drawArgs; // 20B（offset 36——instanceCount 阶段一原子累计；StartInstanceLocation 保持 0）
}; // 56B

StructuredBuffer<InstanceData> gSourceInstanceData : register(t0);

RWStructuredBuffer<uint> gVisibleCount : register(u0);
RWStructuredBuffer<uint> gGroupAtomic : register(u1);

// 合批命令缓冲（u2：与阶段一 u0 同资源——阶段间 UAV barrier 隔离；此处回填组起始）
RWStructuredBuffer<OpaqueIndirectCommand> gDrawCommands : register(u2);

RWStructuredBuffer<InstanceData> gCompactInstanceList : register(u3);
RWStructuredBuffer<uint3> gVisibleList : register(u4);
RWStructuredBuffer<uint> gGroupOffsets : register(u5);
// 2026-08-23 精简：间接绘制参数迁移到合并阶段统一回填——本阶段新增 u6 gGroupCounts 读
// （每批可见实例数 = 阶段一计数结果；回填 drawArgs.instanceCount = gGroupCounts[groupId]）
RWStructuredBuffer<uint> gGroupCounts : register(u6);

// 2026-11-01：本阶段此前没有 b0 声明，但根签名 params[0] 是 CBV、dispatch 也绑了
// ctx.cullParamsAddr。为了让边界防护拿到上界，这里补上与 InstanceCulling.cs.hlsl 一致的
// 32B CullParams 布局（与 C++ 侧 CullParams 逐字节一致）。
cbuffer CullParams : register(b0)
{
    float2 gScreenSize;     // 视口尺寸（本阶段未用，保持布局一致）
    uint gInstanceCount;    // 实例总数 = 源实例缓冲元素数上限（srcSlot 的边界）
    uint gViewCount;        // 视口总数
    uint gSegmentCount;     // 构建器段数
    uint gBatchCount;       // 批次数（命令数）= 命令缓冲元素数上限（groupId 的边界）
    // 2026-11-01：原为 `uint CullParamsPad0[2];` —— 数组在 DXBC 下按 16B 元素对齐，
    // 会被放到 offset 32（元素 32/48），总长被撑到 64B，而 C++ 侧 CullParams 是 32B。
    // 已用两个标量替代，保持与 C++ 逐字节一致的 32B。
    uint gCullingViewIndex; // 24-27（2026-12-02 M1：0xFFFFFFFF = 全部视口；具体值 = 只服务该视口）
    float gMaxViewDistance; // 28-31（2026-12-03：雾最大可见距离；本阶段不使用，保持 cbuffer 布局一致）
};

// 遍历可见列表 → 组内原子分配紧凑槽位 → 源实例数据直接拷贝。
[numthreads(64, 1, 1)] void CSMain(uint3 dtid : SV_DispatchThreadID)
{
    // 2026-12-03 方案 A：可见列表/可见计数/组计数/组偏移都按 `gCullingViewIndex` 切片；
    //   紧凑列表仍是**每视口独立资源**，因此 slotM2 / startInst 依旧是视口内相对下标。
    const uint viewIdx = gCullingViewIndex;
    if (viewIdx == 0xFFFFFFFFu)
        return;
    const uint gBase = viewIdx * gBatchCount;
    const uint visBase = viewIdx * gInstanceCount;

    const uint visCount = gVisibleCount[viewIdx];
    if (dtid.x >= visCount)
        return;

    const uint3 visEntry = gVisibleList[visBase + dtid.x];
    const uint groupId = visEntry.x;
    const uint srcSlot = visEntry.y;
    const uint viewMask = visEntry.z; // 32 位视口掩码（阶段一累积）

    // 2026-11-01 边界防护：groupId/srcSlot 由阶段一写入（源头是 CullData），上游若错位就是垃圾大数。
    // 越界写 gGroupAtomic / gGroupOffsets / gDrawCommands，或越界读 gSourceInstanceData，
    // 都会打穿缓冲 → GPU 页错误 → 设备移除（TDR）。
    //
    // srcSlot 的上界不能用 b0 的 gInstanceCount：它索引的是【合并实例数组】（容量 = 各批实例之和），
    // 而 gInstanceCount 是【CullData 条数】，两者实测不等（City：1991 vs 2012），用它会误丢尾部有效实例。
    // 这里改用硬上限 1<<24（1600 万）；注意 gInstanceCount 在本阶段另有用途：**每视口紧凑区段步长**。
    if (groupId >= gBatchCount || srcSlot >= (1u << 24))
        return;

    // ── 2026-12-02 M2（每视口独立资源）：只服务 `gCullingViewIndex` 时 ──
    //   只处理**含本视口位**的条目；缓冲按视口独立，索引退化为 [groupId] / [slot]，
    //   startInst 是**本视口紧凑列表内的相对下标**（不再带 v*N 区段基址）。
    if (gCullingViewIndex != 0xFFFFFFFFu)
    {
        if ((viewMask & (1u << gCullingViewIndex)) == 0u)
            return;

        uint inGroupM2;
        InterlockedAdd(gGroupAtomic[gBase + groupId], 1u, inGroupM2);
        const uint slotM2 = gGroupOffsets[gBase + groupId] + inGroupM2;
        gCompactInstanceList[slotM2] = gSourceInstanceData[srcSlot];

        if (inGroupM2 == 0u)
        {
            gDrawCommands[groupId].drawArgs.instanceCount = gGroupCounts[gBase + groupId];
            gDrawCommands[groupId].startInst = gGroupOffsets[gBase + groupId];
        }
        return;
    }

    // ── 旧路径（共享段多视口分段）──
    //   掩码位号 = 视口索引（viewBit = 1u << 索引，由 CullingLayer 统一分配）。
    //   每个可见视口各拷一份到自己的紧凑区段：slot = 视口*步长 + 组前缀和 + 组内原子序号。
    //   步长取 gInstanceCount（= CullData 条数 = 单视口实例上限，CPU 侧按 V×N 扩容）。
    // 2026-12-02 清理：共享段的"按掩码逐视口写区段（vIdx * viewStride + …）"已删除。
    //   每视口一次 dispatch → 走上面的单段路径（[groupId]/[slot]，startInst 为相对下标）。
}
