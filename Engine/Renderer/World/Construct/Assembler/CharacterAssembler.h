#pragma once

// ========================================================================
// 角色装配器（CORE · 无状态工具函数）
//
//   输入：`Construct::CharacterConstructData`（编排器输出；骨架/剪辑/材质句柄全部已解析）
//   输出：ECS 实体树（parts[0] = 根部件），组件全部由资产派生：
//     每部件：Name / Transform(单位变换，位姿由调用方后置) / Mesh / RenderSlot /
//             （角色有骨架时）Skinned
//     挂接：  parentPart >= 0 → Relationship{Parent, target=父部件 persistentId}
//             socket 非空  → Relationship{Socket, target=根部件 persistentId} + SocketAttachment
//   不做：资产解析、编辑器特化（SceneTag / 选中态 / 撤销）——后者走 `post` 钩子。
//   形态：自由函数，不持状态，消费者自己调用。
// ========================================================================

#include "AssemblerCommon.h"
#include "World/Construct/ConstructData.h" // CharacterConstructData
#include <functional>
#include <vector>

namespace DX12Engine::Construct {

/// 每部件后处理钩子（CORE 写完该部件的资产派生组件后回调一次）
using PostPartFn = std::function<void(ECS::Entity, const CharacterPartConstructData &)>;

/// 角色产物 → 实体（返回的实体与 `data.parts` **下标一一对应**；失败返回空）
///   骨架/剪辑已内联在产物里 → 蒙皮组件在这里一次写完，无需再查管理器。
std::vector<ECS::Entity> AssembleCharacter(ECS::Registry &registry, const CharacterConstructData &data,
                                           Boot::GameContext *context, const PostPartFn &post = {});

} // namespace DX12Engine::Construct
