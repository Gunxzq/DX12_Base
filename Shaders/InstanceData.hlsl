// InstanceData.hlsl — 实例数据公共结构（统一实例化模式）

struct InstanceData
{
    row_major float4x4 World;             // 64 bytes (offset 0)
    row_major float4x4 WorldInvTranspose; // 64 bytes (offset 64)
    uint MaterialIndex;                   // 4 bytes (offset 128)
    uint ReceiveShadow;                   // 4 bytes (offset 132)
    uint ProbeIndex;                      // 反射探针索引 (offset 136, 0xFFFFFFFF = 无反射)
    uint pad0;                            // 16B 对齐补齐 (offset 140, 144B 总)
};
