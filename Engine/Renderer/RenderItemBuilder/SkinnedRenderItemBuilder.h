#pragma once

#include "ECS/Core/Entity.h"
#include "ECS/Core/Registry.h"
#include "IRenderItemBuilder.h"
#include "Renderer/Core/LODSystem.h"
#include "Renderer/CullingLayer/CullingUtil.h"
#include "Renderer/PipelineLayer/RenderSlotCache.h"
#include "Renderer/Scene/Struct/Frustum.h"
#include "SkinnedRenderItem.h"
#include "TRenderQueue.h"

#include <vector>

namespace DX12Engine::Resource {
class GeometryResourceManager;
class MaterialManager;
class SkeletonManager;
} // namespace DX12Engine::Resource

namespace DX12Engine::Renderer {

class FrameResourceManager;

class SkinnedRenderItemBuilder : public TRenderItemBuilder<TRenderQueue<SkinnedRenderItem>> {
public:
    SkinnedRenderItemBuilder(FrameResourceManager *frameResources, Resource::MaterialManager *materialManager,
                             Resource::SkeletonManager *skeletonManager);

    /// 设置视锥体（粗筛后的精确筛选，§4.1d：CulledSet 仅八叉树粗筛，Builder 内部仍需视锥精筛）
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
    /// 设置几何体管理器（渲染项自包含 VB/IB 地址解析需要）
    void SetGeometryManager(Resource::GeometryResourceManager *geoMgr) { m_geometryManager = geoMgr; }
    /// 设置渲染槽位缓存（§4.1b/c/d）：Builder 遍历自己的桶（子集）；桶内容 = 八叉树粗筛可见，
    /// 无 visible 标志，Builder 只在粗筛基础上做精确筛选（视锥 + LOD）
    void SetRenderSlotCache(RenderSlotCache *cache) { m_cache = cache; }

    struct PendingBatch {
        std::vector<InstanceData> instances;
        std::vector<ECS::Entity> entities;
        uint32_t queueIndex;
    };
    std::vector<PendingBatch> &GetPendingBatches() { return m_pendingBatches; }

    uint32_t Count(ECS::Registry &registry);

    void BuildTyped(ECS::Registry &registry, TRenderQueue<SkinnedRenderItem> &outQueue) override;

private:
    FrameResourceManager *m_frameResourceManager;
    Resource::MaterialManager *m_materialManager;
    Resource::SkeletonManager *m_skeletonManager;
    Resource::GeometryResourceManager *m_geometryManager = nullptr;

    Frustum m_frustumStorage{};         // SetFrustum 的持久副本
    const Frustum *m_frustum = nullptr; // 指向 m_frustumStorage（或在未设置时为 nullptr）
    const LODSystem *m_lodSystem = nullptr;
    DirectX::XMFLOAT3 m_cameraPos = {};
    RenderSlotCache *m_cache = nullptr; // §4.1d 分桶缓存（桶 = 渲染器，visible 由 Dispatch 标记）
    std::vector<DirectX::XMFLOAT4X4> m_boneTransformCache;

    std::vector<PendingBatch> m_pendingBatches;
};

} // namespace DX12Engine::Renderer
