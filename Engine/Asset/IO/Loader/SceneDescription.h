#pragma once
#include "Asset/Definitions/Material/MaterialDesc.h"
#include <DirectXMath.h>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Resource {

// ========================================================================
// 场景描述结构体（对应 Schemas/scene.schema.json）
//
// 所有 from_json / to_json 均为手动实现：缺失的键保持默认值，不抛异常。
// to_json 只序列化非默认值字段，保持 JSON 简洁。
// ========================================================================

struct SceneMetadata {
    std::string name;
    std::string description;
};

inline void from_json(const nlohmann::json &j, SceneMetadata &m) {
    if (j.contains("name"))
        j.at("name").get_to(m.name);
    if (j.contains("description"))
        j.at("description").get_to(m.description);
}

inline void to_json(nlohmann::json &j, const SceneMetadata &m) {
    j = nlohmann::json::object();
    if (!m.name.empty())
        j["name"] = m.name;
    if (!m.description.empty())
        j["description"] = m.description;
}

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

// ========================================================================
// 组件描述
// ========================================================================

struct TransformDesc {
    std::vector<float> position = {0, 0, 0};
    std::vector<float> rotation = {0, 0, 0, 1}; // 四元数 [x, y, z, w]
    std::vector<float> scale = {1, 1, 1};
    // 剔除距离（世界空间基准；受缩放影响：有效距离 = cullDistance × maxScale，见 TransformComponent）
    float cullDistance = 0.0f; // 0 = 不限制
};

inline void from_json(const nlohmann::json &j, TransformDesc &t) {
    if (j.contains("position"))
        j.at("position").get_to(t.position);
    if (j.contains("rotation"))
        j.at("rotation").get_to(t.rotation);
    if (j.contains("scale"))
        j.at("scale").get_to(t.scale);
    if (j.contains("cullDistance") && j["cullDistance"].is_number())
        t.cullDistance = j["cullDistance"].get<float>();
}

inline void to_json(nlohmann::json &j, const TransformDesc &t) {
    j = nlohmann::json::object();
    j["position"] = t.position;
    j["rotation"] = t.rotation;
    j["scale"] = t.scale;
    if (t.cullDistance > 0.0f)
        j["cullDistance"] = t.cullDistance;
}

struct MeshDesc {
    std::string geometry;
    std::vector<std::string> materials;
    // 2026-11-02 回退：与 MeshComponent 一致改回默认 false。
    // 默认 true 时，未显式声明 castsShadow 的实体（含程序化几何路径组装出来的地面/水面）
    // 会被画进阴影图；投影必须由场景数据显式声明。
    bool receivesShadow = false; // 接收阴影（光照阶段采样阴影贴图）
    bool castsShadow = false;    // 投射阴影（进入阴影剔除 → 阴影贴图渲染；地形/树/山可关闭）
};

inline void from_json(const nlohmann::json &j, MeshDesc &m) {
    if (j.contains("geometry"))
        m.geometry = j["geometry"].get<std::string>();
    if (j.contains("materials") && j["materials"].is_array()) {
        m.materials = j["materials"].get<std::vector<std::string>>();
    }
    if (j.contains("receivesShadow"))
        m.receivesShadow = j["receivesShadow"].get<bool>();
    if (j.contains("castsShadow"))
        m.castsShadow = j["castsShadow"].get<bool>();
}

inline void to_json(nlohmann::json &j, const MeshDesc &m) {
    j = nlohmann::json::object();
    j["geometry"] = m.geometry;
    if (!m.materials.empty())
        j["materials"] = m.materials;
    if (!m.receivesShadow)
        j["receivesShadow"] = false;
    if (!m.castsShadow)
        j["castsShadow"] = false;
}

struct TerrainDesc {
    std::string heightmap;
    float heightScale = 20.0f;
    std::string albedo;
    std::string normal;
};

inline void from_json(const nlohmann::json &j, TerrainDesc &t) {
    if (j.contains("heightmap"))
        t.heightmap = j["heightmap"].get<std::string>();
    if (j.contains("heightScale"))
        t.heightScale = j["heightScale"].get<float>();
    if (j.contains("albedo"))
        t.albedo = j["albedo"].get<std::string>();
    if (j.contains("normal"))
        t.normal = j["normal"].get<std::string>();
}

inline void to_json(nlohmann::json &j, const TerrainDesc &t) {
    j = nlohmann::json::object();
    j["heightmap"] = t.heightmap;
    if (t.heightScale != 20.0f)
        j["heightScale"] = t.heightScale;
    if (!t.albedo.empty())
        j["albedo"] = t.albedo;
    if (!t.normal.empty())
        j["normal"] = t.normal;
}

struct BillboardDesc {
    std::string texture;
    float width = 0.0f;  ///< 世界宽度；<=0 → 由网格 localBounds × |scale| 推导
    float height = 0.0f; ///< 世界高度；<=0 → 推导
    std::string mode = "axisY";
    std::string material;
    // 距离剔除区间（世界单位）。植被常用"只画近处"：由数据声明，避免与网格路径的
    // transform.cullDistance 语义脱节（网格路径：有效距离 = cullDistance × maxScale）。
    float minDistance = 10.0f;
    float maxDistance = 500.0f;
};

inline void from_json(const nlohmann::json &j, BillboardDesc &b) {
    if (j.contains("texture"))
        b.texture = j["texture"].get<std::string>();
    if (j.contains("width"))
        b.width = j["width"].get<float>();
    if (j.contains("height"))
        b.height = j["height"].get<float>();
    if (j.contains("mode"))
        b.mode = j["mode"].get<std::string>();
    if (j.contains("material"))
        b.material = j["material"].get<std::string>();
    if (j.contains("minDistance"))
        b.minDistance = j["minDistance"].get<float>();
    if (j.contains("maxDistance"))
        b.maxDistance = j["maxDistance"].get<float>();
}

inline void to_json(nlohmann::json &j, const BillboardDesc &b) {
    j = nlohmann::json::object();
    j["texture"] = b.texture;
    if (b.width != 0.0f) // 默认 0 = 由网格包围盒推导，只有显式值才写回
        j["width"] = b.width;
    if (b.height != 0.0f)
        j["height"] = b.height;
    if (b.mode != "axisY")
        j["mode"] = b.mode;
    if (!b.material.empty())
        j["material"] = b.material;
    // 2026-12-01 四端同步（规则 23）：距离剔除区间必须随 Desc 一起序列化，
    // 否则保存后重新加载会退回默认 10/500 → 距离剔除静默失效。
    if (b.minDistance != 10.0f)
        j["minDistance"] = b.minDistance;
    if (b.maxDistance != 500.0f)
        j["maxDistance"] = b.maxDistance;
}

struct LightDesc {
    std::string type;
    std::vector<float> color = {1, 1, 1, 1};
    float intensity = 1.0f;
    std::optional<float> range;
    std::optional<float> falloffStart;
    std::optional<float> falloffEnd;
    std::optional<float> spotPower;
    float spotAngle = 0.0f;
    float castsShadow = 1.0f;
    std::optional<float> shadowBias;
};

inline void from_json(const nlohmann::json &j, LightDesc &l) {
    if (j.contains("type"))
        l.type = j["type"].get<std::string>();
    if (j.contains("color"))
        l.color = j["color"].get<std::vector<float>>();
    if (j.contains("intensity"))
        l.intensity = j["intensity"].get<float>();
    if (j.contains("range"))
        l.range = j["range"].get<float>();
    if (j.contains("falloffStart"))
        l.falloffStart = j["falloffStart"].get<float>();
    if (j.contains("falloffEnd"))
        l.falloffEnd = j["falloffEnd"].get<float>();
    if (j.contains("spotPower"))
        l.spotPower = j["spotPower"].get<float>();
    if (j.contains("spotAngle"))
        l.spotAngle = j["spotAngle"].get<float>();
    if (j.contains("castsShadow"))
        l.castsShadow = j["castsShadow"].get<float>();
    if (j.contains("shadowBias"))
        l.shadowBias = j["shadowBias"].get<float>();
}

inline void to_json(nlohmann::json &j, const LightDesc &l) {
    j = nlohmann::json::object();
    j["type"] = l.type;
    j["color"] = l.color;
    if (l.intensity != 1.0f)
        j["intensity"] = l.intensity;
    if (l.range.has_value())
        j["range"] = *l.range;
    if (l.falloffStart.has_value())
        j["falloffStart"] = *l.falloffStart;
    if (l.falloffEnd.has_value())
        j["falloffEnd"] = *l.falloffEnd;
    if (l.spotPower.has_value())
        j["spotPower"] = *l.spotPower;
    if (l.spotAngle != 0.0f)
        j["spotAngle"] = l.spotAngle;
    if (l.castsShadow != 1.0f)
        j["castsShadow"] = l.castsShadow;
    if (l.shadowBias.has_value())
        j["shadowBias"] = *l.shadowBias;
}

struct CameraDesc {
    float fov = 60.0f;
    float orthoSize = 10.0f;
    float nearPlane = 0.1f;
    float farPlane = 1000.0f;
    std::string projection = "perspective"; // "perspective" | "orthographic"
    bool isMain = false;
};

inline void from_json(const nlohmann::json &j, CameraDesc &c) {
    if (j.contains("fov"))
        c.fov = j["fov"].get<float>();
    if (j.contains("orthoSize"))
        c.orthoSize = j["orthoSize"].get<float>();
    if (j.contains("nearPlane"))
        c.nearPlane = j["nearPlane"].get<float>();
    if (j.contains("farPlane"))
        c.farPlane = j["farPlane"].get<float>();
    if (j.contains("projection"))
        c.projection = j["projection"].get<std::string>();
    if (j.contains("isMain"))
        c.isMain = j["isMain"].get<bool>();
}

inline void to_json(nlohmann::json &j, const CameraDesc &c) {
    j = nlohmann::json::object();
    j["fov"] = c.fov;
    j["orthoSize"] = c.orthoSize;
    j["nearPlane"] = c.nearPlane;
    j["farPlane"] = c.farPlane;
    j["projection"] = c.projection;
    if (c.isMain)
        j["isMain"] = true;
}

struct SkinnedDesc {
    std::string skeleton;
    std::string animationClip;
};

// ============================================================================
// 角色复合资产引用（2026-12-03，原子化场景）
//   `.character` 自身是"网格 + 骨架 + 材质槽 + 剪辑"的 JSON 打包；场景只放引用。
//   构造期由 SceneTaskOrchestrator 展开成与普通实体**完全同构**的 ECS 组件
//   （MeshComponent + RenderSlotComponent(skinned) + SkinnedComponent），
//   于是渲染/剔除/属性卡/大纲都不需要特例——这就是"原子化场景"的落点。
// ============================================================================
struct CharacterRefDesc {
    std::string asset;     ///< .character 文件路径（相对场景 baseURL）
    std::string startClip; ///< 初始剪辑名（缺省用资产里的 defaultClip）
};

inline void from_json(const nlohmann::json &j, SkinnedDesc &s) {
    if (j.contains("skeleton"))
        s.skeleton = j["skeleton"].get<std::string>();
    if (j.contains("animationClip"))
        s.animationClip = j["animationClip"].get<std::string>();
}

inline void to_json(nlohmann::json &j, const SkinnedDesc &s) {
    j = nlohmann::json::object();
    if (!s.skeleton.empty())
        j["skeleton"] = s.skeleton;
    if (!s.animationClip.empty())
        j["animationClip"] = s.animationClip;
}

struct ReflectionProbeDesc {
    float range = 50.0f;
    uint32_t resolution = 256;
    uint8_t updatePriority = 1;
};

inline void from_json(const nlohmann::json &j, ReflectionProbeDesc &r) {
    if (j.contains("range"))
        r.range = j["range"].get<float>();
    if (j.contains("resolution"))
        r.resolution = j["resolution"].get<uint32_t>();
    if (j.contains("updatePriority"))
        r.updatePriority = j["updatePriority"].get<uint8_t>();
}

inline void to_json(nlohmann::json &j, const ReflectionProbeDesc &r) {
    j = nlohmann::json::object();
    if (r.range != 50.0f)
        j["range"] = r.range;
    if (r.resolution != 256)
        j["resolution"] = r.resolution;
    if (r.updatePriority != 1)
        j["updatePriority"] = r.updatePriority;
}

// ========================================================================
// 水描述
// ========================================================================

struct WaterDesc {
    float amplitude = 0.5f;
    float frequency = 1.0f;
    float speed = 0.5f;
    float direction = 0.0f;
};

inline void from_json(const nlohmann::json &j, WaterDesc &w) {
    if (j.contains("amplitude"))
        w.amplitude = j["amplitude"].get<float>();
    if (j.contains("frequency"))
        w.frequency = j["frequency"].get<float>();
    if (j.contains("speed"))
        w.speed = j["speed"].get<float>();
    if (j.contains("direction"))
        w.direction = j["direction"].get<float>();
}

inline void to_json(nlohmann::json &j, const WaterDesc &w) {
    j = nlohmann::json::object();
    if (w.amplitude != 0.5f)
        j["amplitude"] = w.amplitude;
    if (w.frequency != 1.0f)
        j["frequency"] = w.frequency;
    if (w.speed != 0.5f)
        j["speed"] = w.speed;
    if (w.direction != 0.0f)
        j["direction"] = w.direction;
}

// ========================================================================
// 程序化几何体描述（用于天空盒等自生成形状）
// ========================================================================

struct ProceduralGeometryDesc {
    std::string type;       // "cube" | "sphere" | "grid"；空 = 未使用
    float radius = 1.0f;    // 球体半径
    uint32_t rings = 16;    // 球体环数
    uint32_t segments = 16; // 球体分段数

    // grid（程序化水面四边形，对齐 WaterSystemArchitecture §十 定案）
    float width = 1.0f;          // 水面宽度（X）
    float depth = 1.0f;          // 水面深度（Z）
    uint32_t widthSegments = 32; // X 方向分段数
    uint32_t depthSegments = 32; // Z 方向分段数
};

inline void from_json(const nlohmann::json &j, ProceduralGeometryDesc &p) {
    p.type = j.value("type", std::string());
    p.radius = j.value("radius", 1.0f);
    p.rings = j.value("rings", 16u);
    p.segments = j.value("segments", 16u);
    if (p.type == "grid") {
        p.width = j.value("width", 1.0f);
        p.depth = j.value("depth", 1.0f);
        p.widthSegments = j.value("widthSegments", 32u);
        p.depthSegments = j.value("depthSegments", 32u);
    }
}

inline void to_json(nlohmann::json &j, const ProceduralGeometryDesc &p) {
    j = nlohmann::json::object();
    j["type"] = p.type;
    if (p.type == "sphere") {
        j["radius"] = p.radius;
        j["rings"] = p.rings;
        j["segments"] = p.segments;
    } else if (p.type == "grid") {
        j["width"] = p.width;
        j["depth"] = p.depth;
        j["widthSegments"] = p.widthSegments;
        j["depthSegments"] = p.depthSegments;
    }
}

// ========================================================================
// 天空盒描述
// ========================================================================

struct SkyboxDesc {
    std::string texture;                     // dependencies.textures 中的 key
    std::string geometry;                    // dependencies.meshes 中的 key（可选；为空时走 procedural）
    ProceduralGeometryDesc procedural;       // 程序化几何体参数（geometry 为空时使用）
    std::vector<float> color = {1, 1, 1, 1}; // 兜底颜色（纹理加载失败时使用）
    // 天空亮度乘子（2026-12-02）：LDR 天空（≤1）乘上后即可进入 HDR 区间，让 tonemap/自动曝光有高光可处理。
    // 1.0 = 原样；游戏里常用 2~5。注意它与 hdr.autoKey / ambient 联动（见 HdrPipeline.md §10.4）。
    float intensity = 1.0f;
};

inline void from_json(const nlohmann::json &j, SkyboxDesc &s) {
    if (j.contains("texture"))
        s.texture = j["texture"].get<std::string>();
    if (j.contains("geometry")) {
        const auto &g = j["geometry"];
        if (g.is_string()) {
            s.geometry = g.get<std::string>();
        } else if (g.is_object()) {
            s.procedural = g.get<ProceduralGeometryDesc>();
        }
    }
    if (j.contains("color"))
        s.color = j["color"].get<std::vector<float>>();
    if (j.contains("intensity"))
        s.intensity = j["intensity"].get<float>();
}

inline void to_json(nlohmann::json &j, const SkyboxDesc &s) {
    j = nlohmann::json::object();
    j["texture"] = s.texture;
    if (!s.geometry.empty()) {
        j["geometry"] = s.geometry;
    } else if (!s.procedural.type.empty()) {
        j["geometry"] = s.procedural;
    }
    j["color"] = s.color;
    if (s.intensity != 1.0f)
        j["intensity"] = s.intensity;
}

// 关系描述
struct RelationshipDesc {
    std::string kind;       // "parent" | "socket" | "group" | "follow"
    uint64_t targetId = 0;  // 目标实体的 persistentId
    std::string socketName; // 仅 kind=="socket" 时使用
};

inline void from_json(const nlohmann::json &j, RelationshipDesc &r) {
    if (j.contains("kind"))
        r.kind = j["kind"].get<std::string>();
    if (j.contains("targetId"))
        r.targetId = j["targetId"].get<uint64_t>();
    if (j.contains("socketName"))
        r.socketName = j["socketName"].get<std::string>();
}

inline void to_json(nlohmann::json &j, const RelationshipDesc &r) {
    j = nlohmann::json::object();
    j["kind"] = r.kind;
    j["targetId"] = r.targetId;
    if (!r.socketName.empty())
        j["socketName"] = r.socketName;
}

// ========================================================================
// 实体描述（嵌套结构，加载时递归展平）
// ========================================================================

// 水块（邻接 Sea 合并——程序化水面四边形；对齐 DxSceneFormat.h DxSceneWaterBlock——.scene 二进制/JSON 同构）
struct WaterBlockDesc {
    std::vector<float> min;    // [minX, minZ]——世界四边形角点
    std::vector<float> max;    // [maxX, maxZ]
    std::vector<float> world;  // 位置 [posX, posY, posZ] + 缩放 [scaleX, scaleY, scaleZ]
    std::vector<float> tiling; // [tilingX, tilingZ]——纹理平铺（每 30 单位重复）
};

// ── 物理组件（2026-12-03 物理接入首段：最小序列化，只覆盖 Box/Sphere + 三种运动类型）──
//   语义与 `Engine/ECS/Core/Components/Physics.h` 一一对应；Jolt 类型不出现在 Desc 里。

struct PhysicsDesc {
    std::string motion = "dynamic"; ///< static / kinematic / dynamic
    float mass = 1.0f;
    float friction = 0.4f;
    float restitution = 0.0f;
    float linearDamping = 0.05f;
    float angularDamping = 0.05f;
    bool allowSleeping = true;
    bool useGravity = true;
    int layer = 1; ///< 0 = 静态层，1 = 可动层
};

struct ColliderDesc {
    std::string shape = "box";                           ///< box / sphere
    std::vector<float> halfExtents = {0.5f, 0.5f, 0.5f}; ///< Box 半尺寸
    float radius = 0.5f;                                 ///< Sphere 半径
    std::vector<float> localOffset = {0.0f, 0.0f, 0.0f}; ///< 相对 Transform
    int layer = 0;                                       ///< 0 = 静态层，1 = 可动层
    bool isTrigger = false;
    /// 尺寸来源（2026-12-03，**数据显式声明**，引擎不做任何猜测）：
    ///   ""      = 用上面的 halfExtents/radius（缺省，向后兼容）；
    ///   "mesh"  = 由该实体网格的 localBounds 推导半尺寸与局部中心（含 |scale| 与旋转补偿），
    ///             适合批量给场景内容挂碰撞体而不必在 JSON 里写死数字。
    std::string fit;
    /// `fit == "mesh"` 时的世界 Y 微调（米，2026-12-03）：
    ///   城市地面由多块芯片叠成、顶面高度不同（实测 mapChip03 顶面 0.047 / mapParts00 顶面 0），
    ///   站在较低芯片的碰撞体上会视觉下陷 → 用此字段把该类芯片的盒顶抬到统一地面高度。
    float fitBiasY = 0.0f;
};

inline void from_json(const nlohmann::json &j, PhysicsDesc &p) {
    // 全部容错（规则 31：新增字段不得成为必填）
    p.motion = j.value("motion", p.motion);
    p.mass = j.value("mass", p.mass);
    p.friction = j.value("friction", p.friction);
    p.restitution = j.value("restitution", p.restitution);
    p.linearDamping = j.value("linearDamping", p.linearDamping);
    p.angularDamping = j.value("angularDamping", p.angularDamping);
    p.allowSleeping = j.value("allowSleeping", p.allowSleeping);
    p.useGravity = j.value("useGravity", p.useGravity);
    p.layer = j.value("layer", p.layer);
}

inline void to_json(nlohmann::json &j, const PhysicsDesc &p) {
    j = nlohmann::json::object();
    j["motion"] = p.motion;
    j["mass"] = p.mass;
    j["friction"] = p.friction;
    j["restitution"] = p.restitution;
    j["linearDamping"] = p.linearDamping;
    j["angularDamping"] = p.angularDamping;
    j["allowSleeping"] = p.allowSleeping;
    j["useGravity"] = p.useGravity;
    j["layer"] = p.layer;
}

inline void from_json(const nlohmann::json &j, ColliderDesc &c) {
    c.shape = j.value("shape", c.shape);
    if (j.contains("halfExtents") && j["halfExtents"].is_array())
        c.halfExtents = j["halfExtents"].get<std::vector<float>>();
    c.radius = j.value("radius", c.radius);
    if (j.contains("localOffset") && j["localOffset"].is_array())
        c.localOffset = j["localOffset"].get<std::vector<float>>();
    c.layer = j.value("layer", c.layer);
    c.isTrigger = j.value("isTrigger", c.isTrigger);
    c.fit = j.value("fit", c.fit);
    c.fitBiasY = j.value("fitBiasY", c.fitBiasY);
}

inline void to_json(nlohmann::json &j, const ColliderDesc &c) {
    j = nlohmann::json::object();
    j["shape"] = c.shape;
    j["halfExtents"] = c.halfExtents;
    j["radius"] = c.radius;
    j["localOffset"] = c.localOffset;
    j["layer"] = c.layer;
    j["isTrigger"] = c.isTrigger;
    if (!c.fit.empty())
        j["fit"] = c.fit;
    if (c.fitBiasY != 0.0f)
        j["fitBiasY"] = c.fitBiasY;
}

struct EntityDesc {
    std::string name;
    std::string persistentId; // fnv1a 64-bit 十六进制 hash 字符串
    std::optional<TransformDesc> transform;
    std::optional<MeshDesc> mesh;
    std::optional<TerrainDesc> terrain;
    std::optional<BillboardDesc> billboard;
    std::optional<LightDesc> light;
    std::optional<CameraDesc> camera;
    std::optional<SkinnedDesc> skinned;
    // 角色复合资产（2026-12-03，原子化场景）：`.character` = 网格 + 骨架 + 材质槽 + 剪辑
    //   引擎只消费 FBX 转换后的完成品；展开后与普通实体完全同构（渲染/剔除/属性卡/大纲零特例）
    std::optional<CharacterRefDesc> character;
    std::optional<ReflectionProbeDesc> reflectionProbe;
    std::optional<WaterDesc> water;
    // 物理（2026-12-03 首段）：可选；两者都缺省 = 纯视觉实体（不参与物理）
    std::optional<PhysicsDesc> physics;
    std::optional<ColliderDesc> collider;

    bool opaque = false;
    bool transparent = false;

    std::vector<RelationshipDesc> relationships; // 实体关系列表
    std::vector<EntityDesc> children;            // 实体子层级（包含/组合关系；SceneLoader 解析并递归构建）
};

inline void to_json(nlohmann::json &j, const EntityDesc &e) {
    j = nlohmann::json::object();
    if (!e.name.empty())
        j["name"] = e.name;
    if (!e.persistentId.empty())
        j["persistentId"] = e.persistentId;

    nlohmann::json comps = nlohmann::json::object();
    if (e.transform)
        comps["transform"] = *e.transform;
    if (e.mesh)
        comps["mesh"] = *e.mesh;
    if (e.terrain)
        comps["terrain"] = *e.terrain;
    if (e.billboard)
        comps["billboard"] = *e.billboard;
    if (e.light)
        comps["light"] = *e.light;
    if (e.camera)
        comps["camera"] = *e.camera;
    if (e.skinned)
        comps["skinned"] = *e.skinned;
    if (e.reflectionProbe)
        comps["reflection_probe"] = *e.reflectionProbe;
    if (e.water)
        comps["water"] = *e.water;
    if (e.physics)
        comps["physics"] = *e.physics;
    if (e.collider)
        comps["collider"] = *e.collider;
    if (e.opaque)
        comps["opaque"] = nullptr;
    if (e.transparent)
        comps["transparent"] = nullptr;
    j["components"] = std::move(comps);

    if (!e.relationships.empty())
        j["relationships"] = e.relationships;
    if (!e.children.empty())
        j["children"] = e.children;
}

// 环境描述
struct EnvironmentDesc {
    std::vector<float> ambientLight = {0.25f, 0.25f, 0.35f, 1.0f};
};

inline void from_json(const nlohmann::json &j, EnvironmentDesc &e) {
    if (j.contains("ambientLight"))
        e.ambientLight = j["ambientLight"].get<std::vector<float>>();
}

inline void to_json(nlohmann::json &j, const EnvironmentDesc &e) {
    j = nlohmann::json::object();
    j["ambientLight"] = e.ambientLight;
}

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
// FogDesc — 雾配置（2026-12-03，`Docs/architecture/rendering/FogSystem.md`）
//
// 语义：距离/高度**解析雾**的场景级参数，加载时一次性灌入 `FogManager::Params`。
//   · `maxViewDistance` 同时是**剔除截断距离**（CullParams.gMaxViewDistance，仅主视口）
//     → 必须 ≥ endDistance，否则物体会在"雾还没吃饱"时被剔除（硬 popping）；
//   · `color` 应与天空/远裁剪色对齐，"无限远"错觉才成立，才敢把可见距离压近。
// 解析：全部字段用 `j.value(...)` **容错**（规则 31：新增字段不得成为必填键，缺键即用默认值）。
// ========================================================================
struct FogDesc {
    bool enabled = true;
    std::vector<float> color = {0.55f, 0.60f, 0.68f}; // 雾色（线性 RGB）
    float density = 0.025f;                           // 基础密度 1/m
    float startDistance = 10.0f;                      // 雾起始距离 m
    float endDistance = 250.0f;                       // 雾终止距离 m（≈完全遮蔽）
    float heightBase = 0.0f;                          // 高度基准 y
    float heightFalloff = 0.05f;                      // 高度衰减 1/m
    float heightDensityScale = 1.0f;                  // 高度项权重
    float sunScatter = 0.6f;                          // 太阳前向散射强度
    float anisotropy = 0.6f;                          // HG 各向异性 g
    float maxViewDistance = 260.0f;                   // 最大可见距离（= 剔除截断距离）

    // ── 贴地水雾 / 第二层高度雾（2026-12-03 P2-1：从 FogManager 的代码常量并入场景文件）──
    //   `FogManager::Params` 一直有这 8 个字段，但 Desc 没有对应项 → 面板能调、保存即丢。
    bool mistEnabled = true;         // 贴地水雾开关
    float mistHeight = 2.5f;         // 高度带厚度 m（地面往上）
    float mistDensity = 1.4f;        // 强度（0 = 关闭）
    float mistNoiseScale = 0.35f;    // 噪声世界尺度（越大越细碎）
    bool mistLayerEnabled = true;    // 第二层高度雾开关
    float mistLayerDensity = 0.05f;  // 层密度 1/m
    float mistLayerFalloff = 0.30f;  // 层衰减 1/m（越大越贴地）
    float mistLayerColorMix = 0.55f; // 层色偏移权重（0=同主雾色，1=偏冷灰蓝）
};

inline void from_json(const nlohmann::json &j, FogDesc &f) {
    f.enabled = j.value("enabled", f.enabled);
    if (j.contains("color") && j["color"].is_array())
        f.color = j["color"].get<std::vector<float>>();
    f.density = j.value("density", f.density);
    f.startDistance = j.value("startDistance", f.startDistance);
    f.endDistance = j.value("endDistance", f.endDistance);
    f.heightBase = j.value("heightBase", f.heightBase);
    f.heightFalloff = j.value("heightFalloff", f.heightFalloff);
    f.heightDensityScale = j.value("heightDensityScale", f.heightDensityScale);
    f.sunScatter = j.value("sunScatter", f.sunScatter);
    f.anisotropy = j.value("anisotropy", f.anisotropy);
    f.maxViewDistance = j.value("maxViewDistance", f.maxViewDistance);
    // 贴地水雾 / 第二层高度雾（P2-1）：旧场景缺这些键 → 必须用 j.value 兜默认值，不能 at()
    f.mistEnabled = j.value("mistEnabled", f.mistEnabled);
    f.mistHeight = j.value("mistHeight", f.mistHeight);
    f.mistDensity = j.value("mistDensity", f.mistDensity);
    f.mistNoiseScale = j.value("mistNoiseScale", f.mistNoiseScale);
    f.mistLayerEnabled = j.value("mistLayerEnabled", f.mistLayerEnabled);
    f.mistLayerDensity = j.value("mistLayerDensity", f.mistLayerDensity);
    f.mistLayerFalloff = j.value("mistLayerFalloff", f.mistLayerFalloff);
    f.mistLayerColorMix = j.value("mistLayerColorMix", f.mistLayerColorMix);
}

inline void to_json(nlohmann::json &j, const FogDesc &f) {
    j = nlohmann::json::object();
    j["enabled"] = f.enabled;
    j["color"] = f.color;
    j["density"] = f.density;
    j["startDistance"] = f.startDistance;
    j["endDistance"] = f.endDistance;
    j["heightBase"] = f.heightBase;
    j["heightFalloff"] = f.heightFalloff;
    j["heightDensityScale"] = f.heightDensityScale;
    j["sunScatter"] = f.sunScatter;
    j["anisotropy"] = f.anisotropy;
    j["maxViewDistance"] = f.maxViewDistance;
    j["mistEnabled"] = f.mistEnabled;
    j["mistHeight"] = f.mistHeight;
    j["mistDensity"] = f.mistDensity;
    j["mistNoiseScale"] = f.mistNoiseScale;
    j["mistLayerEnabled"] = f.mistLayerEnabled;
    j["mistLayerDensity"] = f.mistLayerDensity;
    j["mistLayerFalloff"] = f.mistLayerFalloff;
    j["mistLayerColorMix"] = f.mistLayerColorMix;
}

// ========================================================================
// WeatherDesc / RainDesc — 天气配置（2026-12-03）
//
// 语义：场景级天气参数，加载时灌入 `WeatherManager`（Renderer 单例），
//       由 `RainRenderer` 每帧拉取 → 雨丝（T1 实例化雨丝）的强度/形态全部走这里。
// 解析：全部字段 `j.value(...)` **容错**（规则 31：缺键 = 默认值，不是必填）。
// 约定：`rain.enabled` 默认 **true**（保持"当前已有雨"的行为），不想下雨的场景显式写 false。
// ========================================================================
struct RainDesc {
    bool enabled = true;        // 是否下雨（天气开关）
    float intensity = 0.6f;     // 0..1 实例比例（同时是性能开关）
    float fallSpeed = 18.0f;    // 下落速度 m/s
    float boxHeight = 24.0f;    // 竖直回绕范围 m
    float boxHalfWidth = 22.0f; // 水平半宽 m（覆盖相机周围）
    float windAngle = 0.35f;    // 风倾角 rad（0 = 垂直下落）
    float streakLength = 1.6f;  // 雨丝长度 m
    float streakWidth = 0.035f; // 雨丝宽度 m
    float opacity = 0.35f;      // 不透明度
    float fadeNDC = 0.02f;      // soft particle 深度淡出范围（NDC 深度差）
};

inline void from_json(const nlohmann::json &j, RainDesc &r) {
    r.enabled = j.value("enabled", r.enabled);
    r.intensity = j.value("intensity", r.intensity);
    r.fallSpeed = j.value("fallSpeed", r.fallSpeed);
    r.boxHeight = j.value("boxHeight", r.boxHeight);
    r.boxHalfWidth = j.value("boxHalfWidth", r.boxHalfWidth);
    r.windAngle = j.value("windAngle", r.windAngle);
    r.streakLength = j.value("streakLength", r.streakLength);
    r.streakWidth = j.value("streakWidth", r.streakWidth);
    r.opacity = j.value("opacity", r.opacity);
    r.fadeNDC = j.value("fadeNDC", r.fadeNDC);
}

inline void to_json(nlohmann::json &j, const RainDesc &r) {
    j = nlohmann::json::object();
    j["enabled"] = r.enabled;
    j["intensity"] = r.intensity;
    j["fallSpeed"] = r.fallSpeed;
    j["boxHeight"] = r.boxHeight;
    j["boxHalfWidth"] = r.boxHalfWidth;
    j["windAngle"] = r.windAngle;
    j["streakLength"] = r.streakLength;
    j["streakWidth"] = r.streakWidth;
    j["opacity"] = r.opacity;
    j["fadeNDC"] = r.fadeNDC;
}

// ── 闪电参数（2026-12-03 P2-1：从 WeatherManager 的代码常量并入场景文件）──
struct LightningDesc {
    bool enabled = true;
    float minInterval = 8.0f;    // 最短间隔 s
    float maxInterval = 18.0f;   // 最长间隔 s
    float flashDuration = 0.18f; // 单次闪光持续 s
    float intensityMul = 2.2f;   // 方向光峰值倍率（1.0 = 不闪）
    float coolTint = 1.1f;       // 蓝通道额外系数（>1 偏冷）
};

inline void from_json(const nlohmann::json &j, LightningDesc &l) {
    l.enabled = j.value("enabled", l.enabled);
    l.minInterval = j.value("minInterval", l.minInterval);
    l.maxInterval = j.value("maxInterval", l.maxInterval);
    l.flashDuration = j.value("flashDuration", l.flashDuration);
    l.intensityMul = j.value("intensityMul", l.intensityMul);
    l.coolTint = j.value("coolTint", l.coolTint);
}

inline void to_json(nlohmann::json &j, const LightningDesc &l) {
    j = nlohmann::json::object();
    j["enabled"] = l.enabled;
    j["minInterval"] = l.minInterval;
    j["maxInterval"] = l.maxInterval;
    j["flashDuration"] = l.flashDuration;
    j["intensityMul"] = l.intensityMul;
    j["coolTint"] = l.coolTint;
}

// ── 镜头雨效（2026-12-03 P2-1：水滴贴片 + 湿镜头暗角；数据主权在 WeatherManager）──
struct LensDesc {
    bool enabled = true;
    int count = 28;         // 水滴数量
    float size = 0.055f;    // NDC 半径
    float opacity = 0.55f;  // 不透明度
    float vignette = 0.55f; // 湿镜头暗角/通光下降强度（0 = 关闭）
};

inline void from_json(const nlohmann::json &j, LensDesc &l) {
    l.enabled = j.value("enabled", l.enabled);
    l.count = j.value("count", l.count);
    l.size = j.value("size", l.size);
    l.opacity = j.value("opacity", l.opacity);
    l.vignette = j.value("vignette", l.vignette);
}

inline void to_json(nlohmann::json &j, const LensDesc &l) {
    j = nlohmann::json::object();
    j["enabled"] = l.enabled;
    j["count"] = l.count;
    j["size"] = l.size;
    j["opacity"] = l.opacity;
    j["vignette"] = l.vignette;
}

struct WeatherDesc {
    RainDesc rain; // 雨（后续可扩 snow / dust）
    /// 地表湿润度 0..1（2026-12-03）：与 `rain.enabled` 独立——雨停了路面还会湿一会儿。
    /// 语义：只对"朝上"的表面生效（光照 PS 里按世界法线 Y 判），降低 roughness、压暗 albedo。
    float wetness = 0.6f;

    // ── 进阶天气参数（2026-12-03 P2-1：原先只能改代码常量，现并入场景文件）──
    LightningDesc lightning;       // 闪电（间隔/持续/倍率/冷色偏移）
    LensDesc lens;                 // 镜头雨效（水滴数量/尺寸/不透明度/暗角）
    float puddleThreshold = 0.52f; // 积水阈值（光照 PS 的 smoothstep 下界，越大积水越少）
};

inline void from_json(const nlohmann::json &j, WeatherDesc &w) {
    if (j.contains("rain") && j["rain"].is_object())
        w.rain = j["rain"].get<RainDesc>();
    w.wetness = j.value("wetness", w.wetness);
    // 旧场景缺这些键 → 容错取默认（规则 31：新增字段不得成为必填）
    if (j.contains("lightning") && j["lightning"].is_object())
        w.lightning = j["lightning"].get<LightningDesc>();
    if (j.contains("lens") && j["lens"].is_object())
        w.lens = j["lens"].get<LensDesc>();
    w.puddleThreshold = j.value("puddleThreshold", w.puddleThreshold);
}

inline void to_json(nlohmann::json &j, const WeatherDesc &w) {
    j = nlohmann::json::object();
    j["rain"] = w.rain;
    j["wetness"] = w.wetness;
    j["lightning"] = w.lightning;
    j["lens"] = w.lens;
    j["puddleThreshold"] = w.puddleThreshold;
}

// ========================================================================
// HdrDesc / AutoExposureDesc / BloomDesc — 场景级 HDR 后期参数（2026-12-03）
//
// 语义：曝光/色调/泛光属**场景美术**（同一引擎下不同关卡该有不同亮度），从 renderer.json 的
//       `hdr` 段迁移到 `sceneEnvironment.hdr`；TAA / SSR / 质量档仍留 renderer.json（引擎全局）。
// 解析：全部 `j.value` **容错**（规则 31），缺键取默认。
// 应用：`SceneTaskOrchestrator` → `DeviceContext::SetHdr*` + `AutoExposureManager/BloomManager::SetParams`。
// ========================================================================
struct AutoExposureDesc {
    bool enabled = false;
    float key = 0.18f; // 目标中灰
    float minScale = 0.5f;
    float maxScale = 2.0f;
    float speedBrighten = 1.0f;
    float speedDarken = 3.0f;
    float deadbandEV = 0.1f;
    float maxStepEV = 0.2f;
};

inline void from_json(const nlohmann::json &j, AutoExposureDesc &a) {
    a.enabled = j.value("enabled", a.enabled);
    a.key = j.value("key", a.key);
    a.minScale = j.value("minScale", a.minScale);
    a.maxScale = j.value("maxScale", a.maxScale);
    a.speedBrighten = j.value("speedBrighten", a.speedBrighten);
    a.speedDarken = j.value("speedDarken", a.speedDarken);
    a.deadbandEV = j.value("deadbandEV", a.deadbandEV);
    a.maxStepEV = j.value("maxStepEV", a.maxStepEV);
}

inline void to_json(nlohmann::json &j, const AutoExposureDesc &a) {
    j = nlohmann::json::object();
    j["enabled"] = a.enabled;
    j["key"] = a.key;
    j["minScale"] = a.minScale;
    j["maxScale"] = a.maxScale;
    j["speedBrighten"] = a.speedBrighten;
    j["speedDarken"] = a.speedDarken;
    j["deadbandEV"] = a.deadbandEV;
    j["maxStepEV"] = a.maxStepEV;
}

struct BloomDesc {
    bool enabled = true;
    float threshold = 1.0f;
    float softKnee = 0.5f;
    float intensity = 0.35f;
    float upsampleWeight = 0.85f;
};

inline void from_json(const nlohmann::json &j, BloomDesc &b) {
    b.enabled = j.value("enabled", b.enabled);
    b.threshold = j.value("threshold", b.threshold);
    b.softKnee = j.value("softKnee", b.softKnee);
    b.intensity = j.value("intensity", b.intensity);
    b.upsampleWeight = j.value("upsampleWeight", b.upsampleWeight);
}

inline void to_json(nlohmann::json &j, const BloomDesc &b) {
    j = nlohmann::json::object();
    j["enabled"] = b.enabled;
    j["threshold"] = b.threshold;
    j["softKnee"] = b.softKnee;
    j["intensity"] = b.intensity;
    j["upsampleWeight"] = b.upsampleWeight;
}

struct HdrDesc {
    float exposure = 0.6f;
    float ev = 1.0f;
    std::string tonemap = "ACES"; // ACES / Reinhard / Clamp
    float saturation = 1.20f;
    float contrast = 1.0f;
    bool srgbEncode = true;
    bool debugOverRange = false;
    AutoExposureDesc autoExposure;
    BloomDesc bloom;
};

inline void from_json(const nlohmann::json &j, HdrDesc &h) {
    h.exposure = j.value("exposure", h.exposure);
    h.ev = j.value("ev", h.ev);
    h.tonemap = j.value("tonemap", h.tonemap);
    h.saturation = j.value("saturation", h.saturation);
    h.contrast = j.value("contrast", h.contrast);
    h.srgbEncode = j.value("srgbEncode", h.srgbEncode);
    h.debugOverRange = j.value("debugOverRange", h.debugOverRange);
    if (j.contains("autoExposure") && j["autoExposure"].is_object())
        h.autoExposure = j["autoExposure"].get<AutoExposureDesc>();
    if (j.contains("bloom") && j["bloom"].is_object())
        h.bloom = j["bloom"].get<BloomDesc>();
}

inline void to_json(nlohmann::json &j, const HdrDesc &h) {
    j = nlohmann::json::object();
    j["exposure"] = h.exposure;
    j["ev"] = h.ev;
    j["tonemap"] = h.tonemap;
    j["saturation"] = h.saturation;
    j["contrast"] = h.contrast;
    j["srgbEncode"] = h.srgbEncode;
    j["debugOverRange"] = h.debugOverRange;
    j["autoExposure"] = h.autoExposure;
    j["bloom"] = h.bloom;
}

// ========================================================================
// SceneEnvironment — 管理器全局场景数据
//
// 语义：所有不进入 ECS Registry 的场景级全局参数（管理器特有数据）。
//       与 entities（ECS 实体数据）互斥——有 TransformComponent 的归 entities，
//       无实体身份的全局参数归 sceneEnvironment。
//
// 典型数据：环境光、天空盒。未来扩展：雾、后处理设置、时段等。
// ========================================================================
struct SceneEnvironment {
    EnvironmentDesc ambient;          // 环境光全局参数
    std::optional<SkyboxDesc> skybox; // 天空盒配置
    FogDesc fog;                      // 雾配置（2026-12-03；缺省 = 用 FogDesc 默认值）
    WeatherDesc weather;              // 天气配置（雨等，2026-12-03；缺省 = RainDesc 默认值）
    HdrDesc hdr;                      // 场景级 HDR/曝光/泛光（2026-12-03：从 renderer.json 迁移而来）

    // 场景动静比例：未设置 StaticComponent 的实体按此默认分配（默认 "static"）
    std::string entityMotionPolicy = "static";

    // 静态实体烘焙数据（save 时重算；无则运行时逐实体计算兜底，向后兼容）
    std::optional<PrecomputedStaticData> precomputed;

    bool HasSkybox() const { return skybox.has_value() && !skybox->texture.empty(); }
    bool HasAmbient() const { return !ambient.ambientLight.empty(); }
};

inline void from_json(const nlohmann::json &j, SceneEnvironment &e) {
    if (j.contains("ambient"))
        e.ambient = j["ambient"].get<EnvironmentDesc>();
    if (j.contains("skybox"))
        e.skybox = j["skybox"].get<SkyboxDesc>();
    // 雾配置（2026-12-03）：整段可选，缺省保留 FogDesc 默认值（规则 31 容错）
    if (j.contains("fog") && j["fog"].is_object())
        e.fog = j["fog"].get<FogDesc>();
    // 天气（2026-12-03）：整段可选，缺省保留 WeatherDesc/RainDesc 默认值
    if (j.contains("weather") && j["weather"].is_object())
        e.weather = j["weather"].get<WeatherDesc>();
    // HDR/曝光/泛光（2026-12-03）：整段可选，缺省保留 HdrDesc 默认值
    if (j.contains("hdr") && j["hdr"].is_object())
        e.hdr = j["hdr"].get<HdrDesc>();
    if (j.contains("entityMotionPolicy") && j["entityMotionPolicy"].is_string())
        e.entityMotionPolicy = j["entityMotionPolicy"].get<std::string>();
    if (j.contains("precomputed") && j["precomputed"].is_object()) {
        PrecomputedStaticData p;
        p.nonUniformScale = j["precomputed"].value("nonUniformScale", false);
        if (j["precomputed"].contains("instances") && j["precomputed"]["instances"].is_array()) {
            for (const auto &ji : j["precomputed"]["instances"]) {
                PrecomputedInstance pi;
                if (ji.contains("persistentId"))
                    pi.persistentId = ji["persistentId"].get<std::string>();
                if (ji.contains("world"))
                    pi.world = ji["world"].get<std::vector<float>>();
                if (ji.contains("worldInvTranspose"))
                    pi.worldInvTranspose = ji["worldInvTranspose"].get<std::vector<float>>();
                p.instances.push_back(std::move(pi));
            }
        }
        e.precomputed = std::move(p);
    }
}

inline void to_json(nlohmann::json &j, const SceneEnvironment &e) {
    j = nlohmann::json::object();
    j["ambient"] = e.ambient;
    if (e.skybox)
        j["skybox"] = *e.skybox;
    j["fog"] = e.fog;         // 雾配置（总是写出，便于场景文件里直接调参）
    j["weather"] = e.weather; // 天气（雨等，总是写出）
    if (!e.entityMotionPolicy.empty())
        j["entityMotionPolicy"] = e.entityMotionPolicy;
    if (e.precomputed) {
        nlohmann::json jp = nlohmann::json::object();
        jp["nonUniformScale"] = e.precomputed->nonUniformScale;
        jp["instances"] = nlohmann::json::array();
        for (const auto &pi : e.precomputed->instances) {
            nlohmann::json jpi = nlohmann::json::object();
            jpi["persistentId"] = pi.persistentId;
            jpi["world"] = pi.world;
            if (!pi.worldInvTranspose.empty())
                jpi["worldInvTranspose"] = pi.worldInvTranspose;
            jp["instances"].push_back(std::move(jpi));
        }
        j["precomputed"] = std::move(jp);
    }
}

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

// 顶层场景描述
struct SceneDescription {
    uint32_t version = 1;
    SceneMetadata metadata;
    std::string baseURL;               // 所有依赖路径的前缀（相对项目根），如 "Content/City"
    SceneEnvironment sceneEnvironment; // 管理器全局数据（环境光、天空盒等，不进入 ECS Registry）
    SceneDependencies dependencies;
    std::unordered_map<std::string, Resource::MaterialDesc> materials;
    std::vector<EntityDesc> entities;
    std::vector<WaterBlockDesc> waterBlocks; // 水块（邻接 Sea 合并——程序化水面四边形，.scene 二进制/JSON 同构）
    // 块划分配置（可选；缺失 = 推导模式，加载时按地图范围自动推导；保存时固化，见 §0c/0d）
    std::optional<BlockConfigDesc> blockConfig;
    // 空间索引世界范围配置（可选；缺失 = 推导模式，加载时按实体 worldBounds 推导；保存时固化）
    std::optional<WorldConfigDesc> worldConfig;

    // 场景内容 hash（FNV-1a 64-bit 十六进制字符串，可选）
    // 加载时可为空，由工具链或编辑器在后续流程中填充
    std::string hash;
};

inline void to_json(nlohmann::json &j, const SceneDescription &d) {
    j = nlohmann::json::object();
    j["version"] = d.version;
    if (!d.metadata.name.empty() || !d.metadata.description.empty())
        j["metadata"] = d.metadata;
    if (!d.baseURL.empty())
        j["baseURL"] = d.baseURL;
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
    if (!d.hash.empty())
        j["hash"] = d.hash;
}

} // namespace DX12Engine::Resource