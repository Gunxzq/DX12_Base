// InstanceData.hlsl — 实例数据公共结构（统一实例化模式）
//
// 2026-12-01：新增 BillboardParams（16B），让**公告牌与不透明实体共用同一实例结构**——
// CS 三阶段紧缩（InstanceCullCompact.cs.hlsl）按 InstanceData 整体拷贝，因此两者必须同布局。
// 不透明实体不使用该字段（恒 0）；公告牌实例：x=Width, y=Height, z=Mode, w=TextureArrayIndex。
// 布局（160B，16B 对齐）：World(0) WorldInvTranspose(64) MaterialIndex(128)
//                        ReceiveShadow(132) ProbeIndex(136) pad0(140) BillboardParams(144)
struct InstanceData
{
    row_major float4x4 World;             // 64 bytes (offset 0)
    row_major float4x4 WorldInvTranspose; // 64 bytes (offset 64)
    uint MaterialIndex;                   // 4 bytes (offset 128)
    uint ReceiveShadow;                   // 4 bytes (offset 132)
    uint ProbeIndex;                      // 反射探针索引 (offset 136, 0xFFFFFFFF = 无反射)
    uint pad0;                            // 把 BillboardParams 顶到 16B 对齐 (offset 140)
    float4 BillboardParams;               // 公告牌参数 (offset 144, 160B 总)
};
