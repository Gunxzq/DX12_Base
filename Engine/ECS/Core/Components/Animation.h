#pragma once
#include "Resource/Struct/ClipHandle.h"
#include "Resource/Struct/SkeletonHandle.h"
#include <d3d12.h>
#include <string>

namespace DX12Engine::ECS {

// 骨骼动画组件
struct SkinnedComponent {
    Resource::SkeletonHandle skeletonHandle;
    std::string currentClip;                                     // 剪辑名（调试/回显用；播放以 clip 为准）
    Resource::ClipHandle clip = Resource::ClipHandle::Invalid(); // 原子剪辑资产（.anim，2026-12-03）
    float timePos = 0.0f;
    float playSpeed = 1.0f; // 播放速度（负值 = 倒放）
    bool playing = true;    // 是否推进（Seek 时置 false 即可定格）
    bool loop = true;       // 循环

    D3D12_GPU_VIRTUAL_ADDRESS boneBufferAddress = 0; // 骨骼矩阵段地址（AnimationAdvancer 每帧写入）

    bool IsValid() const { return skeletonHandle.IsValid(); }
};

} // namespace DX12Engine::ECS
