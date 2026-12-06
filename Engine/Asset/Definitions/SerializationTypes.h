#pragma once

// 环境类纯数据（雾 / 雨 / 闪电 / 镜头雨效）定义在无 JSON 依赖的 EnvironmentDescs.h；
// 本文件只负责往它们上面贴 from_json / to_json 适配器（渲染层直接包含数据头即可）。
#include "EnvironmentDescs.h"
#include "Metadata.h" // Metadata POD（所有资产共用；本文件只提供其 json 适配器）

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace DX12Engine::Resource {

// ========================================================================
// 一、元数据
// ========================================================================

// struct Metadata 定义见 Metadata.h（轻量 POD 头：资源头可直接包含而不拉入 nlohmann）。
//   下方只保留其 json 适配器。

// 元数据：metadata 块（name / description）+ 顶层 version / baseURL 的数据主权
//   容错（规则 31）：缺键一律保留默认值，**禁止** at()——旧场景没有 baseURL/version 是常态。
inline void from_json(const nlohmann::json &j, Metadata &m) {
    m.name = j.value("name", m.name);
    m.description = j.value("description", m.description);
    m.hash = j.value("hash", m.hash);
    m.version = j.value("version", m.version);
    // baseURL：场景容器内引用路径的前缀（虚拟目录，解析规则见 Core/Vfs.h）
    m.baseURL = j.value("baseURL", m.baseURL);
    // 源文件信息（工具链回填；旧文件缺失属常态）
    m.source = j.value("source", m.source);
    m.sourceFormat = j.value("sourceFormat", m.sourceFormat);
}

inline void to_json(nlohmann::json &j, const Metadata &m) {
    j = nlohmann::json::object();
    if (!m.name.empty())
        j["name"] = m.name;
    if (!m.description.empty())
        j["description"] = m.description;
    if (!m.hash.empty())
        j["hash"] = m.hash;
    if (m.version != 1)
        j["version"] = m.version;
    if (!m.baseURL.empty())
        j["baseURL"] = m.baseURL;
    if (!m.source.empty())
        j["source"] = m.source;
    if (!m.sourceFormat.empty())
        j["sourceFormat"] = m.sourceFormat;
}

// ========================================================================
// 二、基础环境（天空盒 / 雾 / 天气 / HDR / 环境光）
//   叶子在前、聚合在后：WorldEnvironmentData 依赖本节全部叶子。
// ========================================================================

// 程序化几何体描述（用于天空盒等自生成形状）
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

// 天空盒描述
struct SkyboxDesc {
    std::string texture;                     // dependencies.textures 中的 key
    std::string geometry;                    // dependencies.meshes 中的 key（可选；为空时走 procedural）
    ProceduralGeometryDesc procedural;       // 程序化几何体参数（geometry 为空时使用）
    std::vector<float> color = {1, 1, 1, 1}; // 兜底颜色（纹理加载失败时使用）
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

// ── 雾参数适配器（结构体定义在 EnvironmentDescs.h 的 Resource::FogDesc）──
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

// ── 镜头雨效适配器（结构体定义在 EnvironmentDescs.h 的 Resource::LensDesc）──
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

// ── 雨参数适配器（结构体定义在 EnvironmentDescs.h 的 Resource::RainDesc）──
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

// ── 闪电参数适配器（结构体定义在 EnvironmentDescs.h 的 Resource::LightningDesc）──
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

struct WeatherDesc {
    RainDesc rain; // 雨（后续可扩 snow / dust）
    /// 地表湿润度 0..1：与 `rain.enabled` 独立——雨停了路面还会湿一会儿。
    /// 语义：只对"朝上"的表面生效（光照 PS 里按世界法线 Y 判），降低 roughness、压暗 albedo。
    float wetness = 0.0f;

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

inline void from_json(const nlohmann::json &j, HdrDesc &h) {
    h.exposure = j.value("exposure", h.exposure);
    h.ev = j.value("ev", h.ev);
    h.tonemap = j.value("tonemap", h.tonemap);
    h.saturation = j.value("saturation", h.saturation);
    h.contrast = j.value("contrast", h.contrast);
    h.srgbEncode = j.value("srgbEncode", h.srgbEncode);
    h.debugOverRange = j.value("debugOverRange", h.debugOverRange);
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
}

// ========================================================================
// 三、实体组件描述（彼此独立；EntityDesc 依赖本节全部）
// ========================================================================

struct TransformDesc {
    std::vector<float> position = {0, 0, 0};
    std::vector<float> rotation = {0, 0, 0, 1}; // 四元数 [x, y, z, w]
    std::vector<float> scale = {1, 1, 1};
    // 剔除距离（世界空间基准；受缩放影响：有效距离 = cullDistance × maxScale）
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
    bool receivesShadow = false; // 接收阴影（光照阶段采样阴影贴图）
    bool castsShadow = false;    // 投射阴影（进入阴影剔除 → 阴影贴图渲染）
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

struct ColliderDesc {
    std::string shape = "box";                           ///< box / sphere
    std::vector<float> halfExtents = {0.5f, 0.5f, 0.5f}; ///< Box 半尺寸
    float radius = 0.5f;                                 ///< Sphere 半径
    std::vector<float> localOffset = {0.0f, 0.0f, 0.0f}; ///< 相对 Transform
    int layer = 0;                                       ///< 0 = 静态层，1 = 可动层
    bool isTrigger = false;
    /// 尺寸来源（**数据显式声明**，引擎不做任何猜测）：
    ///   ""      = 用上面的 halfExtents/radius（缺省，向后兼容）；
    ///   "mesh"  = 由该实体网格的 localBounds 推导半尺寸与局部中心（含 |scale| 与旋转补偿）。
    std::string fit;
    /// `fit == "mesh"` 时的世界 Y 微调（米）：城市地面由多块芯片叠成、顶面高度不同，
    /// 站在较低芯片的碰撞体上会视觉下陷 → 用此字段把盒顶抬到统一地面高度。
    float fitBiasY = 0.0f;
};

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

// ========================================================================
// 四、实体描述
//   CharacterRefDesc 必须在 EntityDesc 之前（EntityDesc 持有其 optional）。
// ========================================================================

/// 角色复合资产引用（`.character`）—— 场景实体把"角色"整体当资产引用，
/// 构造期由编排器展开成与普通实体**完全同构**的 ECS 组件。
struct CharacterRefDesc {
    std::string asset;     ///< .character 文件路径（相对场景 baseURL）
    std::string startClip; ///< 初始剪辑名（缺省用资产里的 defaultClip）
};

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
    std::optional<CharacterRefDesc> character;
    std::optional<ReflectionProbeDesc> reflectionProbe;
    std::optional<WaterDesc> water;
    std::optional<PhysicsDesc> physics;
    std::optional<ColliderDesc> collider;
    std::vector<RelationshipDesc> relationships; // 实体关系列表
    std::vector<EntityDesc> children;            // 实体子层级（包含/组合关系；解析时递归构建）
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
    // 角色复合资产（四端一致性规则 23）：character 块由 asset + startClip 组成，
    // 与 SceneLoader::ParseEntity 的读取键名严格一致；漏写会导致保存后角色实体丢失。
    if (e.character) {
        nlohmann::json cref = nlohmann::json::object();
        cref["asset"] = e.character->asset;
        if (!e.character->startClip.empty())
            cref["startClip"] = e.character->startClip;
        comps["character"] = std::move(cref);
    }
    if (e.reflectionProbe)
        comps["reflection_probe"] = *e.reflectionProbe;
    if (e.water)
        comps["water"] = *e.water;
    if (e.physics)
        comps["physics"] = *e.physics;
    if (e.collider)
        comps["collider"] = *e.collider;
    j["components"] = std::move(comps);

    if (!e.relationships.empty())
        j["relationships"] = e.relationships;
    if (!e.children.empty())
        j["children"] = e.children;
}

} // namespace DX12Engine::Resource
