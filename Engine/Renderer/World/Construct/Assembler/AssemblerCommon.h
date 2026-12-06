#pragma once

// ========================================================================
// 装配器公共件（CORE · **无状态工具函数**）
//
//   定位：把编排器产物（Construct 命名空间）里的**资产派生数据**写进 ECS 组件。
//   不做：资产解析、GPU 上传、文件 IO、编辑器特化（SceneTag / 空间索引注册 / 选中态 / 撤销）。
//   形态：全部是自由函数，**不持状态、不是单例**——消费者（编辑器 / Game）自己调用即可。
//   命名空间 `Construct`：与产物（`SceneConstructData` / `CharacterConstructData`）同族。
// ========================================================================

#include "ECS/Core/Entity.h"
#include "Resource/Struct/ClipHandle.h"
#include "Resource/Struct/GeometryHandle.h"
#include "Resource/Struct/MaterialHandle.h"
#include "Resource/Struct/SkeletonHandle.h"
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine {

namespace Boot {
class GameContext;
}

namespace ECS {
class Registry;
} // namespace ECS

namespace Resource {
struct EntityDesc;
struct TransformDesc;
struct RelationshipDesc;
struct LODMesh;
} // namespace Resource

namespace Construct {

/// 几何 key → 句柄（编排器 `BuildGeometryMap` 的产物）
using GeometryMap = std::unordered_map<std::string, Resource::GeometryHandle>;
/// 材质 key → 句柄（编排器 `RegisterInlineMaterials` 的产物）
using MaterialMap = std::unordered_map<std::string, Resource::MaterialHandle>;

/// 每实体后处理钩子：CORE 写完资产派生组件后回调一次，编辑器在此补自己的概念
using PostEntityFn = std::function<void(ECS::Entity, const Resource::EntityDesc &)>;

// ========================================================================
// 基础组件写入（每个函数只做"一次 AddComponent"，不做查表）
// ========================================================================

/// 创建实体 + NameComponent（名称缺省用 fallbackName；持久化 ID 由十六进制串解析或自动分配）
ECS::Entity CreateEntityWithName(ECS::Registry &registry, const std::string &name,
                                 const std::string &persistentIdHex = {});

/// 写入 TransformComponent；`transform == nullptr` 时写单位变换（位置 0 / 旋转单位四元数 / 缩放 1）
void WriteTransform(ECS::Registry &registry, ECS::Entity entity, const Resource::TransformDesc *transform);

/// 写入关系组件（Parent / Socket / Group / Follow；Socket 额外写 SocketAttachmentComponent）
void WriteRelationships(ECS::Registry &registry, ECS::Entity entity,
                        const std::vector<Resource::RelationshipDesc> &relationships);

/// 写入 StaticComponent（静态实体烘焙矩阵缓存；动态实体不写）
void WriteStaticComponent(ECS::Registry &registry, ECS::Entity entity);

/// 写入 SkinnedComponent（skeleton 无效时不写）
void WriteSkinned(ECS::Registry &registry, ECS::Entity entity, Resource::SkeletonHandle skeleton,
                  const std::string &clipName, Resource::ClipHandle clip);

// ========================================================================
// 网格 + 渲染槽
//
//   槽位粒度 = 材质：同材质的多个子网格聚合成**一个槽位 + 多段 subMeshRanges**；
//   子网格区间来自句柄几何的子网格表（`BaseVertexLocation` 恒 0，索引绝对化）。
// ========================================================================
bool WriteMesh(ECS::Registry &registry, ECS::Entity entity, Resource::GeometryHandle geometry,
               const std::vector<Resource::MaterialHandle> &materials, bool castsShadow, bool receivesShadow,
               Boot::GameContext *context, const std::string &entityName = {});

/// 按 `EntityDesc` 写资产派生组件（网格 + 渲染槽）：几何/材质 key 经 `geoMap` / `matMap` 解析。
///   装配器的"每实体资产部分"单点实现；消费者（编辑器/Game）自行创建实体后可调用它。
bool WriteEntityAsset(ECS::Registry &registry, ECS::Entity entity, const Resource::EntityDesc &desc,
                      const GeometryMap &geoMap, const MaterialMap &matMap, Boot::GameContext *context,
                      const std::string &entityName = {});

/// `EntityDesc.persistentId` 十六进制字符串 → uint64（解析失败返回 0，由调用方退回自动分配）
uint64_t ParsePersistentIdHex(const std::string &hex);

} // namespace Construct
} // namespace DX12Engine
