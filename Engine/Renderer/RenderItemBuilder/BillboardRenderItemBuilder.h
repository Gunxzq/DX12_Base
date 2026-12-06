#pragma once

#include "BillboardRenderItem.h"
#include "ECS/Core/Registry.h"
#include "IRenderItemBuilder.h"
#include "Renderer/Core/LODSystem.h"
#include "Renderer/World/Runtime/CullingLayer/CullData.h" // CullData（CS 剔除输入，与不透明共用）
#include "Renderer/World/Runtime/CullingLayer/CullingUtil.h"
#include "Renderer/FrameResources/FrameResourceTypes.h"  // InstanceData（统一实例结构）
#include "Renderer/PipelineLayer/RenderSlotCache.h"             // 桶消费（规则 24：禁止 ECS view 直接遍历）
#include "Renderer/RenderItemBuilder/OpaqueRenderItemBuilder.h" // OpaqueIndirectCommand（56B 间接命令）
#include "Common/Frustum.h"
#include "TRenderQueue.h"
#include <vector>

namespace DX12Engine::Resource {
class TextureManager;
class MaterialManager;
} // namespace DX12Engine::Resource

namespace DX12Engine::Renderer {

class FrameResourceManager;

class BillboardRenderItemBuilder : public TRenderItemBuilder<TRenderQueue<BillboardRenderItem>> {
public:
    BillboardRenderItemBuilder(FrameResourceManager *frameResources, Resource::TextureManager *textureManager,
                               Resource::MaterialManager *materialManager);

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
    /// 材质槽桶缓存（规则 24：Builder 只消费 ForEachBucket("billboard")，不再用 ECS view 直接遍历）
    void SetRenderSlotCache(RenderSlotCache *cache) { m_cache = cache; }
    /// dummy 几何视图（命令里的 VBV/IBV 字段；由 BillboardRenderer 创建，VS 不读顶点数据）
    void SetDummyGeometry(const D3D12_VERTEX_BUFFER_VIEW &vb, const D3D12_INDEX_BUFFER_VIEW &ib) {
        m_dummyVBView = vb;
        m_dummyIBView = ib;
    }
    /// 本构建器命令在全局命令缓冲中的段起始偏移（FrameSync 拼段表后回填）
    void SetGlobalCommandOffset(uint32_t offset) { m_globalCommandOffset = offset; }
    uint32_t GetGlobalCommandOffset() const { return m_globalCommandOffset; }

    const std::vector<CullingLayer::CullData> &GetCullData() const { return m_cullData; }
    const std::vector<OpaqueIndirectCommand> &GetCommands() const { return m_commands; }
    const std::vector<InstanceData> &GetInstances() const { return m_instances; }

    void BuildTyped(ECS::Registry &registry, TRenderQueue<BillboardRenderItem> &outQueue) override;

    const char *GetName() const override { return "BillboardRenderItemBuilder"; }

private:
    FrameResourceManager *m_frameResourceManager;
    Resource::TextureManager *m_textureManager;
    Resource::MaterialManager *m_materialManager;

    Frustum m_frustumStorage{}; // SetFrustum 的持久副本
    const Frustum *m_frustum = nullptr;
    DirectX::XMFLOAT3 m_cameraPos = {};
    RenderSlotCache *m_cache = nullptr; // 材质槽桶（shaderType=Billboard 的桶）

    // ── 间接绘制产物（2026-12-01：与不透明实体同链路）──
    std::vector<CullingLayer::CullData> m_cullData; // CS 剔除输入（球包围，srcSlot 段内序号）
    std::vector<OpaqueIndirectCommand> m_commands;  // 间接命令（单条/段，InstanceCount 由 CS 回填）
    std::vector<InstanceData> m_instances;          // 源实例段（BillboardParams 携带宽/高/模式）
    D3D12_VERTEX_BUFFER_VIEW m_dummyVBView = {};
    D3D12_INDEX_BUFFER_VIEW m_dummyIBView = {};
    uint32_t m_globalCommandOffset = 0; // 命令在全局命令缓冲中的段起始
};

} // namespace DX12Engine::Renderer
