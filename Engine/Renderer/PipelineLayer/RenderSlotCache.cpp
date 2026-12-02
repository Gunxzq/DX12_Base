#include "RenderSlotCache.h"
#include <cassert>
#include <cstring>

namespace DX12Engine {
namespace Renderer {

void RenderSlotCache::Rebuild(ECS::Registry &registry) {
    m_slotTable.clear();

    auto view = registry.view<ECS::MeshComponent, ECS::RenderSlotComponent>();
    for (auto entity : view) {
        const auto &slotComp = view.get<ECS::RenderSlotComponent>(entity);
        std::vector<ECS::RenderSlot> slots;
        slots.reserve(slotComp.slots.size());
        for (const auto &slot : slotComp.slots) {
            if (slot.IsValid())
                slots.push_back(slot);
        }
        if (!slots.empty())
            m_slotTable[entity] = std::move(slots);
    }

    m_blockExpanded.clear();
    auto blockView = registry.view<ECS::BlockComponent>();
    for (auto blockEntity : blockView) {
        const auto &bc = blockView.get<ECS::BlockComponent>(blockEntity);
        std::vector<Entry> expanded;
        expanded.reserve(bc.memberEntities.size());
        for (auto member : bc.memberEntities) {
            auto mit = m_slotTable.find(member);
            if (mit == m_slotTable.end())
                continue;
            const auto *meshComp = registry.TryGetComponent<ECS::MeshComponent>(member);
            const auto *transformComp = registry.TryGetComponent<ECS::TransformComponent>(member);
            auto *staticComp = registry.TryGetComponent<ECS::StaticComponent>(member);
            const auto *billboardComp = registry.TryGetComponent<ECS::BillboardComponent>(member);
            for (const auto &slot : mit->second) {
                Entry e;
                e.entity = member; // 成员实体（组件指针缓存，Builder 零 TryGetComponent）
                e.slot = slot;
                e.meshComp = meshComp;
                e.transformComp = transformComp;
                e.staticComp = staticComp;
                e.blockComp = &bc; // 块来源标记：Builder 跳过逐实例视锥
                e.billboardComp = billboardComp; // 公告牌组件（Builder 零查询）
                expanded.push_back(e);
            }
        }
        if (!expanded.empty())
            m_blockExpanded[blockEntity] = std::move(expanded);
    }

    m_dirty = false; // 重建完成，清脏
}

void RenderSlotCache::Dispatch(ECS::Registry &registry, const CulledSet &culledSet, const EntityFilter &filter) {
    for (auto &bucket : m_buckets)
        bucket.clear();

    m_dispatchEntries.clear();

    {
        size_t reserveHint = 0;
        for (const auto &kv : m_blockExpanded)
            reserveHint += kv.second.size();
        m_dispatchEntries.reserve(reserveHint + 128); // 块展开成员 + 表分发余量
    }

    for (const auto &entry : culledSet.entries) {
        if (filter && !filter(entry.entity))
            continue;

        const auto *blockComp = registry.TryGetComponent<ECS::BlockComponent>(entry.entity);
        if (blockComp) {
            auto bit = m_blockExpanded.find(entry.entity);
            if (bit != m_blockExpanded.end()) {
                for (const auto &e : bit->second) {
                    size_t bucketIdx = static_cast<size_t>(e.slot.shaderType);
                    assert(static_cast<size_t>(e.slot.shaderType) < m_buckets.size() &&
                           "[CullDiag] block entry shaderType out of range (heap corruption?)");
                    if (bucketIdx >= m_buckets.size())
                        bucketIdx = static_cast<size_t>(ShaderType::Unknown);
                    m_buckets[bucketIdx].push_back(&e); // 2026-08-10 引用化：存指向 m_blockExpanded 缓存的指针
                }
            }
            continue;
        }

        auto it = m_slotTable.find(entry.entity);
        if (it == m_slotTable.end())
            continue;

        const auto *meshComp = registry.TryGetComponent<ECS::MeshComponent>(entry.entity);
        const auto *transformComp = registry.TryGetComponent<ECS::TransformComponent>(entry.entity);
        auto *staticComp = registry.TryGetComponent<ECS::StaticComponent>(entry.entity);
        const auto *billboardComp = registry.TryGetComponent<ECS::BillboardComponent>(entry.entity);

        for (const auto &slot : it->second) {
            // [CullDiag] 缓存表条目 shaderType 必须合法（堆损坏/越界写 → 越界枚举 → 静默 Unknown 掩盖）
            assert(static_cast<size_t>(slot.shaderType) < m_buckets.size() &&
                   "[CullDiag] slot shaderType out of range (heap corruption?)");
            size_t bucketIdx = static_cast<size_t>(slot.shaderType);
            if (bucketIdx >= m_buckets.size())
                bucketIdx = static_cast<size_t>(ShaderType::Unknown);
            Entry e;
            e.entity = entry.entity;
            e.slot = slot;
            e.meshComp = meshComp;
            e.transformComp = transformComp;
            e.staticComp = staticComp;
            e.billboardComp = billboardComp;
            // 2026-08-10 引用化：普通实体 Entry 存 m_dispatchEntries（帧内有效），桶存指向它的指针
            m_dispatchEntries.push_back(e);
            m_buckets[bucketIdx].push_back(&m_dispatchEntries.back());
        }
    }
}

void RenderSlotCache::DispatchAll(const EntityFilter &filter) {
    for (auto &bucket : m_buckets)
        bucket.clear();

    for (const auto &[entity, slots] : m_slotTable) {
        if (filter && !filter(entity))
            continue;

        for (const auto &slot : slots) {

            assert(static_cast<size_t>(slot.shaderType) < m_buckets.size() &&
                   "[CullDiag] DispatchAll slot shaderType out of range (heap corruption?)");

            size_t bucketIdx = static_cast<size_t>(slot.shaderType);

            if (bucketIdx >= m_buckets.size())
                bucketIdx = static_cast<size_t>(ShaderType::Unknown);

            m_dispatchEntries.push_back(Entry{entity, slot});
            m_buckets[bucketIdx].push_back(&m_dispatchEntries.back());
        }
    }
}

void RenderSlotCache::ForEachBucket(const char *rendererName,
                                    const std::function<void(ShaderType, const Bucket &)> &fn) const {
    if (!rendererName || !fn)
        return;

    for (size_t i = 0; i < m_buckets.size(); ++i) {
        ShaderType st = static_cast<ShaderType>(i);
        if (st == ShaderType::Count)
            continue;

        const char *bucketRenderer = nullptr;
        if (st == ShaderType::Unknown) {

            bucketRenderer = "opaque"; // Unknown fallback 默认 opaque（§4.1）

        } else {
            const MaterialRoute *route = FindMaterialRoute(st);
            if (!route)
                continue;
            bucketRenderer = route->renderer;
        }

        if (std::strcmp(bucketRenderer, rendererName) != 0)
            continue;
        if (m_buckets[i].empty())
            continue;

        fn(st, m_buckets[i]);
    }
}

void RenderSlotCache::Clear() {
    m_slotTable.clear();
    m_blockExpanded.clear();
    m_dispatchEntries.clear();

    for (auto &bucket : m_buckets)
        bucket.clear();
}

} // namespace Renderer
} // namespace DX12Engine
