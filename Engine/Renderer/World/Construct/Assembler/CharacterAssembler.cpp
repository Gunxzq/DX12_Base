#include "CharacterAssembler.h"

#include "Boot/GameContext.h"
#include "ECS/Core/Components/Name.h"
#include "ECS/Core/Components/Relationship.h"
#include "ECS/Core/Components/Render.h" // RenderSlotComponent（蒙皮桶路由改写 shaderType）
#include "ECS/Core/Registry.h"
#include "Logger/Logger.h"
#include "Renderer/PipelineLayer/ShaderRoute.h" // Renderer::ShaderType
#include <string>

namespace DX12Engine::Construct {

std::vector<ECS::Entity> AssembleCharacter(ECS::Registry &registry, const CharacterConstructData &data,
                                           Boot::GameContext *context, const PostPartFn &post) {
    std::vector<ECS::Entity> built;
    if (!context) {
        return built;
    }

    auto *log = context->Logging;
    if (!data.IsValid()) {
        if (log)
            log->Error("[CharacterAssembler] 产物无效（parts 为空或根部件无几何），角色='{}' 装配放弃", data.id.name);
        return built;
    }

    const size_t partCount = data.parts.size();
    built.resize(partCount);
    std::vector<uint64_t> persistentIds(partCount, 0);

    // ── Pass A：实体 + 资产派生组件（骨架/剪辑已内联，蒙皮一次写完）──
    for (size_t i = 0; i < partCount; ++i) {
        const CharacterPartConstructData &part = data.parts[i];
        const std::string name =
            part.name.empty() ? (data.id.name + "#" + std::to_string(i)) : part.name;

        const ECS::Entity entity = CreateEntityWithName(registry, name);
        built[i] = entity;
        persistentIds[i] = registry.GetComponent<ECS::NameComponent>(entity).persistentId;

        // 实例位姿由调用方（场景 / 编辑器）后置设置，这里只落单位变换占位
        WriteTransform(registry, entity, nullptr);

        if (!WriteMesh(registry, entity, part.mesh, part.materialSlots, part.castsShadow, part.receivesShadow,
                       context, name)) {
            if (log)
                log->Warn("[CharacterAssembler] 部件 '{}' 几何句柄无效，只写名称/变换", name);
        }

        if (data.IsSkinned()) {
            WriteSkinned(registry, entity, data.skeleton, data.initialClipName, data.initialClip);
            // 蒙皮网格必须落在 "skinned" 桶：SkinnedRenderItemBuilder 只消费该桶（材质名路由不足以覆盖）
            if (auto *slots = registry.TryGetComponent<ECS::RenderSlotComponent>(entity)) {
                for (auto &slot : slots->slots)
                    slot.shaderType = Renderer::ShaderType::Skinned;
            }
        }

        if (post)
            post(entity, part);
    }

    // ── Pass B：挂接关系（产物保证 parentPart < 自身下标，父实体的 persistentId 已就绪）──
    for (size_t i = 0; i < partCount; ++i) {
        const CharacterPartConstructData &part = data.parts[i];

        ECS::RelationshipKind kind = ECS::RelationshipKind::Parent;
        uint64_t target = 0;
        if (part.parentPart >= 0 && static_cast<size_t>(part.parentPart) < persistentIds.size()) {
            target = persistentIds[static_cast<size_t>(part.parentPart)];
        } else if (!part.socket.empty() && i != 0 && !persistentIds.empty()) {
            kind = ECS::RelationshipKind::Socket;
            target = persistentIds[0]; // 挂点挂在根部件（骨架拥有者）上
        } else {
            continue; // 根部件无关系
        }
        if (target == 0) {
            if (log)
                log->Warn("[CharacterAssembler] 部件 '{}' 关系目标 persistentId 为 0（跳过挂接）", part.name);
            continue;
        }

        ECS::RelationshipComponent rel;
        rel.targetId = target;
        rel.kind = kind;
        registry.AddComponent<ECS::RelationshipComponent>(built[i], std::move(rel));

        if (kind == ECS::RelationshipKind::Socket) {
            ECS::SocketAttachmentComponent attach;
            attach.socketName = part.socket;
            registry.AddComponent<ECS::SocketAttachmentComponent>(built[i], std::move(attach));
        }
    }

    return built;
}

} // namespace DX12Engine::Construct
