#include "ProbeBuilder.h"
#include "ECS/Core/Components.h"
#include "Math/BoundingVolume.h"
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Resource/Material/MaterialManager.h"
#include "Resource/Texture/TextureManager.h"

using namespace DX12Engine::ECS;
using namespace DX12Engine::Resource;

namespace DX12Engine::Renderer {

struct ProbeBatchKey {
    Resource::GeometryHandle geometry;
    uint32_t materialIdx;

    bool operator==(const ProbeBatchKey &other) const {
        return geometry.index == other.geometry.index && materialIdx == other.materialIdx;
    }
};

struct ProbeBatchKeyHash {
    size_t operator()(const ProbeBatchKey &key) const {
        return ((size_t)key.geometry.index << 32) ^ (key.materialIdx << 1);
    }
};

ProbeBuilder::ProbeBuilder(FrameResourceManager *frameResources, Resource::MaterialManager *materialManager,
                           Resource::TextureManager *textureManager)
    : m_frameResourceManager(frameResources), m_materialManager(materialManager), m_textureManager(textureManager) {}

/**
 * @brief  构建反射探针渲染项
 * @param probes 反射探针信息数组
 * @param probeCount 反射探针数量
 * @param registry ECS注册表
 * @param outputQueues 输出渲染队列数组，每个元素对应一个反射探针的渲染队列
 * @date 2026-06-26
 */
void ProbeBuilder::Build(const ProbeCaptureInfo *probes, uint32_t probeCount, ECS::Registry &registry,
                         TRenderQueue<OpaqueRenderItem> *outputQueues) {
    if (!probes || probeCount == 0)
        return;

    for (uint32_t p = 0; p < probeCount; ++p) {
        outputQueues[p].Clear();
    }

    auto view = registry.view<MeshComponent, TransformComponent>();

    for (uint32_t p = 0; p < probeCount; ++p) {
        const auto &probe = probes[p];
        auto &outQueue = outputQueues[p];

        DirectX::XMVECTOR probePos = DirectX::XMLoadFloat3(&probe.position);

        struct ProbeBatchEntry {
            std::vector<InstanceData> instances;
        };
        std::unordered_map<ProbeBatchKey, ProbeBatchEntry, ProbeBatchKeyHash> batches;

        for (auto entity : view) {
            auto *meshComp = registry.TryGetComponent<MeshComponent>(entity);
            if (!meshComp)
                continue;

            // LOD 选择（探针用最高精度）
            GeometryHandle geoHandle;
            if (m_lodSystem && meshComp->lodMeshHandle.IsValid()) {
                const auto *lodMesh = m_lodSystem->GetLODMesh(meshComp->lodMeshHandle);
                geoHandle = lodMesh ? lodMesh->GetHighestLOD() : GeometryHandle::Invalid();
            }
            if (!geoHandle.IsValid())
                continue;

            auto *transform = registry.TryGetComponent<TransformComponent>(entity);
            if (!transform)
                continue;

            // 探针 captureRange 剔除（用包围球距离判断）
            // 探针有自身的 capture 范围
            Math::BoundingSphere localSphere;
            std::visit(
                [&](const auto &bounds) {
                    using T = std::decay_t<decltype(bounds)>;
                    if constexpr (std::is_same_v<T, Math::BoundingSphere>)
                        localSphere = bounds;
                    else
                        localSphere = bounds.ToSphere();
                },
                meshComp->localBounds);

            DirectX::XMMATRIX world = transform->GetMatrix();
            DirectX::XMVECTOR worldCenter =
                DirectX::XMVector3Transform(DirectX::XMLoadFloat3(&localSphere.center), world);
            float scaleX = XMVectorGetX(XMVector3Length(world.r[0]));
            float scaleY = XMVectorGetX(XMVector3Length(world.r[1]));
            float scaleZ = XMVectorGetX(XMVector3Length(world.r[2]));
            float worldRadius = localSphere.radius * std::max({scaleX, scaleY, scaleZ});

            DirectX::XMVECTOR delta = DirectX::XMVectorSubtract(worldCenter, probePos);
            float distSq = XMVectorGetX(DirectX::XMVector3LengthSq(delta));
            float combined = probe.captureRange + worldRadius;
            if (distSq > combined * combined)
                continue;

            // §4.1b/c/d：材质槽位来自 RenderSlotComponent（首个有效槽；无槽位 fallback 无效句柄）
            uint32_t materialIdx = m_materialManager->GetGPUIndex(Resource::MaterialHandle::Invalid());
            if (auto *slotComp = registry.TryGetComponent<RenderSlotComponent>(entity)) {
                for (const auto &slot : slotComp->slots) {
                    if (slot.IsValid()) {
                        materialIdx = m_materialManager->GetGPUIndex(slot.material);
                        break;
                    }
                }
            }

            InstanceData instData = {};
            DirectX::XMMATRIX worldInvTranspose = DirectX::XMMatrixTranspose(DirectX::XMMatrixInverse(nullptr, world));
            DirectX::XMStoreFloat4x4(&instData.World, world);
            DirectX::XMStoreFloat4x4(&instData.WorldInvTranspose, worldInvTranspose);
            instData.ReceiveShadow = meshComp->receivesShadow ? 1 : 0;
            instData.ProbeIndex = probe.probeIndex;

            ProbeBatchKey key{geoHandle, materialIdx};
            batches[key].instances.push_back(instData);
        }

        for (auto &[key, entry] : batches) {
            auto &instances = entry.instances;
            D3D12_GPU_VIRTUAL_ADDRESS instanceBuffer = m_frameResourceManager->Allocate(
                "Instance", instances.data(), static_cast<uint32_t>(instances.size() * sizeof(InstanceData)));

            OpaqueRenderItem item = OpaqueRenderItem::Create(key.geometry, key.materialIdx, instanceBuffer,
                                                             (uint32_t)instances.size(), probe.probeIndex);
            outQueue.Add(item);
        }
    }
}

} // namespace DX12Engine::Renderer
