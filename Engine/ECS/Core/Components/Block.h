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
    //   2026-12-03 改造：由"成员包围盒紧致合并"改为 **cell 空间盒**（x/z 由 cell 边界决定，
    //   y 取成员 Y 并集 + padding）。这样成员**在 cell 内运动不触发任何重建**，
    //   只有跨出 cell（成员出入）才需要处理 —— 对齐大型引擎"分区单元是静态空间"的做法。
    Math::BoundingAABB clusterBounds;

    // ── cell 元数据（2026-12-03）：O(1) 判定"成员是否还在本 cell 内" ──
    int32_t cellX = 0;       ///< 横向单元索引（floor(worldX / cellSize)）
    int32_t cellZ = 0;       ///< 纵向单元索引（floor(worldZ / cellSize)）
    float cellSize = 500.0f; ///< 单元边长（与 Phase C 划块一致）

    // ── 裁剪外强制可见（对应 UE bAlwaysVisible——跳过剔除始终绘制）──
    bool forceVisible = false;

    // ── 集群成员（静态成员引用——非父子生命周期语义：不参与变换跟随/级联删除）──
    std::vector<Entity> memberEntities;

    /// 该点是否仍落在本 cluster 的空间盒内（O(1)，用于"成员出入"感知）。
    bool ContainsPoint(const DirectX::XMFLOAT3 &p) const {
        return p.x >= clusterBounds.min.x && p.x <= clusterBounds.max.x && p.y >= clusterBounds.min.y &&
               p.y <= clusterBounds.max.y && p.z >= clusterBounds.min.z && p.z <= clusterBounds.max.z;
    }
};

} // namespace DX12Engine::ECS
