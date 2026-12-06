#pragma once

// ========================================================================
// 场景装配器（CORE · 无状态工具函数）
//
//   输入：`Construct::SceneConstructData`（编排器输出：实体描述 + 几何/材质 key→句柄表）
//   输出：ECS 实体（含 children 递归展开）
//   写：   Name / Transform / Mesh + RenderSlot（槽位 = 材质）/ Relationship
//   不写（C4 边界，留编辑器/后续阶段）：
//     · StaticComponent 与剔除参数（`entityMotionPolicy` / `blockConfig` / `worldConfig` / `precomputed`）
//     · 需要资产特化解析的组件：skinned（骨架句柄查找）/ terrain / billboard / light / camera /
//       water / reflectionProbe / character-ref
//   形态：自由函数，不持状态，消费者自己调用。
// ========================================================================

#include "AssemblerCommon.h"
#include "World/Construct/ConstructData.h" // SceneConstructData
#include <vector>

namespace DX12Engine::Construct {

struct SceneAssembleResult {
    std::vector<ECS::Entity> entities; ///< 平铺顺序（父先于子）
    size_t meshWriteFailed = 0;        ///< 几何/材质解析失败计数（诊断用）
};

/// 场景产物 → ECS 实体；每实体写完资产派生组件后回调一次 `post`（编辑器补特化概念）
SceneAssembleResult AssembleScene(ECS::Registry &registry, const SceneConstructData &data, Boot::GameContext *context,
                                  const PostEntityFn &post = {});

} // namespace DX12Engine::Construct
