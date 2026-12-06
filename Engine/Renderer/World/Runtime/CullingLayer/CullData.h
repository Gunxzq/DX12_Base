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

// CullData.flags 位定义（2026-12-03，与 InstanceCulling.cs.hlsl 逐位一致）
inline constexpr uint32_t kCullFlagCastsShadow = 1u << 0;  // 投射阴影（进入光源视口剔除）
inline constexpr uint32_t kCullFlagFogCullOptIn = 1u << 1; // 允许雾距离截断（显式声明了可见距离的对象）

struct CullData {
    DirectX::XMFLOAT4 worldPos; // 0-15 世界坐标 xyz

    uint32_t viewMask; // 16-19 全局可见性位掩码（Bit0=主视口，Bit1-15=CSM，Bit16-31=光源）
    /// 20-23 标志位（原 `castsShadow`，2026-12-03 扩为位域，**尺寸不变**）：
    ///   bit0 = 投射阴影（CS 光源视口过滤；必须**按位判**，不再是非 0 即真的整型语义）
    ///   bit1 = 允许"雾距离截断"（opt-in）。**默认 0** —— 只有显式声明了可见距离
    ///          (`transform.cullDistance > 0`) 的对象才置位。
    ///   为什么：雾是**视觉**手段，不该对全局做硬剔除。地形 / map 区块 / 程序化地面 / 水
    ///   这类"必须一直画"的连续几何没有 `cullDistance`，若被全局距离截断就会在升高度/远距离时露洞
    ///   （2026-12-03 实测：City 有 381 个无 `cullDistance` 的地块被误剔）。
    ///   取舍与大型引擎一致（UE 的 MaxDrawDistance / Cull Distance Volumes 都是 opt-in，Landscape 永不参与）。
    uint32_t flags;
    uint32_t groupId; // 24-27 合批命令段内索引（CS 经 批次段表[seg] + groupId 定位命令）
    uint32_t srcSlot; // 28-31 合并段源槽位（阶段三按此从源实例段拷贝到紧凑列表）

    DirectX::XMFLOAT4 aabbMin; // 32-47 世界空间 AABB 最小角（HZB 遮挡测试 8 角点投影）
    DirectX::XMFLOAT4 aabbMax; // 48-63 世界空间 AABB 最大角（w 复用为 boundingRadius）
};

static_assert(sizeof(CullData) == 64, "CullData 必须 64B：与 InstanceCulling.cs.hlsl 的 CullData 布局逐字节一致。"
                                      "两个 float4 天然 16B 对齐（32/48），无需任何填充字段——"
                                      "注意 HLSL 里禁止用数组做填充（数组元素按 16B 对齐会撑开布局，"
                                      "2026-11-01 曾因 uint _padding[1] 导致 groupId/srcSlot 错位 4B）");

struct CullParams {

    DirectX::XMFLOAT2 screenSize;
    uint32_t instanceCount; // 实例数
    uint32_t gViewCount;    // 全局视口数
    uint32_t segmentCount;  // 构建器段数；<=1 单段退化
    uint32_t batchCount;    // 三阶段：批数 = 命令数，阶段二前缀和遍历上限
    // 2026-12-02 M1（多视口层）：本 dispatch 服务的视口索引。
    //   0xFFFFFFFF = 全部视口（沿用旧行为，逐实例在内部循环所有视口）；
    //   具体值 = 只服务该视口（A1：每视口一次 dispatch，M2 起启用）。
    //   复用原 `CullParamsPad0[2]` 的前 4B → 结构仍为 32B（四端同步：本结构 / 三个 CS 的 cbuffer /
    //   缓冲尺寸 / memcpy 均不变）。
    uint32_t viewIndex;
    // 2026-12-03：原 `_pad1`（28-31）改为**雾的最大可见距离**（m，0 = 禁用）。
    //   语义：距离雾把 `maxViewDistance` 之外的物体完全遮蔽 → 这些实例不必进入绘制列表
    //   （阶段一按 `clip.w > maxViewDistance + radius` 剔除，**仅主视口**；阴影视口的 w 与相机距离无关）。
    //   与 FogManager::GetMaxViewDistance() 同源，尺寸仍为 32B（C++ / 三个 CS / 缓冲 / memcpy 均不变）。
    float maxViewDistance;
};

} // namespace DX12Engine::CullingLayer
