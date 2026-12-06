#pragma once

#include "Resource/Skeleton/SkeletonData.h"
#include <string>

namespace DX12Engine::Resource {

// ========================================================================
// SkeletonLoader — 解析 .bone 骨架资产（JSON）为 SkeletonData
//
// 格式见 Docs/architecture/assets/CharacterAsset.md §二 与 Schemas/skeleton.schema.json：
//   v1: { "version": 1, "bones": [ { "index", "name", "parent", "position", "rotation", "scale" }, … ] }
//   v2: v1 + "sockets": [ { "name", "bone", "position", "rotation", "scale" }, … ]
//
// 语义约定：
//   - TRS 为引擎空间（Y-up）的 rest pose 局部变换；坐标系修正（Z-up→Y-up）由 AssetTool
//     导出时完成，此处不做转换。
//   - BoneOffsets = inverse(rest pose 世界矩阵)，与 M3D 的偏移矩阵语义一致。
//   - 兼容：正式字段 `parent`，同时接受历史字段 `parentIndex`（hod 预览产物）；
//     `version` 缺省视为 1，`sockets` 缺省为空。
//
// 纯 CPU 函数，线程安全，可在任意线程调用（后台线程解析，主线程注册）。
// 失败原因走 error 出参，不塞进数据模型。
// ========================================================================
bool ParseSkeletonFile(const std::string &skeletonPath, SkeletonData &outData, std::string &error);

/// 路径感知版本：资产层内做 Vfs 解析（虚拟绝对 / 物理绝对都接受），产出**值**。
///   2026-12-06 起「路径 + IO」只在资产层：Manager 只负责 `RegisterSkeleton`；
///   原 `SkeletonManager::LoadFromJSON` 退役。
bool LoadSkeletonFile(const std::string &skeletonPath, SkeletonData &outData, std::string &error);

} // namespace DX12Engine::Resource
