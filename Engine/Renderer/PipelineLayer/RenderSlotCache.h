#pragma once

#include "ECS/Core/Components.h"
#include "ECS/Core/Components/Block.h"
#include "ECS/Core/Entity.h"
#include "ECS/Core/Registry.h"
#include "Renderer/CullingLayer/CulledSet.h"
#include "Renderer/PipelineLayer/ShaderRoute.h"
#include <array>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace DX12Engine {
namespace Renderer {

class RenderSlotCache {
public:
    struct Entry {
        ECS::Entity entity = ECS::INVALID_ENTITY;
        ECS::RenderSlot slot;
        const ECS::MeshComponent *meshComp = nullptr;
        const ECS::TransformComponent *transformComp = nullptr;
        ECS::StaticComponent *staticComp = nullptr;
        const ECS::BlockComponent *blockComp = nullptr;
        // 2026-12-01：公告牌组件指针随 Entry 缓存——此前 Builder 每帧对每个条目做一次
        // TryGetComponent<BillboardComponent>（City 12139 条目/帧）。缓存后逐条目零查询。
        const ECS::BillboardComponent *billboardComp = nullptr;
    };

    using Bucket = std::vector<const Entry *>;
    using EntityFilter = std::function<bool(ECS::Entity)>;

    void Rebuild(ECS::Registry &registry);

    void MarkDirty() { m_dirty = true; }
    bool IsDirty() const { return m_dirty; }

    void Dispatch(ECS::Registry &registry, const CulledSet &culledSet, const EntityFilter &filter = nullptr);
    void DispatchAll(const EntityFilter &filter = nullptr);

    void ForEachBucket(const char *rendererName, const std::function<void(ShaderType, const Bucket &)> &fn) const;
    const Bucket &GetBucket(ShaderType type) const { return m_buckets[static_cast<size_t>(type)]; }

    void Clear();

private:
    std::unordered_map<ECS::Entity, std::vector<ECS::RenderSlot>> m_slotTable;
    std::unordered_map<ECS::Entity, std::vector<Entry>> m_blockExpanded;
    std::array<Bucket, static_cast<size_t>(ShaderType::Count)> m_buckets;
    std::vector<Entry> m_dispatchEntries;

    bool m_dirty = true;
};

} // namespace Renderer
} // namespace DX12Engine
