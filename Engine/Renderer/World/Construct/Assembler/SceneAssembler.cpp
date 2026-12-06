#include "SceneAssembler.h"

#include "Asset/Definitions/SerializationTypes.h" // EntityDesc / MeshDesc / RelationshipDesc
#include "Boot/GameContext.h"
#include "ECS/Core/Components/Name.h"
#include "ECS/Core/Components/Relationship.h"
#include "ECS/Core/Registry.h"
#include "Logger/Logger.h"
#include <functional>
#include <string>

namespace DX12Engine::Construct {

namespace {

/// 材质 key 列表 → 句柄（缺失的占位为无效句柄，由 WriteMesh 跳过并告警）
std::vector<Resource::MaterialHandle> ResolveMaterialHandles(const MaterialMap &matMap,
                                                             const std::vector<std::string> &keys,
                                                             const std::string &entityName,
                                                             Logger::Logger *log) {
    std::vector<Resource::MaterialHandle> handles;
    handles.reserve(keys.size());
    for (size_t i = 0; i < keys.size(); ++i) {
        const auto it = matMap.find(keys[i]);
        if (it == matMap.end() || !it->second.IsValid()) {
            if (log)
                log->Warn("[SceneAssembler] 实体 '{}' 槽#{} 材质 key '{}' 不在 matMap（跳过该槽）", entityName, i,
                          keys[i]);
            handles.push_back(Resource::MaterialHandle::Invalid());
            continue;
        }
        handles.push_back(it->second);
    }
    return handles;
}

} // namespace

SceneAssembleResult AssembleScene(ECS::Registry &registry, const SceneConstructData &data,
                                  Boot::GameContext *context, const PostEntityFn &post) {
    SceneAssembleResult result;
    if (!context)
        return result;

    auto *log = context->Logging;

    // 递归构建：父先于子；子实体的父关系用**父实体的 persistentId** 表达
    std::function<uint64_t(const Resource::EntityDesc &, uint64_t, bool)> build =
        [&](const Resource::EntityDesc &desc, uint64_t parentPersistentId, bool hasParent) -> uint64_t {
        const std::string name = desc.name.empty() ? (data.id.name + "#entity") : desc.name;

        const ECS::Entity entity = CreateEntityWithName(registry, name, desc.persistentId);
        result.entities.push_back(entity);
        const uint64_t persistentId = registry.GetComponent<ECS::NameComponent>(entity).persistentId;

        WriteTransform(registry, entity, desc.transform ? &*desc.transform : nullptr);

        // ── 网格 + 渲染槽（几何/材质 key 经产物自带的两张表解析）──
        if (desc.mesh) {
            const auto geoIt = data.geoMap.find(desc.mesh->geometry);
            if (geoIt != data.geoMap.end() && geoIt->second.IsValid()) {
                const std::vector<Resource::MaterialHandle> materials =
                    ResolveMaterialHandles(data.matMap, desc.mesh->materials, name, log);
                if (!WriteMesh(registry, entity, geoIt->second, materials, desc.mesh->castsShadow,
                               desc.mesh->receivesShadow, context, name))
                    ++result.meshWriteFailed;
            } else {
                ++result.meshWriteFailed;
                if (log)
                    log->Warn("[SceneAssembler] 实体 '{}' 几何 key '{}' 不在 geoMap（跳过网格）", name,
                              desc.mesh->geometry);
            }
        }

        // ── 描述里显式声明的实体关系 ──
        if (!desc.relationships.empty())
            WriteRelationships(registry, entity, desc.relationships);

        // ── children 的父子关系 ──
        if (hasParent && parentPersistentId != 0) {
            ECS::RelationshipComponent rel;
            rel.targetId = parentPersistentId;
            rel.kind = ECS::RelationshipKind::Parent;
            registry.AddComponent<ECS::RelationshipComponent>(entity, std::move(rel));
        }

        if (post)
            post(entity, desc);

        for (const auto &child : desc.children)
            build(child, persistentId, true);

        return persistentId;
    };

    result.entities.reserve(data.entities.size());
    for (const auto &desc : data.entities)
        build(desc, 0, false);

    if (log && result.meshWriteFailed > 0)
        log->Warn("[SceneAssembler] 场景 '{}' 有 {} 个实体的网格未写入（几何/材质缺失）", data.id.name,
                  result.meshWriteFailed);

    return result;
}

} // namespace DX12Engine::Construct
