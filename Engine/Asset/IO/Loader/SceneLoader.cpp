#include "SceneLoader.h"
#include "Common/Common.h"
#include "Core/Vfs.h" // 容器内引用展开（虚拟路径 + 挂载表）
#include "Resource/Utils/HashUtils.h"
#include <fstream>

namespace DX12Engine::Resource {

namespace {

/// 把场景容器内的引用展开成绝对路径（2026-12-05 解析下沉）。
///   解析基准（与 Core/Vfs.h 三规则一致）：`baseURL` 优先，当作**虚拟目录**（相对虚拟根 = 项目根）；
///   缺省 = **场景文件所在目录**（文件自描述）；以 '/' 开头 = 虚拟绝对。
///   只展开**路径型**字段：`mesh.geometry` / `skybox.texture` / `billboard.texture` 是依赖表的**键**，不动。
void NormalizeDescriptionPaths(SceneDescription &desc, const std::filesystem::path &file) {
    // baseURL 的数据主权在 metadata（原 SceneDescription 独立字段已并入）
    const std::string base = !desc.metadata.baseURL.empty() ? desc.metadata.baseURL : file.parent_path().string();
    if (base.empty())
        return;

    auto expand = [&base](std::string &p) {
        if (p.empty() || p.find("://") != std::string::npos)
            return;
        // 归一化为**虚拟绝对路径**（/Content/...）：下游零解析，且原样写回文件可移植
        p = DX12Engine::Core::Vfs::ResolveToVirtual(p, base);
    };

    for (auto &[key, p] : desc.dependencies.meshes)
        expand(p);
    for (auto &[key, p] : desc.dependencies.textures)
        expand(p);
    for (auto &[key, p] : desc.dependencies.terrains)
        expand(p);

    // 注意：`materials[*].textures.*` 存的是 **dependencies.textures 的键**（如 "Checker"、"sea"），
    //   不是路径 —— 直接展开会把键改坏、材质丢贴图。这里只展开依赖表的**值**。

    for (auto &e : desc.entities) {
        if (e.skinned) {
            expand(e.skinned->skeleton);
            expand(e.skinned->animationClip);
        }
        if (e.character)
            expand(e.character->asset);
        if (e.terrain) {
            expand(e.terrain->heightmap);
            expand(e.terrain->albedo);
            expand(e.terrain->normal);
        }
    }
}

} // namespace

SceneDescription SceneLoader::LoadFromFile(const std::filesystem::path &path) {
    std::ifstream ifs(path);
    if (!ifs.is_open())
        ErrorReporter::Fatal("SceneLoader: cannot open %s", path.string().c_str());

    nlohmann::json root;
    try {
        ifs >> root;
    } catch (const nlohmann::json::parse_error &e) {
        ErrorReporter::Fatal("SceneLoader: JSON parse error in %s: %s", path.string().c_str(), e.what());
    }

    SceneDescription desc = LoadFromJSON(root);
    // 解析下沉（2026-12-05）：容器内引用在此展开为绝对路径 —— 解析属**资产管线**，
    //   编排器 / 装配 / 渲染层不再处理目录（见 Docs/architecture/assets/AssetPathResolution.md）。
    NormalizeDescriptionPaths(desc, path);
    return desc;
}

// 2026-12-06：`LoadFromFileBinary`（二进制 `.scene`）已删除 —— 二进制格式退役，
//   场景加载唯一入口是 JSON：`LoadFromFile` → `LoadFromJSON`。原实现读取
//   `DxSceneHeader` / `DxSceneWaterBlock` 并回填 `waterBlocks`，该路径一并移除。

SceneDescription SceneLoader::LoadFromJSON(const nlohmann::json &root) {
    SceneDescription desc;

    // 基本校验：必需字段（对应 schema 的 "required": ["version", "entities"]）
    if (!root.contains("version"))
        ErrorReporter::Fatal("SceneLoader: missing required field 'version'");
    if (!root.contains("entities") || !root["entities"].is_array())
        ErrorReporter::Fatal("SceneLoader: missing required field 'entities' (must be an array)");

    // metadata（name / description；块内不承载 version / baseURL / hash）
    if (root.contains("metadata") && root["metadata"].is_object())
        desc.metadata = root["metadata"].get<Metadata>();

    // version / baseURL：以**顶层键**为准（数据主权在 metadata——原 SceneDescription 的独立
    // 字段已并入）。必须写在 metadata 之后：整块赋值会覆盖默认值，顶层键后写才生效。
    if (root.contains("version"))
        desc.metadata.version = root["version"].get<uint32_t>();
    // baseURL（所有依赖路径的前缀，如 "Content/City"）
    if (root.contains("baseURL") && root["baseURL"].is_string())
        desc.metadata.baseURL = root["baseURL"].get<std::string>();

    // blockConfig（块划分配置，可选；缺失 = 推导模式——加载时按地图范围自动推导，见 §0c）
    if (root.contains("blockConfig") && root["blockConfig"].is_object())
        desc.blockConfig = root["blockConfig"].get<Resource::BlockConfigDesc>();

    // worldConfig（Octree 空间索引世界范围，可选；缺失 = 推导模式——加载时按实体 worldBounds
    // 推导 worldSize = max(span)*1.2 + 中心，见 S1_SpatialCulling.md §7.5）
    if (root.contains("worldConfig") && root["worldConfig"].is_object())
        desc.worldConfig = root["worldConfig"].get<Resource::WorldConfigDesc>();

    // sceneEnvironment（管理器全局数据：环境光、天空盒等，不进入 ECS Registry）
    if (root.contains("sceneEnvironment"))
        desc.sceneEnvironment = root["sceneEnvironment"].get<SceneEnvironment>();

    // dependencies（from_json 内置可选字段处理）
    if (root.contains("dependencies"))
        desc.dependencies = root["dependencies"].get<SceneDependencies>();

    // materials（内联材质定义，key → MaterialDesc）
    if (root.contains("materials") && root["materials"].is_object()) {
        for (auto &[key, val] : root["materials"].items())
            desc.materials[key] = val.get<Resource::MaterialDesc>();
    }

    // entities（递归解析）
    if (root.contains("entities") && root["entities"].is_array()) {
        for (const auto &entityJson : root["entities"])
            desc.entities.push_back(ParseEntity(entityJson));
    }

    // hash（场景内容 FNV-1a 校验，可选；数据主权在 metadata）
    if (root.contains("hash") && root["hash"].is_string())
        desc.metadata.hash = root["hash"].get<std::string>();

    // entityMotionPolicy（场景动静比例）与 precomputed（静态烘焙数据）**挂在场景描述本体上**
    // （对齐 SceneConstructData 的成员划分，不属于 sceneEnvironment 块）。
    if (root.contains("entityMotionPolicy") && root["entityMotionPolicy"].is_string())
        desc.entityMotionPolicy = root["entityMotionPolicy"].get<std::string>();
    if (root.contains("precomputed") && root["precomputed"].is_object()) {
        const auto &jp = root["precomputed"];
        PrecomputedStaticData p;
        p.nonUniformScale = jp.value("nonUniformScale", false);
        if (jp.contains("instances") && jp["instances"].is_array()) {
            for (const auto &ji : jp["instances"]) {
                if (!ji.is_object())
                    continue;
                PrecomputedInstance pi;
                pi.persistentId = ji.value("persistentId", std::string());
                if (ji.contains("world") && ji["world"].is_array())
                    pi.world = ji["world"].get<std::vector<float>>();
                if (ji.contains("worldInvTranspose") && ji["worldInvTranspose"].is_array())
                    pi.worldInvTranspose = ji["worldInvTranspose"].get<std::vector<float>>();
                p.instances.push_back(std::move(pi));
            }
        }
        desc.precomputed = std::move(p);
    }

    return desc;
}

nlohmann::ordered_json SceneLoader::SaveToJSON(const SceneDescription &desc) {
    // 使用 ordered_json 保持键顺序与 schema 一致
    nlohmann::ordered_json j;

    // 按 schema 字段顺序写入（$schema 惯例第一，hash 最后）
    j["$schema"] = "https://raw.githubusercontent.com/Gunxzq/DX12_Base/Refactor/Schemas/scene.schema.json";
    j["version"] = desc.metadata.version;

    if (!desc.metadata.baseURL.empty())
        j["baseURL"] = desc.metadata.baseURL;

    // blockConfig（块划分配置，可选；缺省不写，保存时由 ExportToDescription 固化）
    // 注意：ordered_json 直接赋值自定义类型需 to_json(ordered_json&,...)，而 to_json 写在
    // nlohmann::json 上——与 metadata/sceneEnvironment 同模式：先转 nlohmann::json 再 move
    if (desc.blockConfig) {
        nlohmann::json bc = *desc.blockConfig;
        j["blockConfig"] = std::move(bc);
    }

    // worldConfig（Octree 世界范围，可选；缺省不写，保存时由 ExportToDescription 固化）
    if (desc.worldConfig) {
        nlohmann::json wc = *desc.worldConfig;
        j["worldConfig"] = std::move(wc);
    }

    // metadata 块只承载 name / description——version / baseURL / hash 归顶层，同一个值不写两处
    if (!desc.metadata.name.empty() || !desc.metadata.description.empty()) {
        nlohmann::json meta = nlohmann::json::object();
        if (!desc.metadata.name.empty())
            meta["name"] = desc.metadata.name;
        if (!desc.metadata.description.empty())
            meta["description"] = desc.metadata.description;
        j["metadata"] = std::move(meta);
    }

    // 场景级动静策略 + 静态烘焙数据（挂在场景描述本体上，不属于 sceneEnvironment 块）
    if (!desc.entityMotionPolicy.empty())
        j["entityMotionPolicy"] = desc.entityMotionPolicy;
    if (desc.precomputed) {
        nlohmann::json jp = nlohmann::json::object();
        jp["nonUniformScale"] = desc.precomputed->nonUniformScale;
        jp["instances"] = nlohmann::json::array();
        for (const auto &pi : desc.precomputed->instances) {
            nlohmann::json jpi = nlohmann::json::object();
            jpi["persistentId"] = pi.persistentId;
            jpi["world"] = pi.world;
            if (!pi.worldInvTranspose.empty())
                jpi["worldInvTranspose"] = pi.worldInvTranspose;
            jp["instances"].push_back(std::move(jpi));
        }
        j["precomputed"] = std::move(jp);
    }

    {
        nlohmann::json sceneEnv = desc.sceneEnvironment;
        j["sceneEnvironment"] = std::move(sceneEnv);
    }

    if (!desc.dependencies.meshes.empty() || !desc.dependencies.textures.empty() ||
        !desc.dependencies.terrains.empty()) {
        nlohmann::json deps = desc.dependencies;
        j["dependencies"] = std::move(deps);
    }

    if (!desc.materials.empty()) {
        nlohmann::json mats = desc.materials;
        j["materials"] = std::move(mats);
    }

    {
        nlohmann::json ents = desc.entities;
        j["entities"] = std::move(ents);
    }

    if (!desc.metadata.hash.empty())
        j["hash"] = desc.metadata.hash;

    return j;
}

bool SceneLoader::SaveToFile(const SceneDescription &desc, const std::filesystem::path &path) {
    nlohmann::ordered_json j = SaveToJSON(desc);

    // 自动计算 hash（排除 $schema 和 hash 自身字段）
    if (!j.contains("hash") || j["hash"].empty() || j["hash"].get<std::string>().empty()) {
        // 临时移除 $schema 和 hash（如果有）用于 hash 计算
        bool hadSchema = j.contains("$schema");
        std::string schemaVal;
        if (hadSchema) {
            schemaVal = j["$schema"].get<std::string>();
            j.erase("$schema");
        }
        j.erase("hash");

        std::string jsonStr = j.dump();
        uint64_t hashVal = HashUtils::CalculateMemoryHash(jsonStr.data(), jsonStr.size());
        char hashBuf[17];
        snprintf(hashBuf, sizeof(hashBuf), "%016llx", hashVal);

        // 恢复 $schema（如果有），再添加 hash
        if (hadSchema)
            j["$schema"] = schemaVal;
        j["hash"] = std::string(hashBuf);
    }

    std::ofstream ofs(path);
    if (!ofs.is_open())
        return false;

    ofs << j.dump(4); // 4 空格缩进，可读性好
    return true;
}

EntityDesc SceneLoader::ParseEntity(const nlohmann::json &j) {
    EntityDesc entity;

    if (j.contains("name") && j["name"].is_string())
        entity.name = j["name"].get<std::string>();

    // persistentId（静态烘焙 precomputed 按此匹配；四端一致性：EntityDesc 字段/to_json/ParseEntity，
    // 见 .atomcode.md #23——此前遗漏导致 eDesc.persistentId 为空、precomputed 永不命中、static=0）
    if (j.contains("persistentId") && j["persistentId"].is_string())
        entity.persistentId = j["persistentId"].get<std::string>();

    if (!j.contains("components"))
        return entity;

    const auto &c = j["components"];

    if (c.contains("transform"))
        entity.transform = ParseTransform(c["transform"]);
    if (c.contains("mesh"))
        entity.mesh = ParseMesh(c["mesh"]);
    if (c.contains("terrain"))
        entity.terrain = ParseTerrain(c["terrain"]);
    if (c.contains("billboard"))
        entity.billboard = ParseBillboard(c["billboard"]);
    if (c.contains("light"))
        entity.light = ParseLight(c["light"]);
    if (c.contains("camera"))
        entity.camera = ParseCamera(c["camera"]);
    if (c.contains("skinned"))
        entity.skinned = ParseSkinned(c["skinned"]);
    // 角色复合资产（2026-12-03，四端一致性规则 23）：character 描述块
    if (c.contains("character") && c["character"].is_object()) {
        CharacterRefDesc cref;
        const auto &ch = c["character"];
        if (ch.contains("asset") && ch["asset"].is_string())
            cref.asset = ch["asset"].get<std::string>();
        if (ch.contains("startClip") && ch["startClip"].is_string())
            cref.startClip = ch["startClip"].get<std::string>();
        if (!cref.asset.empty())
            entity.character = cref;
    }
    if (c.contains("reflection_probe"))
        entity.reflectionProbe = ParseReflectionProbe(c["reflection_probe"]);
    if (c.contains("water"))
        entity.water = ParseWater(c["water"]);
    // 物理（2026-12-03 首段，四端一致性规则 23）：physics/collider 两个可选块
    if (c.contains("physics") && c["physics"].is_object())
        entity.physics = c["physics"].get<PhysicsDesc>();
    if (c.contains("collider") && c["collider"].is_object())
        entity.collider = c["collider"].get<ColliderDesc>();

    // 关系（实体层级，不在 components 中）
    if (j.contains("relationships") && j["relationships"].is_array()) {
        for (const auto &relJson : j["relationships"])
            entity.relationships.push_back(relJson.get<RelationshipDesc>());
    }

    // 子实体
    if (j.contains("children") && j["children"].is_array()) {
        for (const auto &childJson : j["children"])
            entity.children.push_back(ParseEntity(childJson));
    }

    return entity;
}

TransformDesc SceneLoader::ParseTransform(const nlohmann::json &j) {
    TransformDesc t;
    if (j.contains("position"))
        t.position = j["position"].get<std::vector<float>>();
    if (j.contains("rotation"))
        t.rotation = j["rotation"].get<std::vector<float>>();
    if (j.contains("scale"))
        t.scale = j["scale"].get<std::vector<float>>();
    // 剔除距离（四端一致性：TransformDesc 字段/to_json/ParseTransform/SceneTaskOrchestrator，规则 #23——
    // 此前遗漏导致 eDesc.transform.cullDistance 恒 0、距离剔除永不触发、路灯不剔除）
    if (j.contains("cullDistance") && j["cullDistance"].is_number())
        t.cullDistance = j["cullDistance"].get<float>();
    return t;
}

MeshDesc SceneLoader::ParseMesh(const nlohmann::json &j) {
    MeshDesc m;
    if (j.contains("geometry"))
        m.geometry = j["geometry"].get<std::string>();
    if (j.contains("materials") && j["materials"].is_array()) {
        m.materials = j["materials"].get<std::vector<std::string>>();
    }
    if (j.contains("receivesShadow"))
        m.receivesShadow = j["receivesShadow"].get<bool>();
    if (j.contains("castsShadow"))
        m.castsShadow = j["castsShadow"].get<bool>();
    return m;
}

TerrainDesc SceneLoader::ParseTerrain(const nlohmann::json &j) {
    TerrainDesc t;
    if (j.contains("heightmap"))
        t.heightmap = j["heightmap"].get<std::string>();
    if (j.contains("heightScale"))
        t.heightScale = j["heightScale"].get<float>();
    if (j.contains("albedo"))
        t.albedo = j["albedo"].get<std::string>();
    if (j.contains("normal"))
        t.normal = j["normal"].get<std::string>();
    return t;
}

BillboardDesc SceneLoader::ParseBillboard(const nlohmann::json &j) {
    BillboardDesc b;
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
    return b;
}

LightDesc SceneLoader::ParseLight(const nlohmann::json &j) {
    LightDesc l;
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
    return l;
}

CameraDesc SceneLoader::ParseCamera(const nlohmann::json &j) {
    CameraDesc c;
    if (j.contains("fov"))
        c.fov = j["fov"].get<float>();
    if (j.contains("nearPlane"))
        c.nearPlane = j["nearPlane"].get<float>();
    if (j.contains("farPlane"))
        c.farPlane = j["farPlane"].get<float>();
    if (j.contains("isMain"))
        c.isMain = j["isMain"].get<bool>();
    return c;
}

SkinnedDesc SceneLoader::ParseSkinned(const nlohmann::json &j) {
    SkinnedDesc s;
    if (j.contains("skeleton"))
        s.skeleton = j["skeleton"].get<std::string>();
    if (j.contains("animationClip"))
        s.animationClip = j["animationClip"].get<std::string>();
    return s;
}

ReflectionProbeDesc SceneLoader::ParseReflectionProbe(const nlohmann::json &j) {
    ReflectionProbeDesc r;
    if (j.contains("range"))
        r.range = j["range"].get<float>();
    if (j.contains("resolution"))
        r.resolution = j["resolution"].get<uint32_t>();
    return r;
}

WaterDesc SceneLoader::ParseWater(const nlohmann::json &j) {
    WaterDesc w;
    if (j.contains("amplitude"))
        w.amplitude = j["amplitude"].get<float>();
    if (j.contains("frequency"))
        w.frequency = j["frequency"].get<float>();
    if (j.contains("speed"))
        w.speed = j["speed"].get<float>();
    if (j.contains("direction"))
        w.direction = j["direction"].get<float>();
    return w;
}

} // namespace DX12Engine::Resource
