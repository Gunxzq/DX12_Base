#pragma once

#include "ECS/Core/Entity.h"
#include "Math/BoundingVolume.h"
#include <vector>

namespace DX12Engine::ECS {

// ============================================================================
// BlockComponent — 集群（Cluster）组件（Phase C）
//
// 定义定案（2026-08-04，参考大型引擎 UE bAlwaysVisible / HLOD Cluster）：
//   集群 = 静态内容分组（如建筑群）——目的是**大包围盒 + 裁剪外可见**：
//   ① clusterBounds 大包围盒：粗剔除/可见性依据——内容足够大时大部分空间可见
//      （"即使使用远近裁剪面，也有的内容非常大足以可见"——超出裁剪面仍可见是正常的）
//   ② forceVisible：裁剪外强制可见（对应 UE bAlwaysVisible——跳过剔除始终绘制）
//
// 概念澄清（用户定案）：
//   - 集群 ≠ 父子：RelationshipComponent（父子）带生命周期语义（变换跟随/级联删除），
//     关系动态可能断；集群是**静态分组 + 大包围盒可见性**（无生命周期——memberEntities
//     为静态成员引用，不参与变换跟随/级联删除）
//   - 集群 ≠ 区块：集群 = 内容逻辑分组（大包围盒可见性——如建筑群）；区块 = 空间划分
//     （剔除/流送单元——如 UE World Partition）——两者概念不同，可叠加（区块内的集群）
// ============================================================================
struct BlockComponent {
    // ── 集群标识（成员实体共享）──
    uint64_t clusterId = 0;

    // ── 集群大包围盒（粗剔除/可见性依据——"超出裁剪面仍可见"）──
    Math::BoundingAABB clusterBounds;

    // ── 裁剪外强制可见（对应 UE bAlwaysVisible——跳过剔除始终绘制）──
    bool forceVisible = false;

    // ── 集群成员（静态成员引用——非父子生命周期语义：不参与变换跟随/级联删除）──
    std::vector<Entity> memberEntities;
};

} // namespace DX12Engine::ECS
