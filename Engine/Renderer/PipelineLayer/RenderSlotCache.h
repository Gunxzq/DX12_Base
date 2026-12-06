#pragma once

#include "ECS/Core/Components.h"
#include "ECS/Core/Components/Block.h"
#include "ECS/Core/Entity.h"
#include "ECS/Core/Registry.h"
#include "Renderer/World/Runtime/CullingLayer/CulledSet.h"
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
    // 2026-12-05：与 `Dispatch` 同构需要 Registry（过滤已销毁实体 + 填组件指针）→ 显式传入；
    //   传 nullptr 时退化为"只清桶 + 组件指针留空"（仅供无 Registry 的清理路径使用）。
    void DispatchAll(ECS::Registry *registry, const EntityFilter &filter = nullptr);

    void ForEachBucket(const char *rendererName, const std::function<void(ShaderType, const Bucket &)> &fn) const;
    const Bucket &GetBucket(ShaderType type) const { return m_buckets[static_cast<size_t>(type)]; }

    /// 只清**每帧派生产物**（桶 + 帧内条目容器），**不动**缓存表 `m_slotTable` / `m_blockExpanded`。
    ///   用途：Idle 等"管线不运行"的帧 —— 桶里可能残留上一帧/已销毁实体的 `Entry*`，
    ///   必须清空否则下游构建器会消费陈旧条目。
    ///   注意**不要**用 `Clear()` 代替：它会把缓存表也清掉，而缓存表只在 `IsDirty()` 时重建
    ///   → 清掉后不会自动恢复（实体永久消失）。
    void ClearBuckets();

    void Clear();

    // ── [CacheDiag 2026-12-06] 诊断用只读访问器（不参与渲染逻辑）──
    //   用途：验证"装配后是否置脏 → 缓存表/块展开是否真的建起来 → 桶是否被填"。
    //   对应日志在 `EditorRenderBuilderSystems.cpp`（EditorBuilderUpload），确认后可一并删除。
    size_t GetSlotTableEntityCount() const { return m_slotTable.size(); }
    size_t GetBlockExpandedSize() const { return m_blockExpanded.size(); }
    size_t GetDispatchEntryCount() const { return m_dispatchEntries.size(); }

private:
    std::unordered_map<ECS::Entity, std::vector<ECS::RenderSlot>> m_slotTable;
    std::unordered_map<ECS::Entity, std::vector<Entry>> m_blockExpanded;
    std::array<Bucket, static_cast<size_t>(ShaderType::Count)> m_buckets;
    std::vector<Entry> m_dispatchEntries;

    bool m_dirty = true;
};

} // namespace Renderer
} // namespace DX12Engine
