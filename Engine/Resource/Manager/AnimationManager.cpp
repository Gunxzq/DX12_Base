#include "AnimationManager.h"
#include "Asset/IO/Loader/AnimLoader.h"
#include "Common/Common.h"
#include "Core/Vfs.h" // 路径统一解析（虚拟绝对 → 物理）
#include <algorithm>

namespace DX12Engine::Resource {

void AnimationManager::Initialize(uint32_t initialCapacity) {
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

void AnimationManager::Shutdown() {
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

uint32_t AnimationManager::AllocateEntry() {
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

void AnimationManager::FreeEntry(uint32_t index) {
    m_entries[index].inUse = false;
    m_entries[index].clip = AnimationClip();
    m_freeList.push_back(index);
}

// ============================================================================
// 注册/加载
// ============================================================================

ClipHandle AnimationManager::RegisterClip(const AnimationClip &clip) {
    if (!m_initialized) {
        OutputDebugStringW(L"[AnimationManager] RegisterClip FAILED: not initialized\n");
        return ClipHandle::Invalid();
    }

    uint32_t index = AllocateEntry();
    if (index == UINT32_MAX) {
        OutputDebugStringW(L"[AnimationManager] RegisterClip FAILED: AllocateEntry returned UINT32_MAX\n");
        return ClipHandle::Invalid();
    }

    Entry &entry = m_entries[index];
    entry.clip = clip;
    entry.generation = m_nextGeneration++;
    entry.refCount = 1; // 首次注册引用计数为 1
    entry.inUse = true;

    ClipHandle handle;
    handle.index = index;
    handle.generation = entry.generation & 0x3FF;

    wchar_t dbg[128];
    swprintf_s(dbg, L"[AnimationManager] Registered clip at index=%d gen=%d bones=%zu\n", index, handle.generation,
               clip.BoneAnimations.size());
    OutputDebugStringW(dbg);
    return handle;
}

ClipHandle AnimationManager::LoadFromJSON(const std::string &animPath, const std::vector<std::string> &boneNames) {
    if (!m_initialized) {
        return ClipHandle::Invalid();
    }

    // 路径解析归属资产管线（2026-12-05）：接受虚拟绝对（/Content/...）或物理绝对，统一转物理
    const std::string resolvedPath = DX12Engine::Core::Vfs::ResolveFromRoot(animPath);

    AnimationClip clip;
    if (!ParseAnimFile(resolvedPath, clip, boneNames))
        return ClipHandle::Invalid();

    return RegisterClip(clip);
}

// ============================================================================
// 查询
// ============================================================================

const AnimationClip *AnimationManager::GetClip(ClipHandle handle) const {
    if (!m_initialized || !handle.IsValid())
        return nullptr;
    if (handle.index >= m_entries.size())
        return nullptr;
    const Entry &entry = m_entries[handle.index];
    if (!entry.inUse || entry.generation != handle.generation)
        return nullptr;
    return &entry.clip;
}

bool AnimationManager::IsValid(ClipHandle handle) const { return GetClip(handle) != nullptr; }

float AnimationManager::GetClipDuration(ClipHandle handle) const {
    const AnimationClip *clip = GetClip(handle);
    if (!clip)
        return 0.0f;
    return clip->GetClipEndTime();
}

// ============================================================================
// 释放与引用计数
// ============================================================================

void AnimationManager::Retain(ClipHandle handle) {
    if (!IsValid(handle))
        return;
    m_entries[handle.index].refCount++;
}

void AnimationManager::Release(ClipHandle handle, uint64_t fenceValue) {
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

void AnimationManager::Reclaim(uint64_t completedFence) {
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

uint32_t AnimationManager::GetActiveCount() const {
    uint32_t count = 0;
    for (const auto &entry : m_entries) {
        if (entry.inUse) {
            ++count;
        }
    }
    return count;
}

uint32_t AnimationManager::GetCapacity() const { return m_capacity; }

} // namespace DX12Engine::Resource
