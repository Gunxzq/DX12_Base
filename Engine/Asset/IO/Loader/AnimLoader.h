#pragma once

#include "Resource/Skeleton/SkeletonData.h"
#include <string>
#include <vector>

namespace DX12Engine::Resource {

// ========================================================================
// AnimLoader — 解析 .anim 动画剪辑资产（JSON）为 AnimationClip
//
// 格式（AnimationAsset.md §二）：
//   { "version": 1, "name", "duration", "fps", "loop",
//     "channels": [ { "bone", "keyframes": [ { "t", "position", "rotation", "scale" } ] } ] }
//
// 语义约定：
//   - 通道 `bone` 名是命名约定字符串，加载时与 .bone 的 BoneNames 匹配（一次性 hash 建表，
//     顺序无关，比序号对齐更鲁棒）；未匹配的通道丢弃 + 警告。
//   - 输出 AnimationClip.BoneAnimations 按骨骼索引对齐（长度 = boneNames.size()）。
//   - 键帧 TRS 为引擎空间（Y-up 左手系）局部变换，AssetTool anim2clip 已做右手→左手翻转，
//     此处不做坐标系转换。
//   - 键帧时间轴允许非均匀，插值由 BoneAnimation::Interpolate 处理（线性 + 四元数 slerp）。
//
// 纯 CPU 函数，线程安全，可在任意线程调用（后台线程解析，主线程注册）。
// ========================================================================
bool ParseAnimFile(const std::string &animPath, AnimationClip &outClip,
                   const std::vector<std::string> &boneNames);

} // namespace DX12Engine::Resource
