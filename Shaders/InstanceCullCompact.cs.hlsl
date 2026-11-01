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
    uint _pad0; // 24-27
    uint _pad1; // 28-31
};

// 遍历可见列表 → 组内原子分配紧凑槽位 → 源实例数据直接拷贝。
[numthreads(64, 1, 1)] void CSMain(uint3 dtid : SV_DispatchThreadID)
{
    const uint visCount = gVisibleCount[0];
    if (dtid.x >= visCount)
        return;

    const uint2 vis = gVisibleList[dtid.x]; // (groupId, srcSlot)
    const uint groupId = vis.x;
    const uint srcSlot = vis.y;

    // 2026-11-01 边界防护：groupId/srcSlot 由阶段一写入（源头是 CullData），上游若错位就是垃圾大数。
    // 越界写 gGroupAtomic / gGroupOffsets / gDrawCommands，或越界读 gSourceInstanceData，
    // 都会打穿缓冲 → GPU 页错误 → 设备移除（TDR）。
    //
    // srcSlot 的上界不能用 b0 的 gInstanceCount：它索引的是【合并实例数组】（容量 = 各批实例之和），
    // 而 gInstanceCount 是【CullData 条数】，两者实测不等（City：1991 vs 2012），用它会误丢尾部有效实例。
    // 这里改用硬上限 1<<24（1600 万）：任何现实规模的合并实例数都远低于它，
    // 而错位读到的浮点位模式（≈ 1e9）或负数转 uint（≈ 4.3e9）都会被挡住。
    // 注：这是防护而非根因修复——srcSlot 为何会错位仍需从 CullData 填充侧继续查。
    if (groupId >= gBatchCount || srcSlot >= (1u << 24))
        return;

    // 组内原子 → 紧凑列表连续位置（组内无空位：偏移 = 组前缀和 + 组内序号）
    uint inGroup;
    InterlockedAdd(gGroupAtomic[groupId], 1u, inGroup);
    const uint compactSlot = gGroupOffsets[groupId] + inGroup;

    // 直接填充实例数据（紧凑列表 = 最终绘制数据源，无间接寻址）
    gCompactInstanceList[compactSlot] = gSourceInstanceData[srcSlot];

    // 每批首实例回填命令绘制参数（幂等：同组多实例 dst 各异，仅 dst==0 写一次）——
    // 2026-08-23 精简：instanceCount/startInst/StartInstanceLocation 全部在此统一回填
    // （阶段一不再写命令）：
    //   instanceCount = 本批可见实例数（gGroupCounts——阶段一计数结果，ExecuteIndirect 实例化数量驱动）
    //   startInst/startInstance = groupOffsets[groupId]（紧凑列表组起始，VS gStartInstance 补批偏移）
    if (inGroup == 0u)
    {
        gDrawCommands[groupId].drawArgs.instanceCount = gGroupCounts[groupId];
        // 2026-11-02 回退（第三次实测）：本机驱动下 SV_InstanceID 不包含 StartInstanceLocation，
        // 若把组起始写进 drawArgs.startInstance，VS 拿不到偏移 → 所有命令都读紧凑列表 [0+i] → 整片重叠。
        // 因此偏移只走 startInst（命令签名 CONSTANT → b4 gStartInstance），StartInstanceLocation 恒为 0。
        gDrawCommands[groupId].startInst = gGroupOffsets[groupId];
    }
}
