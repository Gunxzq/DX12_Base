#include "AnimLoader.h"

#include "Asset/Definitions/SerializationTypes.h" // Metadata 的 json 适配器
#include "Core/Vfs.h"                             // 路径解析（虚拟绝对 / 物理绝对 → 物理）

#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>
#include <unordered_map>

namespace DX12Engine::Resource {

namespace {

constexpr int kMinSupportedVersion = 1;
constexpr int kMaxSupportedVersion = 1;

/// 通道名 → 骨骼索引的哈希表（一次性构建，名字匹配用）
std::unordered_map<std::string, uint32_t> BuildBoneIndexMap(const std::vector<std::string> &boneNames) {
    std::unordered_map<std::string, uint32_t> map;
    map.reserve(boneNames.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(boneNames.size()); ++i)
        map[boneNames[i]] = i;
    return map;
}

} // namespace

bool ParseAnimationFile(const std::string &animPath, AnimationClip &outClip,
                        const std::vector<std::string> &boneNames, std::string &error) {
    std::ifstream fin(animPath);
    if (!fin) {
        error = "无法打开剪辑文件: " + animPath;
        return false;
    }

    nlohmann::json j;
    try {
        fin >> j;
    } catch (const std::exception &e) {
        error = "剪辑 JSON 解析失败: " + std::string(e.what());
        return false;
    }

    // ── 版本（缺省 = 1；超范围直接拒绝，不静默降级）──
    int version = 1;
    if (j.contains("version") && j["version"].is_number_integer())
        version = j["version"].get<int>();
    if (version < kMinSupportedVersion || version > kMaxSupportedVersion) {
        error = "不支持的剪辑版本 " + std::to_string(version) + "（支持 " +
                std::to_string(kMinSupportedVersion) + "~" + std::to_string(kMaxSupportedVersion) + "）";
        return false;
    }

    // ── metadata（所有资产必备块；缺键保留默认值，不报错）──
    if (j.contains("metadata")) {
        if (!j["metadata"].is_object()) {
            error = "'metadata' 必须是对象";
            return false;
        }
        try {
            outClip.metadata = j["metadata"].get<Metadata>();
        } catch (const std::exception &e) {
            error = "metadata 解析失败: " + std::string(e.what());
            return false;
        }
    }

    if (!j.contains("channels") || !j["channels"].is_array()) {
        error = "缺少必填字段 'channels'（数组）";
        return false;
    }
    const auto &jChannels = j["channels"];
    if (jChannels.empty()) {
        error = "'channels' 为空";
        return false;
    }
    if (boneNames.empty()) {
        error = "骨架骨骼名为空，无法对齐剪辑通道";
        return false;
    }

    // 输出对齐到骨骼数（未匹配通道留空 → 插值回退恒等矩阵）
    outClip.BoneAnimations.assign(boneNames.size(), BoneAnimation{});
    const auto boneIndexMap = BuildBoneIndexMap(boneNames);

    uint32_t matchedChannels = 0;
    for (const auto &jc : jChannels) {
        if (!jc.is_object())
            continue;
        if (!jc.contains("bone") || !jc["bone"].is_string())
            continue;
        if (!jc.contains("keyframes") || !jc["keyframes"].is_array())
            continue;

        const std::string boneName = jc["bone"].get<std::string>();
        auto it = boneIndexMap.find(boneName);
        if (it == boneIndexMap.end())
            continue; // 骨架/动画版本不匹配，丢弃该通道

        BoneAnimation &boneAnim = outClip.BoneAnimations[it->second];
        const auto &jKeys = jc["keyframes"];

        for (const auto &jk : jKeys) {
            if (!jk.is_object())
                continue;

            Keyframe kf;
            if (jk.contains("t") && jk["t"].is_number())
                kf.TimePos = jk["t"].get<float>();

            if (jk.contains("position") && jk["position"].is_array() && jk["position"].size() >= 3) {
                kf.Translation.x = jk["position"][0].get<float>();
                kf.Translation.y = jk["position"][1].get<float>();
                kf.Translation.z = jk["position"][2].get<float>();
            }
            if (jk.contains("rotation") && jk["rotation"].is_array() && jk["rotation"].size() >= 4) {
                kf.RotationQuat.x = jk["rotation"][0].get<float>();
                kf.RotationQuat.y = jk["rotation"][1].get<float>();
                kf.RotationQuat.z = jk["rotation"][2].get<float>();
                kf.RotationQuat.w = jk["rotation"][3].get<float>();
            }
            if (jk.contains("scale") && jk["scale"].is_array() && jk["scale"].size() >= 3) {
                kf.Scale.x = jk["scale"][0].get<float>();
                kf.Scale.y = jk["scale"][1].get<float>();
                kf.Scale.z = jk["scale"][2].get<float>();
            }

            boneAnim.Keyframes.push_back(kf);
        }

        // 键帧按时间排序（.anim 规范要求升序，防御性排序）
        std::sort(boneAnim.Keyframes.begin(), boneAnim.Keyframes.end(),
                  [](const Keyframe &a, const Keyframe &b) { return a.TimePos < b.TimePos; });
        ++matchedChannels;
    }

    if (matchedChannels == 0) {
        error = "没有任何通道的骨骼名匹配骨架（骨架与剪辑版本可能不一致）";
        return false;
    }

    return true;
}

bool LoadAnimationFile(const std::string &animPath, const std::vector<std::string> &boneNames, AnimationClip &outClip,
                       std::string &error) {
    const std::string resolvedPath = DX12Engine::Core::Vfs::ResolveFromRoot(animPath);
    return ParseAnimationFile(resolvedPath, outClip, boneNames, error);
}

} // namespace DX12Engine::Resource
