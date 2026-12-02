#include "SkeletonLoader.h"
#include <fstream>
#include <nlohmann/json.hpp>

namespace DX12Engine::Resource {

bool ParseBoneFile(const std::string &bonePath, SkeletonData &outData) {
    std::ifstream fin(bonePath);
    if (!fin) {
        return false;
    }

    nlohmann::json j;
    try {
        fin >> j;
    } catch (const std::exception &) {
        return false;
    }

    if (!j.contains("bones") || !j["bones"].is_array()) {
        return false;
    }

    const auto &jBones = j["bones"];
    if (jBones.empty()) {
        return false;
    }

    const size_t numBones = jBones.size();
    outData.BoneHierarchy.resize(numBones);
    outData.BoneOffsets.resize(numBones);
    outData.BoneNames.resize(numBones);

    // 读取骨骼名 + 父子层级 + 局部 TRS
    std::vector<DirectX::XMFLOAT4X4> localMatrices(numBones);

    for (size_t i = 0; i < numBones; ++i) {
        const auto &jb = jBones[i];

        if (jb.contains("name") && jb["name"].is_string())
            outData.BoneNames[i] = jb["name"].get<std::string>();

        int parent = -1;
        if (jb.contains("parentIndex") && jb["parentIndex"].is_number_integer())
            parent = jb["parentIndex"].get<int>();
        else if (jb.contains("parent") && jb["parent"].is_number_integer())
            parent = jb["parent"].get<int>();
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

    // 绑定姿势世界矩阵：world[i] = local[i] × world[parent]（行主序 post-multiply，
    // 与 SkeletonData::GetFinalTransforms 的 toRoot = toParent × parentToRoot 一致）
    std::vector<DirectX::XMFLOAT4X4> worldMatrices(numBones);
    for (size_t i = 0; i < numBones; ++i) {
        DirectX::XMMATRIX world = DirectX::XMLoadFloat4x4(&localMatrices[i]);
        int parent = outData.BoneHierarchy[i];
        if (parent >= 0 && parent < static_cast<int>(i)) { // 文件按深度优先顺序，父索引必小于子
            DirectX::XMMATRIX parentWorld = DirectX::XMLoadFloat4x4(&worldMatrices[parent]);
            world = DirectX::XMMatrixMultiply(world, parentWorld);
        }
        DirectX::XMStoreFloat4x4(&worldMatrices[i], world);
    }

    // BoneOffsets = inverse(rest pose world)
    for (size_t i = 0; i < numBones; ++i) {
        DirectX::XMMATRIX world = DirectX::XMLoadFloat4x4(&worldMatrices[i]);
        DirectX::XMVECTOR det;
        DirectX::XMMATRIX inv = DirectX::XMMatrixInverse(&det, world);
        DirectX::XMStoreFloat4x4(&outData.BoneOffsets[i], inv);
    }

    return true;
}

} // namespace DX12Engine::Resource
