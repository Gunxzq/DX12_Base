#pragma once

#include "ECS/Core/Registry.h"
#include "IRenderItemBuilder.h"
#include "Renderer/Core/LODSystem.h"
#include "Renderer/World/Runtime/CullingLayer/CullingUtil.h"
#include "Renderer/PipelineLayer/RenderSlotCache.h"
#include "Common/Frustum.h"
#include "TRenderQueue.h"
#include "WaterRenderItem.h"

namespace DX12Engine::Resource {
class GeometryResourceManager;
class MaterialManager;
} // namespace DX12Engine::Resource

namespace DX12Engine::World {
class CameraManager;
} // namespace DX12Engine::World

namespace DX12Engine::Renderer {

class FrameResourceManager;

// ============================================================================
// WaterRenderItemBuilder — 水体构建器（桶模式）
//
// 消费 RenderSlotCache 中 "water" 桶（shaderType=Water），
// 从实体另取 WaterComponent 获取波浪参数。
// ============================================================================
class WaterRenderItemBuilder : public TRenderItemBuilder<TRenderQueue<WaterRenderItem>> {
public:
    WaterRenderItemBuilder(FrameResourceManager *frameResources, Resource::MaterialManager *materialManager,
                           World::CameraManager *cameraManager);

    // 2026-11-02：改为持有副本，避免保存调用方栈上局部地址（悬垂指针 → 剔除闪烁）
    void SetFrustum(const Frustum *frustum) {
        if (frustum) {
            m_frustumStorage = *frustum;
            m_frustum = &m_frustumStorage;
        } else {
            m_frustum = nullptr;
        }
    }
    void SetCameraPos(const DirectX::XMFLOAT3 &pos) { m_cameraPos = pos; }
    void SetLODSystem(const LODSystem *system) { m_lodSystem = system; }
    void SetCache(const RenderSlotCache *cache) { m_cache = cache; }
    void SetGeometryManager(Resource::GeometryResourceManager *mgr) { m_geometryManager = mgr; }

    void BuildTyped(ECS::Registry &registry, TRenderQueue<WaterRenderItem> &outQueue) override;

    const char *GetName() const override { return "WaterRenderItemBuilder"; }

private:
    FrameResourceManager *m_frameResourceManager;
    Resource::MaterialManager *m_materialManager;
    Resource::GeometryResourceManager *m_geometryManager = nullptr;
    World::CameraManager *m_cameraManager;

    Frustum m_frustumStorage{}; // SetFrustum 的持久副本
    const Frustum *m_frustum = nullptr;
    const LODSystem *m_lodSystem = nullptr;
    const RenderSlotCache *m_cache = nullptr;
    DirectX::XMFLOAT3 m_cameraPos = {};
};

} // namespace DX12Engine::Renderer