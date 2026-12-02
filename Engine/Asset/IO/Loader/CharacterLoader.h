#pragma once

#include "Asset/Definitions/AssetType.h"
#include "Resource/Character/CharacterData.h"
#include <string>
#include <utility>
#include <vector>

namespace DX12Engine::Resource {

// ========================================================================
// CharacterLoader — 解析 .character 角色复合资产（JSON）
//
// 格式（CharacterAsset.md §六）：
//   { "version": 1,
//     "mesh": "path.dxmesh", "skeleton": "path.bone",
//     "materials": ["mat_a.material", ...],
//     "clips": { "idle": "anim_idle.anim", ... }, "defaultClip": "idle" }
//
// 职责：
//   1. 解析 JSON → 提取依赖清单（mesh/skeleton/materials/clips 的路径 + AssetType）
//   2. 依赖全部就绪后，由调用方（AssetManager::Load Character 分支）填充
//      CharacterData 的 Handle（本 Loader 不直接加载原子资产）
//
// 纯 CPU 函数，线程安全。
// ========================================================================

/// 依赖条目：路径 + 类型（用于 AssetManager 递归加载）
struct CharacterDependency {
    std::string path;
    AssetType type = AssetType::Mesh;
    /// 材质槽索引（type == Material 时，0-based 对应 SubMesh 槽位）
    int materialSlot = -1;
};

/// .character 解析结果
struct CharacterParseResult {
    bool valid = false;
    std::string error;

    // 依赖清单（mesh 在前，skeleton，materials[]，clips 在最后）
    std::vector<CharacterDependency> dependencies;

    // 剪辑名列表（与 dependencies 中 clips 顺序一致，用于回填查表）
    std::vector<std::string> clipNames;
    std::string defaultClip;
};

/// 解析 .character JSON → 依赖清单（纯 CPU，线程安全）
bool ParseCharacterFile(const std::string &charPath, CharacterParseResult &out);

} // namespace DX12Engine::Resource
