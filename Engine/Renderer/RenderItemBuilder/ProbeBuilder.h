#pragma once

#include "ECS/Core/Registry.h"
#include "OpaqueRenderItem.h"
#include "ProbeCaptureInfo.h"
#include "Renderer/Core/LODSystem.h"
#include "Renderer/World/Runtime/CullingLayer/CullingUtil.h"
#include "Common/Frustum.h"
#include "TRenderQueue.h"

namespace DX12Engine::Resource {
class MaterialManager;
class TextureManager;
} // namespace DX12Engine::Resource

namespace DX12Engine::Renderer {

class FrameResourceManager;

class ProbeBuilder {
public:
    ProbeBuilder(FrameResourceManager *frameResources, Resource::MaterialManager *materialManager,
                 Resource::TextureManager *textureManager);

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

    void Build(const ProbeCaptureInfo *probes, uint32_t probeCount, ECS::Registry &registry,
               TRenderQueue<OpaqueRenderItem> *outputQueues);

private:
    FrameResourceManager *m_frameResourceManager;
    Resource::MaterialManager *m_materialManager;
    Resource::TextureManager *m_textureManager;

    Frustum m_frustumStorage{}; // SetFrustum 的持久副本
    const Frustum *m_frustum = nullptr;
    const LODSystem *m_lodSystem = nullptr;
    DirectX::XMFLOAT3 m_cameraPos = {};
};

} // namespace DX12Engine::Renderer
