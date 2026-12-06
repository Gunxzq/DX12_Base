#include "CharacterLoader.h"

#include "Asset/IO/Loader/AnimLoader.h"
#include "Asset/IO/Loader/SkeletonLoader.h"
#include "Asset/Definitions/SerializationTypes.h" // Metadata 的 json 适配器
#include "Core/Vfs.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <unordered_map>
#include <unordered_set>

namespace DX12Engine::Resource {

namespace {

constexpr int kCharacterVersion = 4;
constexpr uint32_t kNoSkeleton = 0xFFFFFFFFu;

/// 引用归一化：相对本文件目录 → 虚拟绝对；带 scheme（procedural:// 等）原样保留
std::string ResolveRef(const std::string &raw, const std::string &baseDir) {
    if (raw.empty() || raw.find("://") != std::string::npos)
        return raw;
    return Core::Vfs::ResolveToVirtual(raw, baseDir);
}

void ResolveTextureSlots(MaterialTextureSlots &t, const std::string &baseDir) {
    auto fix = [&baseDir](std::string &p) {
        if (!p.empty())
            p = ResolveRef(p, baseDir);
    };
    fix(t.baseColor);
    fix(t.normal);
    fix(t.metallicRoughness);
    fix(t.ao);
    fix(t.emissive);
}

bool ReadJsonFile(const std::string &physicalPath, nlohmann::json &out, std::string &error, const char *what) {
    std::ifstream fin(physicalPath);
    if (!fin) {
        error = std::string("无法打开") + what + ": " + physicalPath;
        return false;
    }
    try {
        fin >> out;
    } catch (const std::exception &e) {
        error = std::string(what) + " JSON 解析失败: " + std::string(e.what());
        return false;
    }
    return true;
}

/// 材质值展开（内联定义 与 .mat 文件共用）：纹理路径相对 baseDir 归一化
bool BuildMaterialDesc(const nlohmann::json &jm, const std::string &baseDir, MaterialDesc &outDesc, std::string &error,
                       const std::string &where) {
    if (!jm.is_object()) {
        error = "材质项不是对象: " + where;
        return false;
    }
    try {
        outDesc = jm.get<MaterialDesc>();
    } catch (const std::exception &e) {
        error = "材质解析失败(" + where + "): " + std::string(e.what());
        return false;
    }
    // 兼容：schema 写 extraParams，MaterialDesc::from_json 读 "extra"
    if (jm.contains("extraParams"))
        outDesc.extraParams = jm["extraParams"];
    ResolveTextureSlots(outDesc.textures, baseDir);
    return true;
}

bool ReadIndex(const nlohmann::json &v, size_t limit, uint32_t &outIdx, std::string &error, const std::string &where) {
    if (!v.is_number_integer()) {
        error = where + " 必须是整数下标";
        return false;
    }
    const long long raw = v.get<long long>();
    if (raw < 0 || static_cast<size_t>(raw) >= limit) {
        error = where + " 下标 " + std::to_string(raw) + " 越界（表长 " + std::to_string(limit) + "）";
        return false;
    }
    outIdx = static_cast<uint32_t>(raw);
    return true;
}

bool ReadFloatN(const nlohmann::json &v, float *out, size_t n) {
    if (!v.is_array() || v.size() < n)
        return false;
    for (size_t i = 0; i < n; ++i)
        out[i] = v[i].get<float>();
    return true;
}

} // namespace

bool ParseCharacterFile(const std::string &charPath, CharacterDescription &out, std::string &error) {
    out = CharacterDescription{};
    error.clear();

    // ── 0) 读取 + 版本 + 旧格式拦截 ──────────────────────────────────────
    nlohmann::json j;
    if (!ReadJsonFile(charPath, j, error, "角色文件"))
        return false;

    if (!j.contains("version") || !j["version"].is_number_integer() ||
        j["version"].get<int>() != kCharacterVersion) {
        error = "角色文件版本必须是 " + std::to_string(kCharacterVersion) +
                "（v2/v3 旧写法请按 CharacterAsset.md §7.1 迁移）";
        return false;
    }

    const std::filesystem::path charFsPath(charPath);
    const std::string containerDir = charFsPath.parent_path().string();
    out.sourcePath = Core::Vfs::ToVirtual(charPath);
    out.name = j.value("name", charFsPath.stem().string());

    // ── metadata（所有资产必备块；缺键保留默认值，不报错）──
    if (j.contains("metadata")) {
        if (!j["metadata"].is_object()) {
            error = "'metadata' 必须是对象";
            return false;
        }
        try {
            out.metadata = j["metadata"].get<Metadata>();
        } catch (const std::exception &e) {
            error = "metadata 解析失败: " + std::string(e.what());
            return false;
        }
        if (out.name.empty() && !out.metadata.name.empty())
            out.name = out.metadata.name;
    }

    // 旧键拦截：任何一项出现即说明文件未迁移
    if (j.contains("materialPaths") || j.contains("materialSlots") || j.contains("geometry")) {
        error = "出现 v2/v3 旧键（materialPaths / materialSlots / geometry），请迁移到 v4 平表 + 下标";
        return false;
    }
    if (j.contains("mesh")) {
        error = "出现 v2 旧键 'mesh'，请迁移到 v4：meshes[] + parts[].mesh 下标";
        return false;
    }
    if (j.contains("materials") && !j["materials"].is_array()) {
        error = "v4 的 'materials' 必须是数组（平表）；v2/v3 的对象名字表已不再支持";
        return false;
    }

    // ── 1) meshes[]（GPU 二进制，保持路径）──────────────────────────────
    if (j.contains("meshes")) {
        if (!j["meshes"].is_array()) {
            error = "'meshes' 必须是数组";
            return false;
        }
        for (const auto &jm : j["meshes"]) {
            if (!jm.is_string() || jm.get<std::string>().empty()) {
                error = "'meshes' 存在空项或非字符串项";
                return false;
            }
            out.meshes.push_back(ResolveRef(jm.get<std::string>(), containerDir));
        }
    }

    // ── 2) skeletons[] + skeleton 下标（被引用那条展开内联）──────────────
    if (j.contains("skeletons")) {
        if (!j["skeletons"].is_array()) {
            error = "'skeletons' 必须是数组";
            return false;
        }
        for (const auto &js : j["skeletons"]) {
            if (!js.is_string() || js.get<std::string>().empty()) {
                error = "'skeletons' 存在空项或非字符串项";
                return false;
            }
            out.skeletons.push_back(ResolveRef(js.get<std::string>(), containerDir));
        }
    }
    if (j.contains("skeleton")) {
        if (out.skeletons.empty()) {
            error = "'skeleton' 给了下标但 'skeletons' 表为空";
            return false;
        }
        uint32_t idx = 0;
        if (!ReadIndex(j["skeleton"], out.skeletons.size(), idx, error, "'skeleton'"))
            return false;
        out.skeletonIndex = idx;

        // 展开内联骨架（值解析，纯 CPU）
        const std::string skelPhys = Core::Vfs::ResolveFromRoot(out.skeletons[idx]);
        std::string skelError;
        if (!ParseSkeletonFile(skelPhys, out.skeleton, skelError)) {
            error = "展开骨架失败（" + out.skeletons[idx] + "）: " + skelError;
            return false;
        }
    }

    // ── 3) materials[]（全部展开为值）──────────────────────────────────
    if (j.contains("materials")) {
        const auto &jmats = j["materials"];
        for (size_t i = 0; i < jmats.size(); ++i) {
            const auto &jm = jmats[i];
            const std::string where = "materials[" + std::to_string(i) + "]";
            if (!jm.is_object()) {
                error = where + " 不是对象";
                return false;
            }
            CharacterMaterial mat;
            if (jm.contains("path")) {
                // 引用形态：展开 .mat 值
                if (!jm["path"].is_string() || jm["path"].get<std::string>().empty()) {
                    error = where + ".path 必须是非空字符串";
                    return false;
                }
                if (jm.contains("shader")) {
                    error = where + " 同时出现 path 与 shader（双重真相）";
                    return false;
                }
                const std::string matVirtual = ResolveRef(jm["path"].get<std::string>(), containerDir);
                const std::string matPhys = Core::Vfs::ResolveFromRoot(matVirtual);
                nlohmann::json jmatFile;
                if (!ReadJsonFile(matPhys, jmatFile, error, "材质文件"))
                    return false;
                const std::string matDir = std::filesystem::path(matPhys).parent_path().string();
                if (!BuildMaterialDesc(jmatFile, matDir, mat.desc, error, matVirtual))
                    return false;
                mat.origin = CharacterMaterialOrigin::MatFile;
                mat.sourcePath = matVirtual;
            } else {
                // 内联形态：纹理路径相对 .character 自身目录
                if (!BuildMaterialDesc(jm, containerDir, mat.desc, error, where))
                    return false;
                mat.origin = CharacterMaterialOrigin::Inline;
            }
            out.materials.push_back(std::move(mat));
        }
    }

    // ── 4) parts[] ─────────────────────────────────────────────────────
    if (!j.contains("parts") || !j["parts"].is_array() || j["parts"].empty()) {
        error = "缺少必填字段 'parts'（非空数组）";
        return false;
    }

    const auto &jparts = j["parts"];
    std::unordered_set<std::string> partNames;
    std::unordered_map<std::string, std::unordered_set<uint32_t>> groupVariants;

    for (size_t i = 0; i < jparts.size(); ++i) {
        const auto &jp = jparts[i];
        const std::string where = "parts[" + std::to_string(i) + "]";
        if (!jp.is_object()) {
            error = where + " 不是对象";
            return false;
        }

        CharacterPart part;
        if (!jp.contains("name") || !jp["name"].is_string() || jp["name"].get<std::string>().empty()) {
            error = where + " 缺少 name";
            return false;
        }
        part.name = jp["name"].get<std::string>();
        if (!partNames.insert(part.name).second) {
            error = "部件名重复: " + part.name;
            return false;
        }

        if (!jp.contains("mesh")) {
            error = where + " 缺少 mesh 下标";
            return false;
        }
        if (!ReadIndex(jp["mesh"], out.meshes.size(), part.mesh, error, where + ".mesh"))
            return false;

        if (jp.contains("slots")) {
            if (!jp["slots"].is_array()) {
                error = where + ".slots 必须是整数数组";
                return false;
            }
            for (size_t si = 0; si < jp["slots"].size(); ++si) {
                uint32_t matIdx = 0;
                const std::string slotWhere = where + ".slots[" + std::to_string(si) + "]";
                if (!ReadIndex(jp["slots"][si], out.materials.size(), matIdx, error, slotWhere))
                    return false;
                part.materialSlots.push_back(matIdx);
            }
        }

        if (jp.contains("parent") && jp["parent"].is_string())
            part.parent = jp["parent"].get<std::string>();
        if (jp.contains("socket") && jp["socket"].is_string())
            part.socket = jp["socket"].get<std::string>();
        if (!part.parent.empty() && !part.socket.empty()) {
            error = where + " 同时出现 parent 与 socket（互斥）";
            return false;
        }
        if (i == 0) {
            if (!part.IsRoot()) {
                error = "parts[0] 必须是根部件（不得有 parent / socket）";
                return false;
            }
        } else if (!part.parent.empty()) {
            // parent 必须指向更靠前的已解析部件（装配一次成型）
            auto it = partNames.find(part.parent);
            if (it == partNames.end()) {
                error = where + ".parent 指向的部件不存在或不在其之前: " + part.parent;
                return false;
            }
        } else if (!part.socket.empty() && out.skeletonIndex == kNoSkeleton) {
            error = where + " 使用 socket 但没有骨架（非蒙皮角色不能挂骨骼）";
            return false;
        }

        if (jp.contains("group") && jp["group"].is_string())
            part.group = jp["group"].get<std::string>();
        if (jp.contains("variant") && jp["variant"].is_number_integer())
            part.variant = static_cast<uint32_t>(std::max(0, jp["variant"].get<int>()));
        if (!part.group.empty()) {
            if (!groupVariants[part.group].insert(part.variant).second) {
                error = "同组 variant 重复: group='" + part.group + "' variant=" + std::to_string(part.variant);
                return false;
            }
        }

        if (jp.contains("castsShadow") && jp["castsShadow"].is_boolean())
            part.castsShadow = jp["castsShadow"].get<bool>();
        if (jp.contains("receivesShadow") && jp["receivesShadow"].is_boolean())
            part.receivesShadow = jp["receivesShadow"].get<bool>();

        if (jp.contains("anchors")) {
            if (!jp["anchors"].is_array()) {
                error = where + ".anchors 必须是数组";
                return false;
            }
            std::unordered_set<std::string> anchorNames;
            for (size_t ai = 0; ai < jp["anchors"].size(); ++ai) {
                const auto &ja = jp["anchors"][ai];
                const std::string anchorWhere = where + ".anchors[" + std::to_string(ai) + "]";
                if (!ja.is_object()) {
                    error = anchorWhere + " 不是对象";
                    return false;
                }
                CharacterAnchor anchor;
                if (!ja.contains("name") || !ja["name"].is_string() || ja["name"].get<std::string>().empty()) {
                    error = anchorWhere + " 缺少 name";
                    return false;
                }
                anchor.name = ja["name"].get<std::string>();
                if (!anchorNames.insert(anchor.name).second) {
                    error = where + " 锚点名重复: " + anchor.name;
                    return false;
                }
                if (ja.contains("position"))
                    ReadFloatN(ja["position"], anchor.position, 3);
                if (ja.contains("rotation"))
                    ReadFloatN(ja["rotation"], anchor.rotation, 4);
                if (ja.contains("scale"))
                    ReadFloatN(ja["scale"], anchor.scale, 3);
                part.anchors.push_back(std::move(anchor));
            }
        }

        out.parts.push_back(std::move(part));
    }

    // ── 5) clips（全部展开内联；需要骨架 BoneNames 对齐通道）────────────
    if (j.contains("clips")) {
        if (!j["clips"].is_object()) {
            error = "'clips' 必须是对象（剪辑名 → .anim 路径）";
            return false;
        }
        const auto &jclips = j["clips"];
        if (!jclips.empty() && out.skeletonIndex == kNoSkeleton) {
            error = "存在剪辑但没有骨架（动画无骨架不可播放）";
            return false;
        }
        for (auto it = jclips.begin(); it != jclips.end(); ++it) {
            if (!it.value().is_string() || it.value().get<std::string>().empty()) {
                error = "clips['" + it.key() + "'] 必须是非空路径字符串";
                return false;
            }
            CharacterClip cc;
            cc.name = it.key();
            cc.sourcePath = ResolveRef(it.value().get<std::string>(), containerDir);

            const std::string clipPhys = Core::Vfs::ResolveFromRoot(cc.sourcePath);
            std::string clipError;
            if (!ParseAnimationFile(clipPhys, cc.clip, out.skeleton.BoneNames, clipError)) {
                error = "展开剪辑失败（clips['" + cc.name + "'] → " + cc.sourcePath + "）: " + clipError;
                return false;
            }
            out.clips.push_back(std::move(cc));
        }
    }

    // ── 6) defaultClip（不在键中则回退首项）─────────────────────────────
    if (j.contains("defaultClip") && j["defaultClip"].is_string())
        out.defaultClip = j["defaultClip"].get<std::string>();
    if (!out.defaultClip.empty() && !out.FindClip(out.defaultClip)) {
        out.defaultClip = out.clips.empty() ? std::string{} : out.clips.front().name;
    } else if (out.defaultClip.empty() && !out.clips.empty()) {
        out.defaultClip = out.clips.front().name;
    }

    return true;
}

} // namespace DX12Engine::Resource
