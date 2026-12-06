#include "AssemblerCommon.h"

#include "Asset/Definitions/SerializationTypes.h" // EntityDesc / TransformDesc / RelationshipDesc
#include "Boot/GameContext.h"
#include "Common/ThrowHelper.h"
#include "ECS/Core/Components/Animation.h"
#include "ECS/Core/Components/Misc.h"
#include "ECS/Core/Components/Name.h"
#include "ECS/Core/Components/Relationship.h"
#include "ECS/Core/Components/Render.h"
#include "ECS/Core/Components/Transform.h"
#include "ECS/Core/Registry.h"
#include "Logger/Logger.h"
#include "Renderer/Core/LODSystem.h"
#include "Resource/Material/MaterialManager.h"
#include "Resource/Material/MaterialResource.h" // MaterialData（name = shader 路由键）
#include "Renderer/PipelineLayer/ShaderRoute.h"
#include "Resource/Geometry/GeometryBase.h"
#include "Resource/Manager/GeometryResourceManager.h"
#include <algorithm>
#include <cstdlib>

namespace DX12Engine::Construct {

namespace {

/// "parent" / "socket" / "group" / "follow" → 枚举（未知按 Parent 兜底）
ECS::RelationshipKind ParseRelationshipKind(const std::string &kind) {
    if (kind == "socket")
        return ECS::RelationshipKind::Socket;
    if (kind == "group")
        return ECS::RelationshipKind::Group;
    if (kind == "follow")
        return ECS::RelationshipKind::Follow;
    return ECS::RelationshipKind::Parent; // "parent" / 空 / 未识别
}

} // namespace

uint64_t ParsePersistentIdHex(const std::string &hex) {
    if (hex.empty())
        return 0;
    char *end = nullptr;
    const unsigned long long value = std::strtoull(hex.c_str(), &end, 16);
    if (end == hex.c_str())
        return 0; // 完全没有解析到字符
    return static_cast<uint64_t>(value);
}

ECS::Entity CreateEntityWithName(ECS::Registry &registry, const std::string &name,
                                 const std::string &persistentIdHex) {
    const ECS::Entity entity = registry.CreateEntity();

    ECS::NameComponent nameComp;
    const uint64_t given = ParsePersistentIdHex(persistentIdHex);
    nameComp.persistentId = given != 0 ? given : ECS::NextPersistentId();
    nameComp.name = name;
    registry.AddComponent<ECS::NameComponent>(entity, std::move(nameComp));
    return entity;
}

void WriteTransform(ECS::Registry &registry, ECS::Entity entity, const Resource::TransformDesc *transform) {
    if (!transform) {
        registry.AddComponent<ECS::TransformComponent>(entity, DirectX::XMFLOAT3(0.0f, 0.0f, 0.0f),
                                                       DirectX::XMFLOAT4(0.0f, 0.0f, 0.0f, 1.0f),
                                                       DirectX::XMFLOAT3(1.0f, 1.0f, 1.0f), 0.0f);
        return;
    }

    const auto &t = *transform;
    const DirectX::XMFLOAT3 pos(t.position.size() >= 3 ? t.position[0] : 0.0f,
                                t.position.size() >= 3 ? t.position[1] : 0.0f,
                                t.position.size() >= 3 ? t.position[2] : 0.0f);
    const DirectX::XMFLOAT4 rot(t.rotation.size() >= 4 ? t.rotation[0] : 0.0f,
                                t.rotation.size() >= 4 ? t.rotation[1] : 0.0f,
                                t.rotation.size() >= 4 ? t.rotation[2] : 0.0f,
                                t.rotation.size() >= 4 ? t.rotation[3] : 1.0f);
    const DirectX::XMFLOAT3 scl(t.scale.size() >= 3 ? t.scale[0] : 1.0f, t.scale.size() >= 3 ? t.scale[1] : 1.0f,
                                t.scale.size() >= 3 ? t.scale[2] : 1.0f);
    registry.AddComponent<ECS::TransformComponent>(entity, pos, rot, scl, t.cullDistance);
}

void WriteRelationships(ECS::Registry &registry, ECS::Entity entity,
                        const std::vector<Resource::RelationshipDesc> &relationships) {
    if (relationships.empty())
        return;

    for (const auto &rel : relationships) {
        ECS::RelationshipComponent comp;
        comp.targetId = rel.targetId;
        comp.kind = ParseRelationshipKind(rel.kind);
        registry.AddComponent<ECS::RelationshipComponent>(entity, std::move(comp));

        if (comp.kind == ECS::RelationshipKind::Socket && !rel.socketName.empty()) {
            ECS::SocketAttachmentComponent attach;
            attach.socketName = rel.socketName;
            registry.AddComponent<ECS::SocketAttachmentComponent>(entity, std::move(attach));
        }
    }
}

void WriteStaticComponent(ECS::Registry &registry, ECS::Entity entity) {
    ECS::StaticComponent comp;
    registry.AddComponent<ECS::StaticComponent>(entity, std::move(comp));
}

void WriteSkinned(ECS::Registry &registry, ECS::Entity entity, Resource::SkeletonHandle skeleton,
                  const std::string &clipName, Resource::ClipHandle clip) {
    if (!skeleton.IsValid())
        return;

    ECS::SkinnedComponent comp;
    comp.skeletonHandle = skeleton;
    comp.currentClip = clipName;
    comp.clip = clip;
    registry.AddComponent<ECS::SkinnedComponent>(entity, std::move(comp));
}

bool WriteMesh(ECS::Registry &registry, ECS::Entity entity, Resource::GeometryHandle geometry,
               const std::vector<Resource::MaterialHandle> &materials, bool castsShadow, bool receivesShadow,
               Boot::GameContext *context, const std::string &entityName) {
    if (!context || !geometry.IsValid())
        return false;

    auto *geoMgr = context->GeometryResourceManager;
    auto *lodSys = context->LODSystem;
    auto *log = context->Logging;
    if (!geoMgr || !lodSys) {
        if (log)
            log->Error("[Assembler] 几何/ LOD 管理器缺失，实体 '{}' 的网格被跳过", entityName);
        return false;
    }

    geoMgr->Retain(geometry);

    // ── 网格组件（1 LOD）──
    ECS::MeshComponent meshComp;
    Resource::LODMesh lodMesh;
    lodMesh.lodChain = {geometry};
    meshComp.lodMeshHandle = lodSys->RegisterLODMesh(lodMesh);
    meshComp.castsShadow = castsShadow;
    meshComp.receivesShadow = receivesShadow;
    if (const auto *bounds = geoMgr->GetBounds(geometry))
        meshComp.localBounds = *bounds;
    registry.AddComponent<ECS::MeshComponent>(entity, std::move(meshComp));

    // ── 渲染槽：槽位 = 材质；同材质多子网格聚合为多段 subMeshRanges ──
    ECS::RenderSlotComponent slotComp;
    const std::vector<Resource::SubMeshInfo> *subMeshes = geoMgr->GetSubMeshInfo(geometry);
    for (size_t i = 0; i < materials.size(); ++i) {
        const Resource::MaterialHandle &mat = materials[i];
        if (!mat.IsValid()) {
            if (log)
                log->Warn("[Assembler] 实体 '{}' 槽#{} 材质句柄无效（跳过该槽）", entityName, i);
            continue;
        }

        ECS::SubMeshRange range{};
        if (subMeshes && i < subMeshes->size()) {
            range.startIndex = subMeshes->at(i).startIndex;
            range.indexCount = subMeshes->at(i).indexCount;
        }

        int slotIdx = -1;
        for (size_t j = 0; j < slotComp.slots.size(); ++j) {
            if (slotComp.slots[j].material == mat) {
                slotIdx = static_cast<int>(j);
                break;
            }
        }
        if (slotIdx < 0) {
            const auto *md = context->MaterialMgr ? context->MaterialMgr->GetMaterial(mat) : nullptr;
            ECS::RenderSlot slot;
            slot.material = mat;
            slot.shaderType = md ? Renderer::ParseShaderType(md->name) : Renderer::ShaderType::Unknown;
            slot.subMeshRanges.push_back(range);
            slotComp.slots.push_back(std::move(slot));
        } else {
            slotComp.slots[static_cast<size_t>(slotIdx)].subMeshRanges.push_back(range);
        }
    }

    if (!slotComp.slots.empty())
        registry.AddComponent<ECS::RenderSlotComponent>(entity, std::move(slotComp));
    return true;
}

bool WriteEntityAsset(ECS::Registry &registry, ECS::Entity entity, const Resource::EntityDesc &desc,
                      const GeometryMap &geoMap, const MaterialMap &matMap, Boot::GameContext *context,
                      const std::string &entityName) {
    if (!desc.mesh)
        return false;

    const std::string &name = entityName.empty() ? desc.name : entityName;

    const auto geoIt = geoMap.find(desc.mesh->geometry);
    if (geoIt == geoMap.end() || !geoIt->second.IsValid()) {
        if (context && context->Logging)
            context->Logging->Warn("[Assembler] 实体 '{}' 几何 key '{}' 不在 geoMap（跳过网格）", name,
                                   desc.mesh->geometry);
        return false;
    }

    std::vector<Resource::MaterialHandle> materials;
    materials.reserve(desc.mesh->materials.size());
    for (size_t i = 0; i < desc.mesh->materials.size(); ++i) {
        const auto matIt = matMap.find(desc.mesh->materials[i]);
        if (matIt == matMap.end() || !matIt->second.IsValid()) {
            if (context && context->Logging)
                context->Logging->Warn("[Assembler] 实体 '{}' 槽#{} 材质 key '{}' 不在 matMap（跳过该槽）", name, i,
                                       desc.mesh->materials[i]);
            materials.push_back(Resource::MaterialHandle::Invalid());
            continue;
        }
        materials.push_back(matIt->second);
    }

    return WriteMesh(registry, entity, geoIt->second, materials, desc.mesh->castsShadow, desc.mesh->receivesShadow,
                     context, name);
}

} // namespace DX12Engine::Construct
