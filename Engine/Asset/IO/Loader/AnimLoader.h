#pragma once

#include "Resource/Skeleton/SkeletonData.h"
#include <string>
#include <vector>

namespace DX12Engine::Resource {

// ========================================================================
// AnimLoader — 解析 .anim 动画剪辑资产（JSON）为 AnimationClip
//
// 格式见 Docs/architecture/animation/AnimationAsset.md 与 Schemas/animation.schema.json：
//   { "version": 1, "name", "duration", "fps", "loop",
//     "channels": [ { "bone", "keyframes": [ { "t", "position", "rotation", "scale" } ] } ] }
//
// 语义约定：
//   - 通道 `bone` 名是命名约定字符串，加载时与骨架的 BoneNames 匹配（一次性建表，
//     顺序无关，比序号对齐更鲁棒）；未匹配的通道丢弃。
//   - 输出 AnimationClip.BoneAnimations 按骨骼索引对齐（长度 = boneNames.size()）。
//   - 键帧 TRS 为引擎空间（Y-up 左手系）局部变换，坐标系翻转由 AssetTool 完成，此处不转换。
//   - 键帧时间轴允许非均匀，插值由 BoneAnimation::Interpolate 处理（线性 + 四元数 slerp）。
//
// 本函数是**纯 CPU 值解析**：可被复合资产 loader（如 CharacterLoader）直接调用来内联展开
// 引用文件，也不产生任何加载任务、不注册句柄（规则 #35 E5）。
// 失败原因走 error 出参，不塞进数据模型。
// ========================================================================
bool ParseAnimationFile(const std::string &animPath, AnimationClip &outClip,
                        const std::vector<std::string> &boneNames, std::string &error);

/// 路径感知版本：资产层内做 Vfs 解析（虚拟绝对 / 物理绝对都接受），产出**值**。
///   2026-12-06 起「路径 + IO」只在资产层：Manager 只负责 `RegisterClip`；
///   原 `AnimationManager::LoadFromJSON` 退役。
bool LoadAnimationFile(const std::string &animPath, const std::vector<std::string> &boneNames,
                       AnimationClip &outClip, std::string &error);

} // namespace DX12Engine::Resource
