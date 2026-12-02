#include "AnimLoader.h"
#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>
#include <unordered_map>

namespace DX12Engine::Resource {

namespace {

/// 通道名 → 骨骼索引的哈希表（一次性构建，名字匹配用）
std::unordered_map<std::string, uint32_t> BuildBoneIndexMap(const std::vector<std::string> &boneNames) {
    std::unordered_map<std::string, uint32_t> map;
    map.reserve(boneNames.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(boneNames.size()); ++i)
        map[boneNames[i]] = i;
    return map;
}

} // namespace

bool ParseAnimFile(const std::string &animPath, AnimationClip &outClip,
                   const std::vector<std::string> &boneNames) {
    std::ifstream fin(animPath);
    if (!fin)
        return false;

    nlohmann::json j;
    try {
        fin >> j;
    } catch (const std::exception &) {
        return false;
    }

    if (!j.contains("channels") || !j["channels"].is_array())
        return false;

    const auto &jChannels = j["channels"];
    if (jChannels.empty())
        return false;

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

    return matchedChannels > 0;
}

} // namespace DX12Engine::Resource
