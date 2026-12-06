#include "WaterRenderItemBuilder.h"
#include "ECS/Core/Components.h"
#include "Logger/Logger.h"
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Resource/Material/MaterialManager.h"
#include "Renderer/World/Scene/CameraManager.h"
#include "Resource/Geometry/TriangleMesh.h"
#include "Resource/GpuResourceManager.h"
#include "Resource/Manager/GeometryResourceManager.h"
#include <DirectXMath.h>

using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;
using namespace DX12Engine::ECS;

namespace DX12Engine::Renderer {

WaterRenderItemBuilder::WaterRenderItemBuilder(FrameResourceManager *frameResources, MaterialManager *materialManager,
                                               World::CameraManager *cameraManager)
    : m_frameResourceManager(frameResources), m_materialManager(materialManager), m_cameraManager(cameraManager) {}

void WaterRenderItemBuilder::BuildTyped(ECS::Registry &registry, TRenderQueue<WaterRenderItem> &outQueue) {
    outQueue.Clear();

    if (!m_cache || !m_frustum)
        return;

    m_cache->ForEachBucket("water", [&](Renderer::ShaderType, const RenderSlotCache::Bucket &bucket) {
        for (const RenderSlotCache::Entry *entryPtr : bucket) {
            const auto &entry = *entryPtr;
            auto *meshComp = entry.meshComp;
            auto *transform = entry.transformComp;
            if (!meshComp || !transform)
                continue;

            // 精确视锥筛选
            if (!FrustumCull(meshComp->localBounds, transform->GetMatrix(), *m_frustum))
                continue;

            // 通过 LODSystem 获取 GeometryHandle
            GeometryHandle geoHandle;
            if (m_lodSystem && meshComp->lodMeshHandle.IsValid()) {
                const auto *lodMesh = m_lodSystem->GetLODMesh(meshComp->lodMeshHandle);
                if (lodMesh) {
                    geoHandle = PickLOD(*lodMesh, transform->position, m_cameraPos, m_lodSystem->GetLODConfig());
                }
            }
            if (!geoHandle.IsValid())
                continue;

            // 从实体获取 WaterComponent（波浪参数）
            auto *waterComp = registry.TryGetComponent<WaterComponent>(entry.entity);
            if (!waterComp || !waterComp->IsValid())
                continue;

            // 计算深度
            float dx = transform->position.x - m_cameraPos.x;
            float dy = transform->position.y - m_cameraPos.y;
            float dz = transform->position.z - m_cameraPos.z;
            float depth = dx * dx + dy * dy + dz * dz;

            // 材质索引来自材质槽
            uint32_t materialIdx = m_materialManager->GetGPUIndex(entry.slot.material);

            // 解析 VB/IB GPU 地址（自包含渲染项）
            D3D12_GPU_VIRTUAL_ADDRESS vbAddr = 0;
            uint32_t vbStride = 0;
            D3D12_GPU_VIRTUAL_ADDRESS ibAddr = 0;
            uint32_t ibSizeBytes = 0;
            DXGI_FORMAT idxFmt = DXGI_FORMAT_UNKNOWN;
            if (m_geometryManager) {
                const auto *base = m_geometryManager->GetGeometryBase(geoHandle);
                if (base && base->isGpuReady) {
                    auto &gpuMgr = GpuResourceManager::GetInstance();
                    ID3D12Resource *vb = gpuMgr.GetResource(base->vertexBufferHandle);
                    ID3D12Resource *ib = gpuMgr.GetResource(base->indexBufferHandle);
                    if (vb && ib) {
                        vbAddr = vb->GetGPUVirtualAddress();
                        vbStride = base->vertexStride;
                        ibAddr = ib->GetGPUVirtualAddress();
                        ibSizeBytes = static_cast<uint32_t>(base->indexCount *
                                                            (base->indexFormat == DXGI_FORMAT_R32_UINT ? 4 : 2));
                        idxFmt = base->indexFormat;
                    }
                }
            }

            WaterRenderItem item;
            item.geometryHandle = geoHandle;
            item.worldMatrix = transform->GetMatrix();
            item.objectCBAddress = 0; // FrameSync 上传回填（§10.5 数据上传铁律：Builder 不分配 CB）
            item.waveParamIndex = 0;  // WaterManager 按 CollectFromECS 顺序重建索引
            item.materialIndex = materialIdx;
            item.depth = depth;
            outQueue.Add(item);
        }
    });
}

} // namespace DX12Engine::Renderer