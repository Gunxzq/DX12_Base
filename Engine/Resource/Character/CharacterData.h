#pragma once

#include "Renderer/Material/MaterialHandle.h"
#include "Resource/Struct/CharacterHandle.h"
#include "Resource/Struct/ClipHandle.h"
#include "Resource/Struct/GeometryHandle.h"
#include "Resource/Struct/SkeletonHandle.h"
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Resource {

// ============================================================================
// CharacterData — 角色复合资产（.character）运行时数据
//
// 按 Docs/architecture/assets/CharacterAsset.md §六：
//   mesh / skeleton / materials[]（材质槽，与 SubMesh 一一对应）/ clips 查表 / defaultClip
//
// 注意：只持有原子资产的 Handle（不持有 GPU 数据），复合资产不直接管理资源。
// ============================================================================
struct CharacterData {
    // ── 基础引用 ──
    GeometryHandle mesh;                   // .dxmesh（含 SubMesh 表）
    SkeletonHandle skeleton;               // .bone（骨骼树 + rest pose）
    std::vector<MaterialHandle> materials; // 材质槽：长度 = SubMesh 数（与 mesh.materials[] 对应）

    // ── 动画剪辑查表（名字 → ClipHandle） ──
    std::unordered_map<std::string, ClipHandle> clips;
    std::string defaultClip; // 加载后默认播放的剪辑名（clips 键）

    bool IsValid() const { return mesh.IsValid() && skeleton.IsValid(); }
};

} // namespace DX12Engine::Resource
