#include "CharacterLoader.h"

#include <fstream>
#include <nlohmann/json.hpp>

namespace DX12Engine::Resource {

bool ParseCharacterFile(const std::string &charPath, CharacterParseResult &out) {
    std::ifstream fin(charPath);
    if (!fin) {
        out.error = "Cannot open file: " + charPath;
        return false;
    }

    nlohmann::json j;
    try {
        fin >> j;
    } catch (const std::exception &e) {
        out.error = "JSON parse failed: " + std::string(e.what());
        return false;
    }

    // ── mesh（必填） ──
    if (!j.contains("mesh") || !j["mesh"].is_string()) {
        out.error = "Missing required field 'mesh'";
        return false;
    }
    out.dependencies.push_back({j["mesh"].get<std::string>(), AssetType::Mesh, -1});

    // ── skeleton（必填） ──
    if (!j.contains("skeleton") || !j["skeleton"].is_string()) {
        out.error = "Missing required field 'skeleton'";
        return false;
    }
    out.dependencies.push_back({j["skeleton"].get<std::string>(), AssetType::Skeleton, -1});

    // ── materials[]（可选；材质槽，与 SubMesh 一一对应） ──
    if (j.contains("materials") && j["materials"].is_array()) {
        int slot = 0;
        for (const auto &m : j["materials"]) {
            if (m.is_string())
                out.dependencies.push_back({m.get<std::string>(), AssetType::Material, slot++});
            // 非字符串（如 null 槽位）跳过，槽位序号仍递增
            else
                slot++;
        }
    }

    // ── clips{}（可选；名字 → .anim 路径） ──
    if (j.contains("clips") && j["clips"].is_object()) {
        for (auto &[name, path] : j["clips"].items()) {
            if (!path.is_string())
                continue;
            out.dependencies.push_back({path.get<std::string>(), AssetType::Animation, -1});
            out.clipNames.push_back(name);
        }
    }

    // ── defaultClip（可选；clips 键） ──
    if (j.contains("defaultClip") && j["defaultClip"].is_string())
        out.defaultClip = j["defaultClip"].get<std::string>();

    out.valid = true;
    return true;
}

} // namespace DX12Engine::Resource
