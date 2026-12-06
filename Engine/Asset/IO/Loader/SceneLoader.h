#pragma once
#include "Asset/Definitions/SceneDescription.h"
#include <filesystem>
#include <nlohmann/json.hpp>

namespace DX12Engine::Resource {

// ========================================================================
// SceneLoader — 场景文件加载器
//
// 开发版：读取原始 JSON 场景文件 → SceneDescription
// 发布版：接口不变，从打包数据构造 nlohmann::json → SceneDescription
// ========================================================================

class SceneLoader {
public:
    static SceneDescription LoadFromFile(const std::filesystem::path &path);
    // 2026-12-06：`LoadFromFileBinary`（二进制 .scene）已删除 —— 二进制格式退役，加载唯一入口是 JSON

    static SceneDescription LoadFromJSON(const nlohmann::json &root);

    static nlohmann::ordered_json SaveToJSON(const SceneDescription &desc);
    static bool SaveToFile(const SceneDescription &desc, const std::filesystem::path &path);

private:
    static EntityDesc ParseEntity(const nlohmann::json &j);
    static TransformDesc ParseTransform(const nlohmann::json &j);
    static MeshDesc ParseMesh(const nlohmann::json &j);
    static TerrainDesc ParseTerrain(const nlohmann::json &j);
    static BillboardDesc ParseBillboard(const nlohmann::json &j);
    static LightDesc ParseLight(const nlohmann::json &j);
    static CameraDesc ParseCamera(const nlohmann::json &j);
    static SkinnedDesc ParseSkinned(const nlohmann::json &j);
    static ReflectionProbeDesc ParseReflectionProbe(const nlohmann::json &j);
    static WaterDesc ParseWater(const nlohmann::json &j);
};

} // namespace DX12Engine::Resource
