#include "Core/EditorSnapshot.h"

#include "Renderer/Scene/LightManager/LightManager.h" // 环境光以 LightManager 运行期值为准
#include <fstream>
#include <nlohmann/json.hpp>
#include <system_error>

// 注：本文件是 P1 从 `SceneEditor.cpp` 整体搬来的实现（原 `SceneEditor::SceneSnapshot::SaveTo/LoadFrom`）。
//   要求：**磁盘格式逐字节不变**，已有 `Content/Cache/Editor/` 下的快照可直接读取。

bool EditorSnapshot::SaveTo(const std::filesystem::path &path) const {
    nlohmann::json j;

    // skybox
    if (!skybox.texture.empty()) {
        nlohmann::json sb;
        sb["texture"] = skybox.texture;
        if (!skybox.geometry.empty())
            sb["geometry"] = skybox.geometry;
        if (skybox.color.size() >= 4)
            sb["color"] = {skybox.color[0], skybox.color[1], skybox.color[2], skybox.color[3]};
        j["skybox"] = std::move(sb);
    }

    // environment（2026-12-03 单向数据流）：环境光以 **LightManager 运行期值** 为准导出，
    //   而不是读场景描述里的旧值——否则"改了环境光却不保存/保存旧值"。
    {
        const auto &ambient = DX12Engine::Renderer::LightManager::GetInstance().GetAmbientLight();
        nlohmann::json env;
        env["ambientLight"] = {ambient.x, ambient.y, ambient.z, ambient.w};
        j["environment"] = std::move(env);
    }

    // camera
    nlohmann::json cam;
    cam["position"] = {cameraPosition.x, cameraPosition.y, cameraPosition.z};
    cam["forward"] = {cameraForward.x, cameraForward.y, cameraForward.z};
    j["camera"] = std::move(cam);

    // hierarchy (parentMap)
    if (!parentMap.empty()) {
        nlohmann::json pm;
        for (auto &[entityId, parentId] : parentMap)
            pm[entityId] = parentId;
        nlohmann::json hier;
        hier["parentMap"] = std::move(pm);
        j["hierarchy"] = std::move(hier);
    }

    // selection
    if (selectedEntity != 0) {
        j["selection"] = selectedEntity;
    }

    // entityDescs — 暂不序列化（由 .scene.json 提供完整数据）

    // dependencies
    if (!dependencies.meshes.empty() || !dependencies.textures.empty()) {
        nlohmann::json deps;
        if (!dependencies.meshes.empty())
            deps["meshes"] = dependencies.meshes;
        if (!dependencies.textures.empty())
            deps["textures"] = dependencies.textures;
        j["dependencies"] = std::move(deps);
    }

    // baseURL
    if (!baseURL.empty())
        j["baseURL"] = baseURL;

    // 原子写入
    std::string tmpPath = path.string() + ".tmp";
    {
        std::ofstream ofs(tmpPath);
        if (!ofs.is_open())
            return false;
        ofs << j.dump(2);
        ofs.close();
    }
    std::error_code ec;
    std::filesystem::rename(tmpPath, path, ec);
    return !ec;
}

bool EditorSnapshot::LoadFrom(const std::filesystem::path &path) {
    std::ifstream ifs(path);
    if (!ifs.is_open())
        return false;

    nlohmann::json j;
    try {
        ifs >> j;
    } catch (const nlohmann::json::parse_error &) {
        return false;
    }

    // skybox
    if (j.contains("skybox") && j["skybox"].is_object()) {
        auto &sb = j["skybox"];
        if (sb.contains("texture") && sb["texture"].is_string())
            skybox.texture = sb["texture"].get<std::string>();
        if (sb.contains("geometry") && sb["geometry"].is_string())
            skybox.geometry = sb["geometry"].get<std::string>();
        if (sb.contains("color") && sb["color"].is_array() && sb["color"].size() >= 4)
            skybox.color = {sb["color"][0].get<float>(), sb["color"][1].get<float>(), sb["color"][2].get<float>(),
                            sb["color"][3].get<float>()};
    }

    // environment
    if (j.contains("environment") && j["environment"].is_object()) {
        auto &env = j["environment"];
        if (env.contains("ambientLight") && env["ambientLight"].is_array())
            environment.ambientLight = env["ambientLight"].get<std::vector<float>>();
    }

    // camera
    if (j.contains("camera") && j["camera"].is_object()) {
        auto &cj = j["camera"];
        if (cj.contains("position") && cj["position"].is_array() && cj["position"].size() >= 3) {
            cameraPosition.x = cj["position"][0].get<float>();
            cameraPosition.y = cj["position"][1].get<float>();
            cameraPosition.z = cj["position"][2].get<float>();
        }
        if (cj.contains("forward") && cj["forward"].is_array() && cj["forward"].size() >= 3) {
            cameraForward.x = cj["forward"][0].get<float>();
            cameraForward.y = cj["forward"][1].get<float>();
            cameraForward.z = cj["forward"][2].get<float>();
        }
    }

    // hierarchy
    if (j.contains("hierarchy") && j["hierarchy"].is_object()) {
        auto &hj = j["hierarchy"];
        if (hj.contains("parentMap") && hj["parentMap"].is_object()) {
            for (auto &[entityId, parentId] : hj["parentMap"].items()) {
                if (parentId.is_string())
                    parentMap[entityId] = parentId.get<std::string>();
            }
        }
    }

    // selection
    if (j.contains("selection") && j["selection"].is_number_unsigned())
        selectedEntity = j["selection"].get<uint64_t>();

    // dependencies
    if (j.contains("dependencies") && j["dependencies"].is_object()) {
        auto &dj = j["dependencies"];
        if (dj.contains("meshes") && dj["meshes"].is_object())
            dependencies.meshes = dj["meshes"].get<std::unordered_map<std::string, std::string>>();
        if (dj.contains("textures") && dj["textures"].is_object())
            dependencies.textures = dj["textures"].get<std::unordered_map<std::string, std::string>>();
    }

    // baseURL
    if (j.contains("baseURL") && j["baseURL"].is_string())
        baseURL = j["baseURL"].get<std::string>();

    return true;
}
