#pragma once

#include "Asset/Definitions/CharacterDescription.h"
#include <string>

namespace DX12Engine::Resource {

// ========================================================================
// CharacterLoader — 解析 .character（角色配方，v4）为 CharacterDescription
//
// 职责（复合资产 loader）：
//   解析本文件 → 调用其它 loader / 值解析函数把引用**展开内联**：
//     · .bone  → ParseSkeletonFile            → CharacterDescription::skeleton
//     · .mat   → 本文件的材质值解析            → CharacterDescription::materials[i].desc
//     · .anim  → ParseAnimationFile(+骨骼名)   → CharacterDescription::clips[i].clip
//     · .dxmesh 保持路径（GPU 二进制，只能经 AssetManager 异步上传成句柄）
//
// 因此输出的描述是**自描述、无悬空引用**的：编排器拿到的材质/骨架/剪辑都已是值，
// 不需要再解析任何文本资产（规则 #35：展开内联发生在 loader，加载任务只处理原子资产）。
//
// 约束：
//   - 纯 CPU：不创建 GPU 资源、不注册任何句柄、不提交 LoadTask（规则 #35 E1/E5）。
//   - 线程安全：可在后台线程调用；输出为值语义，可跨线程拷贝。
//   - 所有路径（本文件内部引用 + 展开文件内部引用）统一归一化为虚拟绝对路径。
//   - 失败即整份失败（规则 E6），error 带引用链信息。
//
// 格式规范：Docs/architecture/assets/CharacterAsset.md §三
// Schema：Schemas/character.schema.json（version = 4）
// ========================================================================
bool ParseCharacterFile(const std::string &charPath, CharacterDescription &out, std::string &error);

} // namespace DX12Engine::Resource
