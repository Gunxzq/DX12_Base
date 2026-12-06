#include "BillboardRenderItemBuilder.h"
#include "ECS/Core/Components.h"
#include "Renderer/World/Runtime/CullingLayer/CullData.h"
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Resource/Material/MaterialManager.h"
#include "Renderer/RenderItemBuilder/OpaqueRenderItemBuilder.h"
#include "Resource/Texture/TextureManager.h"
#include "Common/Frustum.h"
#include <cmath>
#include <vector>

using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;
using namespace DX12Engine::ECS;

namespace DX12Engine::Renderer {

BillboardRenderItemBuilder::BillboardRenderItemBuilder(FrameResourceManager *frameResources,
                                                       TextureManager *textureManager, MaterialManager *materialManager)
    : m_frameResourceManager(frameResources), m_textureManager(textureManager), m_materialManager(materialManager) {}

void BillboardRenderItemBuilder::BuildTyped(ECS::Registry &registry, TRenderQueue<BillboardRenderItem> &outQueue) {
    outQueue.Clear();

    m_cullData.clear();
    m_commands.clear();
    m_instances.clear();

    // 规则 24：只消费 shaderType=Billboard 的桶（槽位由 SceneTaskOrchestrator 建立）
    if (!m_cache)
        return;

    // ========================================================================
    // 走与不透明实体同一条链路：CullData（CS 剔除输入）+ InstanceData（源实例段）
    // + 56B 间接命令（VBV/IBV = 渲染器的 dummy 几何，DRAW_INDEXED；InstanceCount 由 CS 阶段三回填）
    // 公告牌全部合进**一条命令**（同材质、同拓扑、实例连续），groupId 恒 0。
    // ========================================================================
    uint32_t localSlot = 0;

    m_cache->ForEachBucket("billboard", [&](ShaderType, const RenderSlotCache::Bucket &bucket) {
        m_instances.reserve(m_instances.size() + bucket.size());
        m_cullData.reserve(m_cullData.size() + bucket.size());

        for (const RenderSlotCache::Entry *entryPtr : bucket) {
            // 2026-12-03 崩溃修复：跳过已销毁实体的残留条目（预览文档切换/关闭）
            if (!entryPtr || !registry.IsValid(entryPtr->entity))
                continue;
            const auto &entry = *entryPtr;

            // 组件指针全部来自 Entry 缓存（Rebuild / Dispatch 已填）——逐条目零组件查询。
            const auto *transform =
                entry.transformComp ? entry.transformComp : registry.TryGetComponent<TransformComponent>(entry.entity);
            const auto *billboardComp =
                entry.billboardComp ? entry.billboardComp : registry.TryGetComponent<BillboardComponent>(entry.entity);

            if (!billboardComp || !transform)
                continue;
            if (!entry.slot.material.IsValid())
                continue;

            // 距离剔除保持 CPU 侧（与组件语义一致：min/maxDistance 是公告牌自身参数，
            // 不是 CullData 的剔除任务；CS 侧负责视锥/遮挡）
            const float dx = transform->position.x - m_cameraPos.x;
            const float dy = transform->position.y - m_cameraPos.y;
            const float dz = transform->position.z - m_cameraPos.z;
            const float distSq = dx * dx + dy * dy + dz * dz;
            const float minDist = billboardComp->minDistance;
            const float maxDist = billboardComp->maxDistance;
            if (distSq < minDist * minDist || distSq > maxDist * maxDist)
                continue;

            const float w = billboardComp->width;
            const float h = billboardComp->height;

            // ── 源实例（统一 InstanceData 布局）──
            InstanceData inst{};
            const DirectX::XMMATRIX scaleM = DirectX::XMMatrixScaling(1.0f, 1.0f, 1.0f);
            DirectX::XMStoreFloat4x4(&inst.World, scaleM);
            inst.World._41 = transform->position.x; // 行主序第 4 行 = 平移（VS 只读 World[3].xyz）
            inst.World._42 = transform->position.y;
            inst.World._43 = transform->position.z;
            DirectX::XMStoreFloat4x4(&inst.WorldInvTranspose, DirectX::XMMatrixIdentity());
            inst.MaterialIndex = m_materialManager ? m_materialManager->GetGPUIndex(entry.slot.material) : 0u;
            inst.ReceiveShadow = 0u;
            inst.ProbeIndex = 0xFFFFFFFFu;
            inst.pad0 = 0u;
            inst.BillboardParams = {w, h, static_cast<float>(billboardComp->mode),
                                    static_cast<float>(billboardComp->textureArrayIndex)};
            m_instances.push_back(inst);

            // ── 剔除输入（球包围，中心上抬半个高度：公告牌底部对齐展开）──
            CullingLayer::CullData cd{};
            cd.worldPos = {transform->position.x, transform->position.y + h * 0.5f, transform->position.z, 1.0f};
            cd.viewMask = 0xFFFFFFFFu;
            cd.flags = 0u;          // 公告牌不投射阴影，也不参与雾距离截断（opt-in 位保持 0）
            cd.groupId = 0u;        // 单条命令 → 段内命令索引恒 0
            cd.srcSlot = localSlot; // 源实例段内序号（FrameSync 合并时会加全局前缀）
            // XCross 统一球包围盒：两平面各跨 W、Y 跨 H → r = sqrt(2W² + H²)/2
            const float radius = 0.5f * std::sqrt(2.0f * w * w + h * h);
            cd.aabbMin = {cd.worldPos.x - radius, cd.worldPos.y - radius, cd.worldPos.z - radius, 1.0f};
            cd.aabbMax = {cd.worldPos.x + radius, cd.worldPos.y + radius, cd.worldPos.z + radius, radius};
            m_cullData.push_back(cd);
            ++localSlot;
        }
    });

    if (m_instances.empty())
        return;

    // ── 单条间接命令（VBV/IBV 由渲染器提供的 dummy 几何填充；InstanceCount/startInst 由 CS 阶段三回填）──
    OpaqueIndirectCommand cmd{};
    cmd.vbView = m_dummyVBView;
    cmd.ibView = m_dummyIBView;
    cmd.startInst = 0;                       // 阶段三回填（批前缀和）
    cmd.drawArgs.IndexCountPerInstance = 12; // VS 展开：每实例 12 顶点 / 12 索引（dummy IB 0..11）
    cmd.drawArgs.InstanceCount = 0;          // 阶段三回填可见实例数
    cmd.drawArgs.StartIndexLocation = 0;
    cmd.drawArgs.BaseVertexLocation = 0;
    cmd.drawArgs.StartInstanceLocation = 0; // 偏移经 CONSTANT b4 gStartInstance 传入
    m_commands.push_back(cmd);

    outQueue.Clear(); // 队列形式已停用（改走间接绘制），保留接口兼容
}

} // namespace DX12Engine::Renderer
