#pragma once

#include <DirectXMath.h>
#include <cstdint>

namespace DX12Engine::CullingLayer {

// 剔除输入（CS 阶段一 gCullData）——64B，16B 对齐。
// 必须与 Shaders/InstanceCulling.cs.hlsl 的 CullData 逐字节一致：
//   worldPos(0-15) viewMask(16-19) castsShadow(20-23) groupId(24-27) srcSlot(28-31)
//   aabbMin(32-47) aabbMax(48-63)   ← 两个 float4 天然 16B 对齐，无任何填充字段
//
// 2026-11-02 精简：此前两端各带 4~16B 填充共 80B。填充全部删除后仍满足
// StructureByteStride = sizeof(CullData) = 64 的对齐要求（64 % 16 == 0）。
// 教训（务必保留）：**HLSL 里不得用数组做填充**——数组元素按 16B 对齐，会把后面的
// 字段整体顶开（曾出现 uint _padding[1] 使 groupId/srcSlot 偏 4B，且两侧 sizeof 仍相等，
// 常规 stride 断言完全查不出来）。要填充只能用标量，最好是干脆不需要填充。

struct CullData {
    DirectX::XMFLOAT4 worldPos; // 0-15 世界坐标 xyz

    uint32_t viewMask;    // 16-19 全局可见性位掩码（Bit0=主视口，Bit1-15=CSM，Bit16-31=光源）
    uint32_t castsShadow; // 20-23 是否投射阴影
    uint32_t groupId;     // 24-27 合批命令段内索引（CS 经 批次段表[seg] + groupId 定位命令）
    uint32_t srcSlot;     // 28-31 合并段源槽位（阶段三按此从源实例段拷贝到紧凑列表）

    DirectX::XMFLOAT4 aabbMin; // 32-47 世界空间 AABB 最小角（HZB 遮挡测试 8 角点投影）
    DirectX::XMFLOAT4 aabbMax; // 48-63 世界空间 AABB 最大角（w 复用为 boundingRadius）
};

static_assert(sizeof(CullData) == 64,
              "CullData 必须 64B：与 InstanceCulling.cs.hlsl 的 CullData 布局逐字节一致。"
              "两个 float4 天然 16B 对齐（32/48），无需任何填充字段——"
              "注意 HLSL 里禁止用数组做填充（数组元素按 16B 对齐会撑开布局，"
              "2026-11-01 曾因 uint _padding[1] 导致 groupId/srcSlot 错位 4B）");

struct CullParams {

    DirectX::XMFLOAT2 screenSize;
    uint32_t instanceCount; // 实例数
    uint32_t gViewCount;    // 全局视口数
    uint32_t segmentCount;  // 构建器段数；<=1 单段退化
    uint32_t batchCount;    // 三阶段：批数 = 命令数，阶段二前缀和遍历上限
    uint32_t CullParamsPad0[2];
};

} // namespace DX12Engine::CullingLayer
