#pragma once

// ============================================================================
// CharacterDescription — **角色自己的描述**（2026-12-05）
//
// 用户定案：`SceneDescription` 是**场景的**（含天空盒 / 水系 / 雾 / 天气 / HDR / 块划分 /
//   worldConfig / terrains / baseURL 等场景专属段），角色不借用它；编排器**不允许内部转换**
//   （不许 `CharacterParseResult --Compose--> SceneDescription`）。所以角色有自己这一份。
//
// 依据 —— 真实 `.character` 的结构（`Content/Models/KD-03/KD-03.character`）：
//   {
//     "version": 2,
//     "mesh":      { geometry, materials[8], receivesShadow, castsShadow },
//     "skeleton":  "...bone",
//     "materials": { "kd-03_000": { shader, params{...} }, ... },   // 键 = mesh.materials 的槽名
//     "clips":     { "stand": "...anim", ... },
//     "defaultClip": "stand"
//   }
//   → 单网格 + **有序材质槽** + 单骨架 + 剪辑表 + 两个阴影标记。
//   这套结构与"通用实体模型"（`EntityDesc.mesh` / `EntityDesc.skinned`）一一对应，
//   材质更是解析器直接 `get<MaterialDesc>()`（`CharacterLoader.cpp:81`）——
//   因此**实体与材质复用 `EntityDesc` / `MaterialDesc`**（它们是资产模型，不是场景描述本体，
//   复用它们也是"角色与普通实体完全同构"定案的前提）。
//
// 角色**独有的部分**只有三样，就是本文件的主体：
//   · 依赖清单（网格 / 纹理 / 骨架 / 剪辑）—— 不用 `SceneDependencies`（那含 terrains 等场景项）
//   · 剪辑表（名字 → 路径，用于选起始剪辑）
//   · 环境 —— 只要环境光；雾 / 天气 / HDR / 天空盒 / 静态烘焙都属场景，角色写进去就是语义污染
// ============================================================================

#include "Asset/IO/Loader/SceneDescription.h" // EntityDesc / MaterialDesc（资产模型；**非**场景描述本体）
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Scene {

// ========================================================================
// 依赖清单（编排阶段的加载输入）
// ========================================================================

struct CharacterDependencies {
    /// 网格键 → 绝对路径（角色当前恒为一个 `"char_mesh"`；保持键表形式以便与句柄映射口径一致）
    std::unordered_map<std::string, std::string> meshes;

    /// 纹理键 → 绝对路径（材质槽按纹理键引用；`.character` 内联材质只有路径时才产生）
    std::unordered_map<std::string, std::string> textures;

    /// 骨架 `.bone` 绝对路径（空 = 无蒙皮）
    std::string skeletonPath;

    /// 剪辑 `.anim` 绝对路径（与 `clipNames` 同序；由 `clips{}` 的插入顺序决定）
    std::vector<std::string> clipPaths;

    /// 剪辑名（与 `clipPaths` 同序，用于 `startClip > defaultClip > 第一个` 的选择规则）
    std::vector<std::string> clipNames;
};

// ========================================================================
// 环境（角色只有环境光）
// ========================================================================

struct CharacterEnvironment {
    /// 环境光 RGBA；空 = 未配置（由 `EnsureDefaultAmbient` 兜底）
    std::vector<float> ambientLight;

    bool HasAmbient() const { return !ambientLight.empty(); }
};

/// 环境光兜底（与场景/预览同一口径 `{0.25, 0.25, 0.35, 1}`）：
///   任何角色构建路径在未配置环境时都应调用它 —— 不允许"角色没有环境"。
inline void EnsureDefaultAmbient(CharacterEnvironment &env) {
    if (!env.HasAmbient())
        env.ambientLight = {0.25f, 0.25f, 0.35f, 1.0f};
}

// ========================================================================
// 角色描述（合成产物 → 编排输入）
// ========================================================================

struct CharacterDescription {
    /// 角色名（`.character` 派生的实体名；空则用 "CharacterPreview"）
    std::string name;


    /// 实体（当前恒为 1 个；与场景实体同构 → 装配复用同一条路径）
    std::vector<Resource::EntityDesc> entities;

    /// 材质槽（键与 `mesh.materials` 同序；内联定义已搬成 `MaterialDesc`）
    std::unordered_map<std::string, Resource::MaterialDesc> materials;

    /// 依赖清单（网格 / 纹理 / 骨架 / 剪辑）
    CharacterDependencies dependencies;

    /// 构建环境（至少环境光）
    CharacterEnvironment environment;
};

} // namespace DX12Engine::Scene
