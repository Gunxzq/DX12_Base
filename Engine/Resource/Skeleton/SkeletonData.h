#pragma once

#include "Asset/Definitions/Metadata.h" // 资产元数据（所有资产共用）

#include <DirectXMath.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Resource {

// ============================================================================
// 关键帧定义
// ============================================================================
struct Keyframe {
    float TimePos = 0.0f;
    DirectX::XMFLOAT3 Translation = {0.0f, 0.0f, 0.0f};
    DirectX::XMFLOAT3 Scale = {1.0f, 1.0f, 1.0f};
    DirectX::XMFLOAT4 RotationQuat = {0.0f, 0.0f, 0.0f, 1.0f};
};

// ============================================================================
// 骨骼动画（一根骨头的所有关键帧）
// ============================================================================
struct BoneAnimation {
    std::vector<Keyframe> Keyframes;

    float GetStartTime() const;
    float GetEndTime() const;
    void Interpolate(float t, DirectX::XMFLOAT4X4 &outMatrix) const;
};

// ============================================================================
// 动画片段（如"Walk"、"Attack"，包含所有骨骼的动画）
// ============================================================================
struct AnimationClip {
    std::vector<BoneAnimation> BoneAnimations;
    Metadata metadata; // 资产元数据（.anim 的 metadata 块；缺省全默认值）

    float GetClipStartTime() const;
    float GetClipEndTime() const;
    void Interpolate(float t, std::vector<DirectX::XMFLOAT4X4> &outBoneTransforms) const;
};

// ============================================================================
// 锚点（挂点）— 骨架内的有名坐标系
//
//   引用一块骨骼作为父坐标系；不是骨骼、不参与蒙皮、不进骨骼层级。
//   可被武器 / 特效口 / IK 目标 / 相机肩位按名消费（见 CharacterAsset.md §五）。
// ============================================================================
struct SocketDesc {
    std::string Name;                          // 锚点名（骨架内唯一）
    std::string Bone;                          // 父骨骼名（空 = 挂骨架根部）
    DirectX::XMFLOAT3 Position = {0, 0, 0};    // 相对父坐标系平移
    DirectX::XMFLOAT4 Rotation = {0, 0, 0, 1}; // 相对父坐标系四元数 [x,y,z,w]
    DirectX::XMFLOAT3 Scale = {1, 1, 1};       // 相对父坐标系缩放
};

// ============================================================================
// 骨骼数据（一个完整骨架的所有数据）
// ============================================================================
struct SkeletonData {
    std::vector<int> BoneHierarchy;                            // 父骨骼索引
    std::vector<DirectX::XMFLOAT4X4> BoneOffsets;              // 偏移矩阵（绑定姿势逆矩阵）
    std::vector<std::string> BoneNames;                        // 骨骼名称
    std::unordered_map<std::string, AnimationClip> Animations; // 动画片段列表
    std::vector<SocketDesc> Sockets;                           // 锚点表（.bone v2；v1 为空）
    Metadata metadata;                                         // 资产元数据（.bone 的 metadata 块；缺省全默认值）

    uint32_t BoneCount() const { return static_cast<uint32_t>(BoneHierarchy.size()); }
    bool IsValid() const { return !BoneHierarchy.empty(); }

    // 计算最终变换矩阵（从骨骼局部空间到根空间，再乘以偏移矩阵）
    void GetFinalTransforms(const std::string &clipName, float timePos,
                            std::vector<DirectX::XMFLOAT4X4> &outFinalTransforms) const;
};

// ============================================================================
// 用**独立剪辑资产**（.anim → AnimationClip，非骨架内嵌 Animations）采样骨骼最终矩阵。
//
// 数学与 SkeletonData::GetFinalTransforms 完全一致：
//   clip.Interpolate(t) → 层级累乘（toParent × parentToRoot）→ BoneOffsets × toRoot → **转置**（GPU-ready）
//
// 动机（2026-12-03）：剪辑原子化后不再内嵌骨架；预览面板与未来的 AnimationAdvancer
//   必须共用同一份合成逻辑，避免两处各写一遍（此前面板内联实现，Animation 系统尚缺）。
// ============================================================================
void ComputeFinalTransformsWithClip(const SkeletonData &skeleton, const AnimationClip &clip, float timePos,
                                    std::vector<DirectX::XMFLOAT4X4> &outFinalTransforms);

} // namespace DX12Engine::Resource
