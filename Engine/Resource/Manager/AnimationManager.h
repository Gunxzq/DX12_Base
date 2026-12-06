#pragma once

#include "Resource/Skeleton/SkeletonData.h"
#include "Resource/Struct/ClipHandle.h"
#include <cstdint>
#include <string>
#include <vector>

namespace DX12Engine::Resource {

// ============================================================================
// 动画剪辑资源管理器
//
// 管理 .anim 剪辑（AnimationClip）的注册/查询/引用计数，与 SkeletonManager 同构。
// 剪辑数据独立持有（不复制到骨架 SkeletonData::Animations），
// 运行时由 AnimationSystem 采样 ClipHandle → 骨骼最终矩阵。
// 详见 Docs/architecture/animation/AnimationAsset.md §五
// ============================================================================
class AnimationManager {
public:
    AnimationManager() = default;
    ~AnimationManager() = default;

    AnimationManager(const AnimationManager &) = delete;
    AnimationManager &operator=(const AnimationManager &) = delete;

    // ========================================================================
    // 初始化/关闭
    // ========================================================================
    void Initialize(uint32_t initialCapacity = 128);
    void Shutdown();

    // ========================================================================
    // 注册/加载
    // ========================================================================
    ClipHandle RegisterClip(const AnimationClip &clip);
    // 2026-12-06：`LoadFromJSON` 已删除 —— Manager 只存值；
    //   路径 + IO 在资产层（`AnimLoader::LoadAnimationFile` → 本类 `RegisterClip`）。

    // ========================================================================
    // 查询
    // ========================================================================
    const AnimationClip *GetClip(ClipHandle handle) const;
    bool IsValid(ClipHandle handle) const;
    float GetClipDuration(ClipHandle handle) const;

    // ========================================================================
    // 释放与引用计数
    // ========================================================================
    /// 增加引用（ECS 组件拷贝时调用）
    void Retain(ClipHandle handle);

    /// 减少引用，归零时加入待释放队列
    void Release(ClipHandle handle, uint64_t fenceValue);
    void Reclaim(uint64_t completedFence);

    // ========================================================================
    // 调试/统计
    // ========================================================================
    uint32_t GetActiveCount() const;
    uint32_t GetCapacity() const;

private:
    struct Entry {
        AnimationClip clip;
        uint32_t generation = 0;
        uint32_t refCount = 0; // 引用计数
        bool inUse = false;
    };

    struct PendingRelease {
        uint32_t index;
        uint32_t generation;
        uint64_t fenceValue;
    };

    uint32_t AllocateEntry();
    void FreeEntry(uint32_t index);

    std::vector<Entry> m_entries;
    std::vector<uint32_t> m_freeList;
    std::vector<PendingRelease> m_pendingReleases;
    uint32_t m_nextGeneration = 1;
    uint32_t m_capacity = 0;
    bool m_initialized = false;

    static constexpr uint32_t INITIAL_CAPACITY = 128;
    static constexpr uint32_t MAX_CAPACITY = 16384;
};

} // namespace DX12Engine::Resource
