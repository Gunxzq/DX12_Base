#include "SkeletonLoader.h"

#include "Asset/Definitions/SerializationTypes.h" // Metadata 的 json 适配器
#include "Core/Vfs.h"                             // 路径解析（虚拟绝对 / 物理绝对 → 物理）

#include <fstream>
#include <nlohmann/json.hpp>
#include <unordered_set>

namespace DX12Engine::Resource {

namespace {

constexpr int kMinSupportedVersion = 1;
constexpr int kMaxSupportedVersion = 2;

} // namespace

bool ParseSkeletonFile(const std::string &skeletonPath, SkeletonData &outData, std::string &error) {
    std::ifstream fin(skeletonPath);
    if (!fin) {
        error = "无法打开骨架文件: " + skeletonPath;
        return false;
    }

    nlohmann::json j;
    try {
        fin >> j;
    } catch (const std::exception &e) {
        error = "骨架 JSON 解析失败: " + std::string(e.what());
        return false;
    }

    // ── 版本（缺省 = 1；超范围直接拒绝，不静默降级）──
    int version = 1;
    if (j.contains("version") && j["version"].is_number_integer())
        version = j["version"].get<int>();
    if (version < kMinSupportedVersion || version > kMaxSupportedVersion) {
        error = "不支持的骨架版本 " + std::to_string(version) + "（支持 " +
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
            outData.metadata = j["metadata"].get<Metadata>();
        } catch (const std::exception &e) {
            error = "metadata 解析失败: " + std::string(e.what());
            return false;
        }
    }

    // ── bones ──
    if (!j.contains("bones") || !j["bones"].is_array() || j["bones"].empty()) {
        error = "缺少必填字段 'bones'（非空数组）";
        return false;
    }
    const auto &jBones = j["bones"];
    const size_t numBones = jBones.size();

    if (j.contains("boneCount") && j["boneCount"].is_number_integer() &&
        static_cast<size_t>(j["boneCount"].get<int>()) != numBones) {
        error = "boneCount(" + std::to_string(j["boneCount"].get<int>()) + ") 与 bones 长度(" +
                std::to_string(numBones) + ") 不一致";
        return false;
    }

    outData.BoneHierarchy.assign(numBones, -1);
    outData.BoneOffsets.assign(numBones, DirectX::XMFLOAT4X4{});
    outData.BoneNames.assign(numBones, std::string{});

    std::vector<DirectX::XMFLOAT4X4> localMatrices(numBones);
    std::unordered_set<std::string> boneNameSet;

    for (size_t i = 0; i < numBones; ++i) {
        const auto &jb = jBones[i];
        if (!jb.is_object()) {
            error = "bones[" + std::to_string(i) + "] 不是对象";
            return false;
        }

        // index（可选；给了就必须等于自身下标）
        if (jb.contains("index") && jb["index"].is_number_integer() &&
            jb["index"].get<int>() != static_cast<int>(i)) {
            error = "bones[" + std::to_string(i) + "].index 与数组下标不一致";
            return false;
        }

        // name（必填、唯一）
        if (!jb.contains("name") || !jb["name"].is_string() || jb["name"].get<std::string>().empty()) {
            error = "bones[" + std::to_string(i) + "] 缺少 name";
            return false;
        }
        outData.BoneNames[i] = jb["name"].get<std::string>();
        if (!boneNameSet.insert(outData.BoneNames[i]).second) {
            error = "骨骼名重复: " + outData.BoneNames[i];
            return false;
        }

        // parent（正式）/ parentIndex（历史）
        int parent = -1;
        if (jb.contains("parent") && jb["parent"].is_number_integer())
            parent = jb["parent"].get<int>();
        else if (jb.contains("parentIndex") && jb["parentIndex"].is_number_integer())
            parent = jb["parentIndex"].get<int>();
        if (parent < -1 || parent >= static_cast<int>(i)) {
            error = "bones[" + std::to_string(i) + "].parent(" + std::to_string(parent) +
                    ") 越界（要求 -1 ≤ parent < " + std::to_string(i) + "）";
            return false;
        }
        outData.BoneHierarchy[i] = parent;

        DirectX::XMFLOAT3 pos = {0.0f, 0.0f, 0.0f};
        DirectX::XMFLOAT4 rot = {0.0f, 0.0f, 0.0f, 1.0f};
        DirectX::XMFLOAT3 scl = {1.0f, 1.0f, 1.0f};
        if (jb.contains("position") && jb["position"].is_array() && jb["position"].size() >= 3) {
            pos.x = jb["position"][0].get<float>();
            pos.y = jb["position"][1].get<float>();
            pos.z = jb["position"][2].get<float>();
        }
        if (jb.contains("rotation") && jb["rotation"].is_array() && jb["rotation"].size() >= 4) {
            rot.x = jb["rotation"][0].get<float>();
            rot.y = jb["rotation"][1].get<float>();
            rot.z = jb["rotation"][2].get<float>();
            rot.w = jb["rotation"][3].get<float>();
        }
        if (jb.contains("scale") && jb["scale"].is_array() && jb["scale"].size() >= 3) {
            scl.x = jb["scale"][0].get<float>();
            scl.y = jb["scale"][1].get<float>();
            scl.z = jb["scale"][2].get<float>();
        }

        DirectX::XMVECTOR S = DirectX::XMLoadFloat3(&scl);
        DirectX::XMVECTOR P = DirectX::XMLoadFloat3(&pos);
        DirectX::XMVECTOR Q = DirectX::XMLoadFloat4(&rot);
        DirectX::XMVECTOR zero = DirectX::XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f);
        DirectX::XMStoreFloat4x4(&localMatrices[i], DirectX::XMMatrixAffineTransformation(S, zero, Q, P));
    }

    // ── 绑定姿势世界矩阵：world[i] = local[i] × world[parent]（行主序 post-multiply）──
    std::vector<DirectX::XMFLOAT4X4> worldMatrices(numBones);
    for (size_t i = 0; i < numBones; ++i) {
        DirectX::XMMATRIX world = DirectX::XMLoadFloat4x4(&localMatrices[i]);
        const int parent = outData.BoneHierarchy[i];
        if (parent >= 0 && parent < static_cast<int>(i)) { // 文件按深度优先顺序，父索引必小于子
            DirectX::XMMATRIX parentWorld = DirectX::XMLoadFloat4x4(&worldMatrices[parent]);
            world = DirectX::XMMatrixMultiply(world, parentWorld);
        }
        DirectX::XMStoreFloat4x4(&worldMatrices[i], world);
    }

    // ── BoneOffsets = inverse(rest pose world) ──
    for (size_t i = 0; i < numBones; ++i) {
        DirectX::XMMATRIX world = DirectX::XMLoadFloat4x4(&worldMatrices[i]);
        DirectX::XMVECTOR det;
        DirectX::XMMATRIX inv = DirectX::XMMatrixInverse(&det, world);
        DirectX::XMStoreFloat4x4(&outData.BoneOffsets[i], inv);
    }

    // ── sockets（可选；缺省空。容忍 v1 文件携带，不因版本拒绝）──
    outData.Sockets.clear();
    if (j.contains("sockets")) {
        if (!j["sockets"].is_array()) {
            error = "'sockets' 必须是数组";
            return false;
        }
        std::unordered_set<std::string> socketNameSet;
        for (size_t si = 0; si < j["sockets"].size(); ++si) {
            const auto &js = j["sockets"][si];
            const std::string at = "sockets[" + std::to_string(si) + "]";
            if (!js.is_object()) {
                error = at + " 不是对象";
                return false;
            }

            SocketDesc sd;
            if (!js.contains("name") || !js["name"].is_string() || js["name"].get<std::string>().empty()) {
                error = at + " 缺少 name";
                return false;
            }
            sd.Name = js["name"].get<std::string>();
            if (!socketNameSet.insert(sd.Name).second) {
                error = "锚点名重复: " + sd.Name;
                return false;
            }

            if (js.contains("bone") && js["bone"].is_string())
                sd.Bone = js["bone"].get<std::string>();
            if (!sd.Bone.empty() && boneNameSet.find(sd.Bone) == boneNameSet.end()) {
                error = at + " 的父骨骼不存在: " + sd.Bone;
                return false;
            }

            if (js.contains("position") && js["position"].is_array() && js["position"].size() >= 3) {
                sd.Position = {js["position"][0].get<float>(), js["position"][1].get<float>(),
                               js["position"][2].get<float>()};
            }
            if (js.contains("rotation") && js["rotation"].is_array() && js["rotation"].size() >= 4) {
                sd.Rotation = {js["rotation"][0].get<float>(), js["rotation"][1].get<float>(),
                               js["rotation"][2].get<float>(), js["rotation"][3].get<float>()};
            }
            if (js.contains("scale") && js["scale"].is_array() && js["scale"].size() >= 3) {
                sd.Scale = {js["scale"][0].get<float>(), js["scale"][1].get<float>(),
                            js["scale"][2].get<float>()};
            }

            outData.Sockets.push_back(std::move(sd));
        }
    }

    return true;
}

bool LoadSkeletonFile(const std::string &skeletonPath, SkeletonData &outData, std::string &error) {
    const std::string resolvedPath = DX12Engine::Core::Vfs::ResolveFromRoot(skeletonPath);
    return ParseSkeletonFile(resolvedPath, outData, error);
}

} // namespace DX12Engine::Resource
