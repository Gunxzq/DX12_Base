#pragma once

// ========================================================================
// SceneSessionData — 场景会话的状态载体（**分层，不落盘**）
//
//   取代旧的 `EditorSnapshot`（2026-12-06 清理）：
//     · **删掉磁盘缓存**（`SaveTo/LoadFrom` / `Content/Cache/Editor/*.snapshot.json`）：序列化只走资产层
//       （`SceneLoader::SaveToJSON` / 产物 ↔ `SceneDescription` 双向），编辑器不再维护第二套格式；
//     · **删掉与产物重复的数据字段**（`entityDescs` / `blockConfig` / `worldConfig`）→ 统一从 `data` 取；
//     · **删掉环境字段**（`skybox` / `environment` / `fog` / `weather` / `hdr` / 两个天空盒句柄）→
//       归 `EditorSession::environment`（`WorldEnvironmentData`，唯一的运行期真相）；
//     · **删掉 `lightDescs`**：光源从 `data.entities[].components.light` 派生，不再另存副本。
//
//   保留的只有三类：
//     ① 文档数据：`data`（产物 `SceneConstructData`，含 entities / blockConfig / worldConfig / …）
//     ② 资产上下文：`dependencies` / `materials` / `baseURL`（导出 `.scene` 用，产物不承载）
//     ③ 视图状态 + 运行时句柄：相机 / 选中 / 展开 / geoMap / matMap / entities
//
//   分层与存放策略见 `Docs/architecture/editor/EditorSnapshotAndViewState.md`。
// ========================================================================

#include "Asset/Definitions/SceneDescription.h" // SceneDependencies / MaterialDesc
#include "Resource/Struct/MaterialHandle.h"
#include "Renderer/World/Construct/ConstructData.h" // Construct::SceneConstructData
#include "Resource/Struct/GeometryHandle.h"
#include <DirectXMath.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace EditorDocs {

struct SceneSessionData {
    // ── ① 文档数据（唯一真相 = 编排器产物）──
    DX12Engine::Construct::SceneConstructData data;

    // ── ② 资产上下文（导出 `.scene` 用；产物按 C3 口径不承载）──
    DX12Engine::Resource::SceneDependencies dependencies;
    std::unordered_map<std::string, DX12Engine::Resource::MaterialDesc> materials;
    std::string baseURL = "Content";

    // ── ③ 视图状态（内存，不落盘；多层视口时扩成 map<viewId, ViewState>）──
    DirectX::XMFLOAT3 cameraPosition = {0.0f, 0.0f, 0.0f};
    DirectX::XMFLOAT3 cameraForward = {0.0f, 0.0f, 1.0f};
    uint64_t selectedEntity = 0;

    // ── ③ 运行时句柄（仅内存；跨会话失效，需重新解析）──
    std::unordered_map<std::string, DX12Engine::Resource::GeometryHandle> geoMap;
    std::unordered_map<std::string, DX12Engine::Resource::MaterialHandle> matMap;
    std::vector<uint64_t> entities;

    // ── 派生标记：环境归会话，这里只留"有没有"的判定位，避免跨层回查 session ──
    bool hasSkybox = false;
    bool hasEnvironment = false;

    bool HasSkybox() const { return hasSkybox; }
    bool HasEnvironment() const { return hasEnvironment; }
    /// 视图状态是否有有效相机（全零视为"未设置"，回退默认视角）
    bool HasCamera() const { return cameraPosition.x != 0.0f || cameraPosition.y != 0.0f || cameraPosition.z != 0.0f; }
};

/// 过渡期别名：调用点（`SceneSnapshot`）保持零改动，迁移完成后删除
using SceneSnapshot = SceneSessionData;

} // namespace EditorDocs
