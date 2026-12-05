#pragma once

#include "Asset/IO/Loader/SceneDescription.h" // Skybox/Environment/Dependencies/Material/EntityDesc/Light/Fog/Weather/Hdr/Block/WorldConfig
#include "Renderer/Material/MaterialHandle.h"
#include "Resource/Core/GpuHandlePool.h" // GpuResourceHandle
#include "Resource/Struct/GeometryHandle.h"
#include <DirectXMath.h>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

// ========================================================================
// EditorSnapshot — 场景会话的 per-Tab 状态快照（P1，2026-12-04）
//
// 由来：原先是 `SceneEditor` 的**嵌套结构** `SceneEditor::SceneSnapshot`。场景本身也是会话
//   （用户定案："场景难道本身不属于会话吗"），而会话内容要能持有它，所以提取为公共类型。
//
// 三条不变式（P1 只搬结构，不改语义）：
//   1. **字段与磁盘格式一字不改** —— `SaveTo/LoadFrom` 的输出与旧实现逐字节等价，
//      已有 `Content/Cache/Editor/` 下的快照文件可直接读取；
//   2. `SceneEditor` 内保留 `using SceneSnapshot = EditorSnapshot;` 别名 → 调用点零改动；
//   3. 运行期字段（GPU 句柄）仅内存，跨会话需重新加载（与原注释一致）。
//
// 设计原则（沿用原注释）：
//   - 可序列化字段可写入磁盘缓存，跨会话恢复；
//   - 运行时字段（GPU 句柄）仅存于内存；
//   - Tab 切换时整体切换此结构体，不逐个字段手动同步。
// ========================================================================
struct EditorSnapshot {
    // ===== 可序列化字段（可写入磁盘缓存） =====
    DX12Engine::Resource::SkyboxDesc skybox;
    DX12Engine::Resource::EnvironmentDesc environment;
    DX12Engine::Resource::SceneDependencies dependencies;                          // 原始资产依赖 (key→path)
    std::unordered_map<std::string, DX12Engine::Resource::MaterialDesc> materials; // 原始材质定义
    std::string baseURL; // baseURL（用于 ExportToDescription）
    // 块划分配置（UE World Partition 模式：加载时推导/JSON 显式配置，保存时固化）
    std::optional<DX12Engine::Resource::BlockConfigDesc> blockConfig;
    // 空间索引世界范围（OctreeSystem：加载时推导/JSON 显式配置，保存时固化）
    std::optional<DX12Engine::Resource::WorldConfigDesc> worldConfig;
    std::vector<DX12Engine::Resource::EntityDesc> entityDescs;

    // 场景光源列表（per-tab 隔离，ApplyTabState 时 Clear→Rebuild）
    std::vector<DX12Engine::Resource::LightDesc> lightDescs;

    // 场景级环境参数（per-tab 隔离）：fog/weather 对应 sceneEnvironment.fog/weather，
    //   hdr 对应 sceneEnvironment.hdr。缺失会"切 Tab 不恢复、保存时把别的 Tab 的值写进本场景"。
    DX12Engine::Resource::FogDesc fog;
    DX12Engine::Resource::WeatherDesc weather;
    DX12Engine::Resource::HdrDesc hdr;

    // 相机状态
    DirectX::XMFLOAT3 cameraPosition = {0, 0, 0};
    DirectX::XMFLOAT3 cameraForward = {0, 0, 1};

    // 层级展开状态（entityId → parentId）
    std::unordered_map<std::string, std::string> parentMap;

    // 选中实体 persistentId
    uint64_t selectedEntity = 0;

    // ===== 运行时字段（仅内存，不可序列化） =====
    std::unordered_map<std::string, DX12Engine::Resource::GeometryHandle> geoMap;
    std::unordered_map<std::string, DX12Engine::Resource::MaterialHandle> matMap;
    DX12Engine::Resource::GpuResourceHandle skyboxTextureHandle;
    DX12Engine::Resource::GeometryHandle skyboxGeometryHandle;
    std::vector<uint64_t> entities;

    // ===== 序列化能力（磁盘格式与 P1 之前完全一致） =====
    /// 写入磁盘缓存（仅序列化可序列化字段）
    bool SaveTo(const std::filesystem::path &path) const;

    /// 从磁盘缓存读取（仅恢复可序列化字段）
    bool LoadFrom(const std::filesystem::path &path);

    // ===== 辅助方法 =====
    bool HasSkybox() const { return !skybox.texture.empty(); }
    bool HasEnvironment() const { return !environment.ambientLight.empty(); }
    bool HasCamera() const { return cameraPosition.x != 0 || cameraPosition.y != 0 || cameraPosition.z != 0; }
};
