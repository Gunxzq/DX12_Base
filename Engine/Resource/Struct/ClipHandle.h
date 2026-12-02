#pragma once
#include <cstdint>

namespace DX12Engine::Resource {

// ============================================================================
// ClipHandle — 动画剪辑（.anim）句柄
// 与 SkeletonHandle 同构：index(22bit) + generation(10bit)，支持代际复用
// ============================================================================
struct ClipHandle {
    uint32_t index : 22;      // 最大支持 4,194,304 个剪辑资源
    uint32_t generation : 10; // 最大 1024 次复用

    static constexpr ClipHandle Invalid() { return {0x3FFFFF, 0}; }
    bool IsValid() const { return index != 0x3FFFFF; }
    operator uint32_t() const { return *reinterpret_cast<const uint32_t *>(this); }

    static ClipHandle FromUint32(uint32_t val) {
        ClipHandle h;
        *reinterpret_cast<uint32_t *>(&h) = val;
        return h;
    }
};

} // namespace DX12Engine::Resource
