#include "SkeletonManager.h"
#include "Common/Common.h"
#include <algorithm>
#include <cassert>

namespace DX12Engine::Resource {

void SkeletonManager::Initialize(uint32_t initialCapacity) {
    if (m_initialized) {
        Shutdown();
    }

    m_capacity = std::min(initialCapacity, MAX_CAPACITY);
    m_entries.resize(m_capacity);
    m_freeList.reserve(m_capacity);

    for (uint32_t i = 0; i < m_capacity; ++i) {
        m_freeList.push_back(m_capacity - 1 - i);
    }

    m_nextGeneration = 1;
    m_initialized = true;
}

void SkeletonManager::Shutdown() {
    if (!m_initialized) {
        return;
    }

    m_entries.clear();
    m_freeList.clear();
    m_pendingReleases.clear();
    m_capacity = 0;
    m_nextGeneration = 1;
    m_initialized = false;
}

// ============================================================================
// 内部：分配/释放条目
// ============================================================================

uint32_t SkeletonManager::AllocateEntry() {
    if (m_freeList.empty()) {
        // 扩容
        uint32_t newCapacity = std::min(m_capacity * 2, MAX_CAPACITY);
        if (newCapacity <= m_capacity) {
            return UINT32_MAX;
        }

        m_entries.resize(newCapacity);
        for (uint32_t i = newCapacity - 1; i >= m_capacity; --i) {
            m_freeList.push_back(i);
        }
        m_capacity = newCapacity;
    }

    uint32_t index = m_freeList.back();
    m_freeList.pop_back();
    return index;
}

void SkeletonManager::FreeEntry(uint32_t index) {
    m_entries[index].inUse = false;
    m_entries[index].data = SkeletonData();
    m_freeList.push_back(index);
}

// ============================================================================
// 注册
// ============================================================================

SkeletonHandle SkeletonManager::RegisterSkeleton(const SkeletonData &data) {
    if (!m_initialized) {
        OutputDebugStringW(L"[SkeletonManager] RegisterSkeleton FAILED: not initialized\n");
        return SkeletonHandle::Invalid();
    }

    uint32_t index = AllocateEntry();
    if (index == UINT32_MAX) {
        OutputDebugStringW(L"[SkeletonManager] RegisterSkeleton FAILED: AllocateEntry returned UINT32_MAX\n");
        return SkeletonHandle::Invalid();
    }

    Entry &entry = m_entries[index];
    entry.data = data;
    entry.generation = m_nextGeneration++;
    entry.refCount = 1; // 首次注册引用计数为 1
    entry.inUse = true;

    SkeletonHandle handle;
    handle.index = index;
    handle.generation = entry.generation & 0x3FF;

    wchar_t dbg[128];
    swprintf_s(dbg, L"[SkeletonManager] Registered skeleton at index=%d gen=%d bones=%zu\n", index, handle.generation,
               data.BoneCount());
    OutputDebugStringW(dbg);
    return handle;
}

// 2026-12-06：`M3d` 二进制骨架解析（M3dHeader / ReadM3dHeader / ReadBoneKeyframes）已随
//   `LoadFromM3d` 一并删除 —— 旧二进制路线退役，`.bone` 的解析唯一实现是
//   `Asset/IO/Loader/SkeletonLoader.h::ParseSkeletonFile`。

// 2026-12-06：`LoadFromM3d`（旧二进制骨架）已删除 —— 零调用者，且二进制路线退役。
//   骨架加载唯一入口：`SkeletonData` 值 + `RegisterSkeleton`（解析见 SkeletonLoader::ParseSkeletonFile）。

// ============================================================================
// 2026-12-06：`LoadFromJSON` 已删除 —— Manager 不再承担路径解析与 IO。
//   骨架加载唯一入口 = 资产层解析值 + 本类 `RegisterSkeleton`：
//     `SkeletonLoader::LoadSkeletonFile(path, SkeletonData&, error)` → `RegisterSkeleton(data)`
//   （异步路径由 `SkeletonLoadTask` 复用同一解析函数）。
// ============================================================================

const SkeletonData *SkeletonManager::GetSkeleton(SkeletonHandle handle) const {
    if (!IsValid(handle)) {
        return nullptr;
    }
    return &m_entries[handle.index].data;
}

bool SkeletonManager::IsValid(SkeletonHandle handle) const {
    if (!m_initialized) {
        return false;
    }
    if (handle.index >= m_capacity) {
        return false;
    }
    const Entry &entry = m_entries[handle.index];
    return entry.inUse && entry.generation == handle.generation;
}

uint32_t SkeletonManager::GetBoneCount(SkeletonHandle handle) const {
    const auto *data = GetSkeleton(handle);
    return data ? data->BoneCount() : 0;
}

// ============================================================================
// 骨骼计算
// ============================================================================

bool SkeletonManager::ComputeFinalTransforms(SkeletonHandle handle, const std::string &clipName, float timePos,
                                             std::vector<DirectX::XMFLOAT4X4> &outFinalTransforms) const {
    const auto *data = GetSkeleton(handle);
    if (!data) {
        return false;
    }

    outFinalTransforms.resize(data->BoneCount());
    data->GetFinalTransforms(clipName, timePos, outFinalTransforms);
    return true;
}

float SkeletonManager::GetClipDuration(SkeletonHandle handle, const std::string &clipName) const {
    const auto *data = GetSkeleton(handle);
    if (!data) {
        return 0.0f;
    }
    auto it = data->Animations.find(clipName);
    if (it == data->Animations.end()) {
        return 0.0f;
    }
    return it->second.GetClipEndTime();
}

// ============================================================================
// 释放与引用计数
// ============================================================================

void SkeletonManager::Retain(SkeletonHandle handle) {
    if (!IsValid(handle))
        return;
    m_entries[handle.index].refCount++;
}

void SkeletonManager::Release(SkeletonHandle handle, uint64_t fenceValue) {
    if (!IsValid(handle)) {
        return;
    }

    Entry &entry = m_entries[handle.index];
    if (entry.refCount > 0)
        entry.refCount--;
    if (entry.refCount > 0)
        return;

    m_pendingReleases.push_back({handle.index, handle.generation, fenceValue});
}

void SkeletonManager::Reclaim(uint64_t completedFence) {
    auto it = m_pendingReleases.begin();
    while (it != m_pendingReleases.end()) {
        if (it->fenceValue <= completedFence) {
            const Entry &entry = m_entries[it->index];
            if (entry.inUse && entry.generation == it->generation) {
                FreeEntry(it->index);
            }
            it = m_pendingReleases.erase(it);
        } else {
            ++it;
        }
    }
}

// ============================================================================
// 统计
// ============================================================================

uint32_t SkeletonManager::GetActiveCount() const {
    uint32_t count = 0;
    for (const auto &entry : m_entries) {
        if (entry.inUse) {
            ++count;
        }
    }
    return count;
}

uint32_t SkeletonManager::GetCapacity() const { return m_capacity; }

} // namespace DX12Engine::Resource
