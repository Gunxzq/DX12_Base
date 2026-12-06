#pragma once
#include "Asset/Definitions/Material/MaterialDesc.h"
#include "SerializationTypes.h"
#include <DirectXMath.h>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Resource {

struct SceneDependencies {
    std::unordered_map<std::string, std::string> meshes;
    std::unordered_map<std::string, std::string> textures;
    std::unordered_map<std::string, std::string> terrains;
};

inline void from_json(const nlohmann::json &j, SceneDependencies &d) {
    if (j.contains("meshes"))
        j.at("meshes").get_to(d.meshes);
    if (j.contains("textures"))
        j.at("textures").get_to(d.textures);
    if (j.contains("terrains"))
        j.at("terrains").get_to(d.terrains);
}

inline void to_json(nlohmann::json &j, const SceneDependencies &d) {
    j = nlohmann::json::object();
    if (!d.meshes.empty())
        j["meshes"] = d.meshes;
    if (!d.textures.empty())
        j["textures"] = d.textures;
    if (!d.terrains.empty())
        j["terrains"] = d.terrains;
}

struct WaterBlockDesc {
    std::vector<float> min;    // [minX, minZ]——世界四边形角点
    std::vector<float> max;    // [maxX, maxZ]
    std::vector<float> world;  // 位置 [posX, posY, posZ] + 缩放 [scaleX, scaleY, scaleZ]
    std::vector<float> tiling; // [tilingX, tilingZ]——纹理平铺（每 30 单位重复）
};

// ========================================================================
// PrecomputedStaticData — 静态实体烘焙数据（save 时全量重算写入 JSON）
//
// 语义：静态实体（StaticComponent）的基准上传数据，按 persistentId 索引。
//       加载时一次消费 → 上传 GpuResourceManager 长期缓冲（每帧零重算零重传）。
//       运行时资源三来源之一（另：ECS 组件、RenderSlotCache）。
// 见 Docs/architecture/rendering/StaticEntityPersistentBuffer.md
// ========================================================================
struct PrecomputedInstance {
    std::string persistentId;             // 实体 persistentId（fnv1a hex，关联 key）
    std::vector<float> world;             // 16 floats（行主序）
    std::vector<float> worldInvTranspose; // 16 floats（仅 nonUniformScale=true 时存储）
};

struct PrecomputedStaticData {
    bool nonUniformScale = false;               // 场景是否含非均匀缩放（save 时给定标记）
    std::vector<PrecomputedInstance> instances; // 静态实体矩阵烘焙（persistentId 索引）
    // staticWorldBounds：世界 AABB（剔除/八叉树直接消费），可按需扩展
};

// ========================================================================
// BlockConfigDesc — 块划分配置（2026-08-06，UE World Partition 模式，`CullingBlueprint.md` §4.1）
//
// 语义：场景级块划分参数（blockConfig，scene.json 顶层可选节）。
//       全字段 0 = 未配置（推导模式）——加载时按地图范围自动推导
//       cellSize = clamp(mapExtent / blocksPerAxis)，blocksPerAxis 默认 4，
//       上下限兜底小图/大图。缺省不写文件，保存时由 ExportToDescription 固化。
// 关联：08_MapScenePipeline.md §8.7、CullingBlueprint.md §4.1/§五 阶段 0
// ========================================================================
struct BlockConfigDesc {
    float cellSize = 0.0f;    // 块边长（0 = 未配置 → 加载推导）
    int blocksPerAxis = 0;    // 每轴目标块数（0 = 用默认 4）
    float minCellSize = 0.0f; // 推导下限（0 = 用默认 100）
    float maxCellSize = 0.0f; // 推导上限（0 = 用默认 1000）

    bool IsConfigured() const { return cellSize > 0.0f; }
};

inline void from_json(const nlohmann::json &j, BlockConfigDesc &b) {
    if (j.contains("cellSize") && j["cellSize"].is_number())
        b.cellSize = j["cellSize"].get<float>();
    if (j.contains("blocksPerAxis") && j["blocksPerAxis"].is_number_integer())
        b.blocksPerAxis = j["blocksPerAxis"].get<int>();
    if (j.contains("minCellSize") && j["minCellSize"].is_number())
        b.minCellSize = j["minCellSize"].get<float>();
    if (j.contains("maxCellSize") && j["maxCellSize"].is_number())
        b.maxCellSize = j["maxCellSize"].get<float>();
}

inline void to_json(nlohmann::json &j, const BlockConfigDesc &b) {
    j = nlohmann::json::object();
    if (b.cellSize > 0.0f)
        j["cellSize"] = b.cellSize;
    if (b.blocksPerAxis > 0)
        j["blocksPerAxis"] = b.blocksPerAxis;
    if (b.minCellSize > 0.0f)
        j["minCellSize"] = b.minCellSize;
    if (b.maxCellSize > 0.0f)
        j["maxCellSize"] = b.maxCellSize;
}

// ========================================================================
// WorldConfigDesc — Octree 空间索引世界范围配置（worldConfig，scene.json 顶层可选节）
// ========================================================================
// 语义：空间索引（OctreeSystem）的世界范围参数。全字段 0 = 未配置（推导模式）——
//       加载时按实体 worldBounds 全范围推导 worldSize = max(spanX,spanY,spanZ) * 1.2
//       + 包围盒中心（与 OctreeSystem::Build 阶段 1 同款；缺失也永不越界）。
//       缺省不写文件，保存时由 ExportToDescription 固化。
// 背景：Editor.cpp 曾硬编码 Initialize({0,0,0}, 3000)，worldSize 小于 City 场景范围
//       → 逐实体 AddEntity 触发动态扩容 O(N²) 卡死（2026-08-09 阻塞；worldSize 与地图
//       脱钩是根因之一）。对齐大型引擎：UE World Partition 网格尺寸可配置 / Unity 场景边界。
// 关联：S1_SpatialCulling.md §7.5、CullingBlueprint.md §4.1
// ========================================================================
struct WorldConfigDesc {
    float worldSize = 0.0f;               // 空间索引世界范围（0 = 未配置 → 加载推导）
    float center[3] = {0.0f, 0.0f, 0.0f}; // 世界中心（可选；全 0 = 按实体分布推导）

    bool IsConfigured() const { return worldSize > 0.0f; }
};

inline void from_json(const nlohmann::json &j, WorldConfigDesc &w) {
    if (j.contains("worldSize") && j["worldSize"].is_number())
        w.worldSize = j["worldSize"].get<float>();
    if (j.contains("center") && j["center"].is_array() && j["center"].size() >= 3) {
        w.center[0] = j["center"][0].get<float>();
        w.center[1] = j["center"][1].get<float>();
        w.center[2] = j["center"][2].get<float>();
    }
}

inline void to_json(nlohmann::json &j, const WorldConfigDesc &w) {
    j = nlohmann::json::object();
    if (w.worldSize > 0.0f)
        j["worldSize"] = w.worldSize;
    if (w.center[0] != 0.0f || w.center[1] != 0.0f || w.center[2] != 0.0f)
        j["center"] = {w.center[0], w.center[1], w.center[2]};
}

// ========================================================================
// SceneEnvironment — 场景环境块（JSON 层，对应 scene.json 的 `sceneEnvironment`）
//
// 语义：场景文件里**不进入 ECS Registry** 的全局环境参数。
//   布局**扁平**：环境光 ambientLight 直接位于块内（不再包一层 ambient 对象），
//   与编排器侧运行时重组的 `World::WorldEnvironmentData`（ConstructData.h）字段排列一致：
//   ambientLight / skybox / fog / weather / hdr / autoExposure / bloom。
//   但两者是**不同的类型**——一个对应 JSON 文件内容，一个是加载后重新组装、给编排器
//   使用的运行时数据（还带 GPU 句柄），互不复用、不存在包含关系。
//   叶子类型（SkyboxDesc / FogDesc / WeatherDesc / HdrDesc / AutoExposureDesc / BloomDesc）
//   共用 EnvironmentDescs.h 的定义，本结构只负责"块"的组合与互转。
//   **自动曝光与泛光是独立效果**（各自着色器、各自管理器），与 `hdr`（色调映射/曝光，必开）
//   平级，不嵌在 HdrDesc 里。
//   场景级 entityMotionPolicy / precomputed **不在本块内**，它们挂 SceneDescription。
// 容错（规则 31）：整块/子块缺失一律保留默认值，不抛异常。
// ========================================================================
struct SceneEnvironment {
    std::vector<float> ambientLight = {0.25f, 0.25f, 0.35f, 1.0f}; // 环境光 [r, g, b, a]
    std::optional<SkyboxDesc> skybox;                              // 天空盒（缺省 = 无天空盒）
    FogDesc fog;                                                   // 雾（缺省 = FogDesc 默认值）
    WeatherDesc weather;                                           // 天气（缺省 = WeatherDesc 默认值）
    HdrDesc hdr;                                                   // 色调映射 / 曝光（必开）
    AutoExposureDesc autoExposure;                                 // 自动曝光（独立效果）
    BloomDesc bloom;                                               // 泛光（独立效果）

    // ── 提供掩码（2026-12-06）──
    //   语义：**只有文件里真的出现了该块，才算"已提供"**；未提供的块不得下发到管理器。
    //   为什么必须分开：`from_json` 缺省保留的是"引擎默认值"（合法数值），而
    //   `MergeEnvironment` / 各 `*Manager::SetParams` 只用哨兵（density<0 / wetness<0 …）
    //   判"未提供" → 默认值被误当成显式覆盖（踩坑：场景文件没有 fog/weather，
    //   运行时却出现贴地雾与湿地积水）。
    //   与 `skybox` 的可选性同源（那里用 `std::optional` 表达），这里字段多、用显式位更可读。
    //   作用点：`SceneTaskOrchestrator` Step 3（只填已提供块）+ `to_json`（只写已提供块）。
    bool ambientProvided = false;
    bool fogProvided = false;
    bool weatherProvided = false;
    bool hdrProvided = false;
    bool autoExposureProvided = false;
    bool bloomProvided = false;

    bool HasSkybox() const { return skybox.has_value() && !skybox->texture.empty(); }
    bool HasAmbient() const { return !ambientLight.empty(); }
};

inline void from_json(const nlohmann::json &j, SceneEnvironment &e) {
    // 每块**出现**时才置 provided 位（规则 31：缺省保留默认值，但"默认值"≠"已提供"）
    if (j.contains("ambientLight") && j["ambientLight"].is_array()) {
        e.ambientLight = j["ambientLight"].get<std::vector<float>>();
        e.ambientProvided = true;
    }
    if (j.contains("skybox") && j["skybox"].is_object())
        e.skybox = j["skybox"].get<SkyboxDesc>();
    if (j.contains("fog") && j["fog"].is_object()) {
        e.fog = j["fog"].get<FogDesc>();
        e.fogProvided = true;
    }
    if (j.contains("weather") && j["weather"].is_object()) {
        e.weather = j["weather"].get<WeatherDesc>();
        e.weatherProvided = true;
    }
    if (j.contains("hdr") && j["hdr"].is_object()) {
        e.hdr = j["hdr"].get<HdrDesc>();
        e.hdrProvided = true;
    }
    if (j.contains("autoExposure") && j["autoExposure"].is_object()) {
        e.autoExposure = j["autoExposure"].get<AutoExposureDesc>();
        e.autoExposureProvided = true;
    }
    if (j.contains("bloom") && j["bloom"].is_object()) {
        e.bloom = j["bloom"].get<BloomDesc>();
        e.bloomProvided = true;
    }
}

inline void to_json(nlohmann::json &j, const SceneEnvironment &e) {
    j = nlohmann::json::object();
    // 只写**已提供**的块（2026-12-06 用户定案）：否则保存一次就把引擎默认值固化成
    //   "显式提供"，掩码形同虚设（下次打开会把默认雾/湿度当成文件配置下发）。
    if (e.ambientProvided)
        j["ambientLight"] = e.ambientLight;
    if (e.skybox)
        j["skybox"] = *e.skybox;
    if (e.fogProvided)
        j["fog"] = e.fog;
    if (e.weatherProvided)
        j["weather"] = e.weather;
    if (e.hdrProvided)
        j["hdr"] = e.hdr;
    if (e.autoExposureProvided)
        j["autoExposure"] = e.autoExposure;
    if (e.bloomProvided)
        j["bloom"] = e.bloom;
}

// ========================================================================
// 顶层场景描述（对应 scene.json 顶层，见 Schemas/scene.schema.json）
//
// 数据主权：顶层 `version` / `baseURL` / `hash` 由 `metadata` 承载（本结构不再有独立
//   字段），三者在 JSON 里仍是**顶层键**——由 to_json 从 metadata 取出写到顶层。
//   场景级 `entityMotionPolicy` / `precomputed` 仍挂在**本结构**上（顶层键）；
//   环境类参数（ambientLight / skybox / fog / weather / hdr）在 `sceneEnvironment` 块内。
//   注：二进制 `.scene` 格式已退役（`SceneLoader::LoadFromFileBinary` 2026-12-06 删除），场景加载唯一入口是 JSON。
// ========================================================================
struct SceneDescription {

    Metadata metadata; // version / baseURL / hash / name / description

    std::string entityMotionPolicy = "static";

    // 静态实体烘焙数据（save 时重算；无则运行时逐实体计算兜底，向后兼容）
    std::optional<PrecomputedStaticData> precomputed;

    // 环境块（扁平：ambientLight / skybox / fog / weather / hdr）
    SceneEnvironment sceneEnvironment;

    SceneDependencies dependencies;
    std::unordered_map<std::string, Resource::MaterialDesc> materials;
    std::vector<EntityDesc> entities;
    std::vector<WaterBlockDesc> waterBlocks; // 水块（二进制格式专属；不参与 JSON 互转）
    // 块划分配置（可选；缺失 = 推导模式，加载时按地图范围自动推导；保存时固化，见 §0c/0d）
    std::optional<BlockConfigDesc> blockConfig;
    // 空间索引世界范围配置（可选；缺失 = 推导模式，加载时按实体 worldBounds 推导；保存时固化）
    std::optional<WorldConfigDesc> worldConfig;
};

inline void to_json(nlohmann::json &j, const SceneDescription &d) {
    j = nlohmann::json::object();
    // 顶层 version / baseURL / hash：数据主权在 metadata（写出的键仍是顶层，与 Schema 一致）
    j["version"] = d.metadata.version;
    if (!d.metadata.name.empty() || !d.metadata.description.empty()) {
        // metadata 块只承载 name / description——version / baseURL / hash 归顶层，同一个值不写两处
        nlohmann::json meta = nlohmann::json::object();
        if (!d.metadata.name.empty())
            meta["name"] = d.metadata.name;
        if (!d.metadata.description.empty())
            meta["description"] = d.metadata.description;
        j["metadata"] = std::move(meta);
    }
    if (!d.metadata.baseURL.empty())
        j["baseURL"] = d.metadata.baseURL;
    // 场景级动静策略 + 静态烘焙数据（顶层键；保存时由 ExportToDescription 固化）
    if (!d.entityMotionPolicy.empty())
        j["entityMotionPolicy"] = d.entityMotionPolicy;
    if (d.precomputed) {
        nlohmann::json jp = nlohmann::json::object();
        jp["nonUniformScale"] = d.precomputed->nonUniformScale;
        jp["instances"] = nlohmann::json::array();
        for (const auto &pi : d.precomputed->instances) {
            nlohmann::json jpi = nlohmann::json::object();
            jpi["persistentId"] = pi.persistentId;
            jpi["world"] = pi.world;
            if (!pi.worldInvTranspose.empty())
                jpi["worldInvTranspose"] = pi.worldInvTranspose;
            jp["instances"].push_back(std::move(jpi));
        }
        j["precomputed"] = std::move(jp);
    }
    if (d.blockConfig)
        j["blockConfig"] = *d.blockConfig;
    if (d.worldConfig)
        j["worldConfig"] = *d.worldConfig;
    j["sceneEnvironment"] = d.sceneEnvironment;
    if (!d.dependencies.meshes.empty() || !d.dependencies.textures.empty() || !d.dependencies.terrains.empty())
        j["dependencies"] = d.dependencies;
    if (!d.materials.empty())
        j["materials"] = d.materials;
    j["entities"] = d.entities;
    if (!d.metadata.hash.empty())
        j["hash"] = d.metadata.hash;
}

} // namespace DX12Engine::Resource