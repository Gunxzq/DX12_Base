#include "CharacterLoader.h"

#include "Core/Vfs.h" // 容器内引用展开（相对 .character 自身目录）
#include <filesystem>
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

    // ── mesh（必填；City 口径：字符串 或 对象{geometry, materials[], receivesShadow, castsShadow}）──
    std::string meshGeometry;
    std::vector<std::string> materialKeys;
    if (j.contains("mesh")) {
        const auto &m = j["mesh"];
        if (m.is_string()) {
            meshGeometry = m.get<std::string>();
        } else if (m.is_object()) {
            if (m.contains("geometry") && m["geometry"].is_string())
                meshGeometry = m["geometry"].get<std::string>();
            if (m.contains("materials") && m["materials"].is_array()) {
                for (const auto &k : m["materials"])
                    if (k.is_string())
                        materialKeys.push_back(k.get<std::string>());
            }
            if (m.contains("receivesShadow") && m["receivesShadow"].is_boolean())
                out.receivesShadow = m["receivesShadow"].get<bool>();
            if (m.contains("castsShadow") && m["castsShadow"].is_boolean())
                out.castsShadow = m["castsShadow"].get<bool>();
        }
    }
    if (meshGeometry.empty()) {
        out.error = "Missing required field 'mesh'（字符串路径或含 geometry 的对象）";
        return false;
    }
    out.dependencies.push_back({meshGeometry, AssetType::Mesh, -1});

    // ── skeleton（必填） ──
    if (!j.contains("skeleton") || !j["skeleton"].is_string()) {
        out.error = "Missing required field 'skeleton'";
        return false;
    }
    out.dependencies.push_back({j["skeleton"].get<std::string>(), AssetType::Skeleton, -1});

    // ── materials（2026-12-04 按 City 口径）──
    //   A) 对象 map（City 写法）：键 = `mesh.materials` 里的名字，值为内联定义 →
    //      按 `mesh.materials` 顺序产出 Material 依赖，并携带内联 MaterialDesc（**无 .mat 文件 IO**）。
    //   B) 数组（旧写法）：["x.mat", ...]，按路径加载。
    if (j.contains("materials")) {
        const auto &mats = j["materials"];
        if (mats.is_array()) {
            int slot = 0;
            for (const auto &m : mats) {
                if (m.is_string())
                    out.dependencies.push_back({m.get<std::string>(), AssetType::Material, slot++});
                else
                    slot++;
            }
        } else if (mats.is_object()) {
            int slot = 0;
            for (const auto &key : materialKeys) {
                CharacterDependency dep;
                dep.type = AssetType::Material;
                dep.materialSlot = slot++;
                auto it = mats.find(key);
                if (it != mats.end() && it->is_object()) {
                    auto desc = std::make_shared<MaterialDesc>();
                    try {
                        *desc = it->get<MaterialDesc>();
                    } catch (const std::exception &e) {
                        out.error = "内联材质 '" + key + "' 解析失败: " + e.what();
                        return false;
                    }
                    dep.inlineMaterial = std::move(desc);
                } else {
                    dep.path = key; // 无内联定义 → 交给上层按路径解析
                }
                out.dependencies.push_back(std::move(dep));
            }
            // 兼容未迁移文件：materials 为对象但材质写的是 materialPaths
            if (materialKeys.empty() && j.contains("materialPaths") && j["materialPaths"].is_array()) {
                int slot2 = 0;
                for (const auto &p : j["materialPaths"]) {
                    if (p.is_string())
                        out.dependencies.push_back({p.get<std::string>(), AssetType::Material, slot2++});
                    else
                        slot2++;
                }
            }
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

    // ── 路径展开（2026-12-05 解析下沉）──
    //   `.character` 内部引用**相对该文件自身目录**（文件自描述，见 Schemas/character.schema.json）；
    //   解析属**资产管线**，编排器 / 装配层不再处理目录。内联材质的纹理槽一并展开，
    //   保证与 `CharacterTaskOrchestrator::Compose` 产出的纹理依赖表路径同形态。
    const std::string containerDir = std::filesystem::path(charPath).parent_path().string();
    if (!containerDir.empty()) {
        auto expand = [&containerDir](std::string &p) {
            if (p.empty() || p.find("://") != std::string::npos)
                return;
            // 归一化为**虚拟绝对路径**（/Content/...），与场景解析器同一口径
            p = DX12Engine::Core::Vfs::ResolveToVirtual(p, containerDir);
        };
        for (auto &dep : out.dependencies) {
            expand(dep.path);
            if (dep.inlineMaterial) {
                expand(dep.inlineMaterial->textures.baseColor);
                expand(dep.inlineMaterial->textures.normal);
                expand(dep.inlineMaterial->textures.metallicRoughness);
                expand(dep.inlineMaterial->textures.ao);
                expand(dep.inlineMaterial->textures.emissive);
            }
        }
    }

    out.valid = true;
    return true;
}

} // namespace DX12Engine::Resource
