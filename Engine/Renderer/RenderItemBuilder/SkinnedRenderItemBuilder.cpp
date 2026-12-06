#include "SkinnedRenderItemBuilder.h"
#include "ECS/Core/Components.h"
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Resource/Material/MaterialManager.h"
#include "Resource/Manager/GeometryResourceManager.h"
#include "Resource/Manager/SkeletonManager.h"

using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;
using namespace DX12Engine::ECS;

namespace DX12Engine::Renderer {

// 分组键 = 实例化键（§4.1a）：相同 Mesh + Material + 子网格区间的实体合批实例化
// startVertex 恒 0（§2.3 绝对索引语义，BaseVertexLocation 恒 0），不再参与合批键
struct SkinnedBatchKey {
    GeometryHandle geometry;
    uint32_t materialIdx;
    uint32_t indexCount = 0;
    uint32_t startIndex = 0;

    bool operator==(const SkinnedBatchKey &other) const {
        return geometry.index == other.geometry.index && materialIdx == other.materialIdx &&
               indexCount == other.indexCount && startIndex == other.startIndex;
    }
};

struct SkinnedBatchKeyHash {
    size_t operator()(const SkinnedBatchKey &key) const {
        return ((size_t)key.geometry.index << 32) ^ (key.materialIdx << 1) ^ ((size_t)key.indexCount << 2) ^
               ((size_t)key.startIndex << 16);
    }
};

SkinnedRenderItemBuilder::SkinnedRenderItemBuilder(FrameResourceManager *frameResources,
                                                   MaterialManager *materialManager, SkeletonManager *skeletonManager)
    : m_frameResourceManager(frameResources), m_materialManager(materialManager), m_skeletonManager(skeletonManager) {}

uint32_t SkinnedRenderItemBuilder::Count(ECS::Registry &registry) {
    if (!m_cache || !m_frustum)
        return 0;

    uint32_t count = 0;
    // §4.1d：遍历自己的桶（skinned 渲染器）；桶内容 = 八叉树粗筛可见，无需 visible 判断，
    // Builder 内部仍做粗筛基础上的精确视锥筛选
    m_cache->ForEachBucket("skinned", [&](Renderer::ShaderType, const RenderSlotCache::Bucket &bucket) {
        for (const RenderSlotCache::Entry *entryPtr : bucket) {
            // 2026-12-03 崩溃修复：Entry 可能指向本帧已销毁的实体（预览文档切换/关闭）
            //   → 直接 Deref/查询会踩 EnTT 断言或悬垂缓存指针；先判空 + 判实体存活。
            if (!entryPtr || !registry.IsValid(entryPtr->entity))
                continue;
            const auto &entry = *entryPtr;
            auto *meshComp = registry.TryGetComponent<MeshComponent>(entry.entity);
            auto *transform = registry.TryGetComponent<TransformComponent>(entry.entity);
            if (!meshComp || !transform)
                continue;
            if (!FrustumCull(meshComp->localBounds, transform->GetMatrix(), *m_frustum))
                continue;
            count += static_cast<uint32_t>(entry.slot.subMeshRanges.size());
        }
    });
    return count;
}

void SkinnedRenderItemBuilder::BuildTyped(ECS::Registry &registry, TRenderQueue<SkinnedRenderItem> &outQueue) {
    outQueue.Clear();

    if (!m_cache || !m_frustum)
        return;

    struct BatchEntry {
        std::vector<InstanceData> instances;
        std::vector<Entity> entities;
    };
    std::unordered_map<SkinnedBatchKey, BatchEntry, SkinnedBatchKeyHash> batches;

    // §4.1b/c/d：消费缓存桶（skinned 渲染器）；桶内容 = 八叉树粗筛可见（§4.1d 定案：
    // 缓存表与桶分离，无 visible 标志），Builder 内部仍需精确视锥筛选 + LOD 选择
    m_cache->ForEachBucket("skinned", [&](Renderer::ShaderType, const RenderSlotCache::Bucket &bucket) {
        for (const RenderSlotCache::Entry *entryPtr : bucket) {
            // 2026-12-03 崩溃修复：Entry 可能指向本帧已销毁的实体（预览文档切换/关闭）
            //   → 直接 Deref/查询会踩 EnTT 断言或悬垂缓存指针；先判空 + 判实体存活。
            if (!entryPtr || !registry.IsValid(entryPtr->entity))
                continue;
            const auto &entry = *entryPtr;
            auto *meshComp = registry.TryGetComponent<MeshComponent>(entry.entity);
            auto *transform = registry.TryGetComponent<TransformComponent>(entry.entity);
            if (!meshComp || !transform)
                continue;

            // 粗筛基础上的精确视锥筛选（§4.1d：CulledSet 仅八叉树粗筛）
            if (!FrustumCull(meshComp->localBounds, transform->GetMatrix(), *m_frustum))
                continue;

            GeometryHandle geoHandle;
            if (m_lodSystem && meshComp->lodMeshHandle.IsValid()) {
                const auto *lodMesh = m_lodSystem->GetLODMesh(meshComp->lodMeshHandle);
                if (lodMesh) {
                    geoHandle = PickLOD(*lodMesh, transform->position, m_cameraPos, m_lodSystem->GetLODConfig());
                }
            }
            if (!geoHandle.IsValid())
                continue;

            // 槽位数据来自缓存（材质 + 子网格区间 + 渲染器标记），无需再查组件
            const auto &slot = entry.slot;
            uint32_t materialIdx = m_materialManager->GetGPUIndex(slot.material);

            for (const auto &range : slot.subMeshRanges) {
                InstanceData instData = {};
                XMMATRIX world = transform->GetMatrix();
                XMMATRIX worldInvTranspose = XMMatrixTranspose(XMMatrixInverse(nullptr, world));
                XMStoreFloat4x4(&instData.World, world);
                XMStoreFloat4x4(&instData.WorldInvTranspose, worldInvTranspose);
                instData.ReceiveShadow = meshComp->receivesShadow ? 1 : 0;
                instData.ProbeIndex = UINT32_MAX;
                // 材质行号（2026-12-04 修：与不透明同口径 OpaqueRenderItemBuilder:306）
                //   skinned.hlsl 用 `gMaterialData[pin.MatIdx]` 取材质，而 `InstanceData instData = {}`
                //   把 MaterialIndex 初始化为 0 后**从未赋值** → 所有蒙皮子网格都读第 0 行材质，
                //   表现为"材质缓冲数据正确、但画面材质不对"。
                instData.MaterialIndex = materialIdx;

                // startVertex 恒 0：dxmesh 索引已绝对化，BaseVertexLocation 必须为 0（见 SubMeshMaterialSlots.md
                // §2.3）
                SkinnedBatchKey key{geoHandle, materialIdx, range.indexCount, range.startIndex};
                auto &batchEntry = batches[key];
                batchEntry.instances.push_back(instData);
                batchEntry.entities.push_back(entry.entity);
            }
        }
    });

    // 写入临时批次（FrameSync 统一上传用）
    m_pendingBatches.clear();
    for (auto &[key, batchEntry] : batches) {
        auto &instances = batchEntry.instances;
        if (instances.empty())
            continue;

        uint32_t qIdx = static_cast<uint32_t>(outQueue.Size());
        PendingBatch pendingBatch;
        pendingBatch.instances = std::move(instances);
        pendingBatch.entities = std::move(batchEntry.entities);
        pendingBatch.queueIndex = qIdx;
        m_pendingBatches.push_back(std::move(pendingBatch));

        D3D12_GPU_VIRTUAL_ADDRESS boneBuffer = 0;
        auto &pending = m_pendingBatches.back();
        if (!pending.entities.empty()) {
            Entity firstEntity = pending.entities.front();
            auto *skinnedComp = registry.TryGetComponent<SkinnedComponent>(firstEntity);
            if (skinnedComp && skinnedComp->boneBufferAddress != 0)
                boneBuffer = skinnedComp->boneBufferAddress;
        }
        if (boneBuffer == 0)
            continue;

        uint32_t slot = static_cast<uint32_t>(m_pendingBatches.size() - 1);
        // startVertex 恒 0（当前 key 全 0）：dxmesh 索引已绝对化，BaseVertexLocation 必须为 0（见
        // SubMeshMaterialSlots.md §2.3）
        SkinnedRenderItem item = SkinnedRenderItem::Create(
            key.geometry, key.materialIdx, 0, boneBuffer, static_cast<uint32_t>(pending.instances.size()),
            key.indexCount, key.startIndex, 0 /* startVertex 恒 0，§2.3 */);
        // item.tempSlot = slot;
        outQueue.Add(item);
    }
}

} // namespace DX12Engine::Renderer
