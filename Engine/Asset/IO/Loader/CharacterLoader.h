#pragma once

#include "Asset/Definitions/AssetType.h"
#include "Asset/Definitions/Material/MaterialDesc.h"
#include "Resource/Character/CharacterData.h"
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace DX12Engine::Resource {

/// 依赖条目：路径 + 类型（用于 AssetManager 递归加载）
struct CharacterDependency {
    std::string path;
    AssetType type = AssetType::Mesh;
    /// 材质槽索引（type == Material 时，0-based 对应 SubMesh 槽位）
    int materialSlot = -1;
    /// type == Material 且来自 `.character` 内联定义时：`path` 为空、参数在此
    /// （与 City 同口径：`mesh.materials` 列键，`materials` 里给内联定义 → 无需 .mat 文件 IO）
    std::shared_ptr<MaterialDesc> inlineMaterial;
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

    // 网格阴影标记（City 口径：mesh 对象上声明，缺省都开）
    bool receivesShadow = true;
    bool castsShadow = true;
};

/// 解析 .character JSON → 依赖清单（纯 CPU，线程安全）
bool ParseCharacterFile(const std::string &charPath, CharacterParseResult &out);

} // namespace DX12Engine::Resource
