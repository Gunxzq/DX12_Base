#pragma once

#include "Resource/Skeleton/SkeletonData.h"
#include <string>

namespace DX12Engine::Resource {

// ========================================================================
// SkeletonLoader — 解析 .bone 骨架资产（JSON）为 SkeletonData
//
// 格式（CharacterAsset.md §四）：
//   { "version": 1, "bones": [ { "name", "parentIndex", "position", "rotation", "scale" }, ... ] }
//
// 语义约定：
//   - TRS 为引擎空间（Y-up）的 rest pose 局部变换，AssetTool 导出 .bone 时负责
//     Z-up → Y-up 修正（Body_d offset + 层级累乘 + Ry180°），此处不做坐标系转换。
//   - BoneOffsets 由 rest pose 世界矩阵求逆得到，与 M3D 的偏移矩阵语义一致。
//   - 兼容字段名：正式 .bone 用 parentIndex，hod.json 预览用 parent。
//
// 纯 CPU 函数，线程安全，可在任意线程调用（后台线程解析，主线程注册）。
// ========================================================================
bool ParseBoneFile(const std::string &bonePath, SkeletonData &outData);

} // namespace DX12Engine::Resource
