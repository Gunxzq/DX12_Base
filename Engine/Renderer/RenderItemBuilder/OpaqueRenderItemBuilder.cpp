#include "OpaqueRenderItemBuilder.h"
#include "ECS/Core/Components.h"
#include "ECS/Core/Components/Misc.h" // StaticComponent（静态实体烘焙矩阵，Step3）
#include "Logger/Logger.h"
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Resource/Material/MaterialManager.h"
#include "Resource/Geometry/TriangleMesh.h"
#include "Resource/GpuResourceManager.h"
#include "Resource/Manager/GeometryResourceManager.h"
#include "Resource/Texture/TextureManager.h"
#include "Renderer/World/WorldController.h" // 2026-08-21：m_worldCtl->WriteInstanceData（ECS→实例池同步——完整类型调用方法）
#include <cassert>
#include <unordered_map> // BatchKey 合批聚合（2026-08-18：batchToCmdIndex——BatchKey → 合批命令索引）

using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;
using namespace DX12Engine::ECS;
using namespace DX12Engine::CullingLayer;

namespace DX12Engine::Renderer {
// 用于实例化合批
// 分组键：相同 Mesh + 相同 Material 的实体可以合批
struct BatchKey {
    GeometryHandle geometry;
    uint32_t materialIdx;
    uint32_t startIndex = 0;
    int32_t startVertex = 0;
    uint32_t indexCount = 0;

    bool operator==(const BatchKey &other) const {
        return geometry.index == other.geometry.index && materialIdx == other.materialIdx &&
               startIndex == other.startIndex && startVertex == other.startVertex && indexCount == other.indexCount;
    }
};

struct BatchKeyHash {
    size_t operator()(const BatchKey &key) const {
        return ((size_t)key.geometry.index << 32) ^ (key.materialIdx << 1) ^ ((size_t)key.startIndex << 16) ^
               ((size_t)key.startVertex) ^ ((size_t)key.indexCount << 2);
    }
};

OpaqueRenderItemBuilder::OpaqueRenderItemBuilder(FrameResourceManager *frameResources, MaterialManager *materialManager,
                                                 TextureManager *textureManager)
    : m_frameResourceManager(frameResources), m_materialManager(materialManager), m_textureManager(textureManager) {}

// ========================================================================
// Count — 轻量计数遍（按缓存桶中的可见槽位数）
// ========================================================================

uint32_t OpaqueRenderItemBuilder::Count(ECS::Registry &registry) {
    if (!m_cache || !m_frustum)
        return 0;

    uint32_t count = 0;
    // §4.1d：遍历自己的桶（opaque 渲染器）；桶内容 = 八叉树粗筛可见，无需 visible 判断，
    // Builder 内部仍做粗筛基础上的精确视锥筛选
    m_cache->ForEachBucket("opaque", [&](Renderer::ShaderType, const RenderSlotCache::Bucket &bucket) {
        for (const RenderSlotCache::Entry *entryPtr : bucket) {
            // 2026-12-03 崩溃修复：跳过已销毁实体的残留条目（预览文档切换/关闭）
            if (!entryPtr || !registry.IsValid(entryPtr->entity))
                continue;
            const auto &entry = *entryPtr;
            // [CullDiag] Builder 消费条目 shaderType/子网格区间必须合法（堆损坏/越界写 → 越界枚举或数量异常）
            assert(static_cast<size_t>(entry.slot.shaderType) < static_cast<size_t>(ShaderType::Count) &&
                   "[CullDiag] builder entry shaderType out of range (heap corruption?)");
            assert(entry.slot.subMeshRanges.size() <= 64u &&
                   "[CullDiag] builder entry subMeshRanges overflow (heap corruption?)");
            auto *meshComp = registry.TryGetComponent<MeshComponent>(entry.entity);
            auto *transform = registry.TryGetComponent<TransformComponent>(entry.entity);
            if (!meshComp || !transform)
                continue;
            // 2026-08-11 块来源标记（RenderSlotCache::Entry.blockComp）：块实体展开的成员条目
            // 跳过逐实例视锥（块级粗筛 clusterBounds 已保证块可见，精筛下放 L2 GPU——2026-08-09
            // 回退块内成员 CPU 粗筛，统一 GPU 球测试语义）
            if (!entry.blockComp && !FrustumCull(meshComp->localBounds, transform->GetMatrix(), *m_frustum))
                continue;
            count += static_cast<uint32_t>(entry.slot.subMeshRanges.size());
        }
    });
    return count;
}

// ========================================================================
// BuildOpaqueRenderItemIndirect — 间接绘制路径（GPU 驱动剔除 + 阶段二合批）
//
// 2026-08-17：产出 CullData[]（剔除输入），不产 InstanceData/RenderItemIndirect——
// 实例数据由场景级 InstanceDataPool 集中管理（SceneTaskOrchestrator 创建实体时分配，
// MeshComponent.instanceDataIndex 查询）；每帧简单上传。暂时不构建 Meshlet。
// 剔除层（CullingDataStore）只持地址，CS 阶段一剔除 → 阶段二合批构建绘制命令。
// ========================================================================
void OpaqueRenderItemBuilder::BuildOpaqueRenderItemIndirect() {
    m_indirectCullData.clear();
    m_indirectDrawCommands.clear();
    m_pendingBatches.clear();

    std::unordered_map<BatchKey, uint32_t, BatchKeyHash> batchToCmdIndex;
    // 2026-08-23 批次模式：批内连续实例数组（BatchKey → 实例数组；构建器聚合，批内实例连续，
    // 材质 ID 放回实例数据——FrameSync 每批上传，渲染器绑定批段，VS gInstanceData 批内 0 索引）
    std::unordered_map<BatchKey, std::vector<InstanceData>, BatchKeyHash> batchInstances;
    std::vector<BatchKey> batchOrder; // 批创建顺序（FrameSync 上传段序 / StartInstanceLocation 前缀和）

    if (!m_cache || !m_frustum)
        return;

    m_cache->ForEachBucket("opaque", [&](Renderer::ShaderType, const RenderSlotCache::Bucket &bucket) {
        for (const RenderSlotCache::Entry *entryPtr : bucket) {
            const auto &entry = *entryPtr;
            // [CullDiag] 消费条目安全断言（堆损坏/越界写 → 越界枚举或数量异常）
            assert(static_cast<size_t>(entry.slot.shaderType) < static_cast<size_t>(ShaderType::Count) &&
                   "[CullDiag] indirect entry shaderType out of range (heap corruption?)");
            assert(entry.slot.subMeshRanges.size() <= 64u &&
                   "[CullDiag] indirect entry subMeshRanges overflow (heap corruption?)");

            auto *meshComp = entry.meshComp;
            auto *transform = entry.transformComp;
            if (!meshComp || !transform) {
                continue;
            }

            // 静态实体预取（省计算）：一次 TryGetComponent 供剔除与实例组装共用
            auto *staticComp = entry.staticComp;
            bool entityStatic = staticComp && !staticComp->worldDirty;

            // 粗筛基础上的精确视锥筛选（§4.1d；块成员跳过逐实例视锥——块级粗筛已保证可见）
            if (!entry.blockComp) {
                if (entityStatic) {
                    if (!staticComp->hasCachedWorldBounds) {
                        Math::BoundingAABB worldBounds;
                        std::visit(
                            [&](const auto &b) {
                                using T = std::decay_t<decltype(b)>;
                                if constexpr (std::is_same_v<T, Math::BoundingAABB>) {
                                    worldBounds = b;
                                } else if constexpr (std::is_same_v<T, Math::BoundingSphere>) {
                                    worldBounds.min = {b.center.x - b.radius, b.center.y - b.radius,
                                                       b.center.z - b.radius};
                                    worldBounds.max = {b.center.x + b.radius, b.center.y + b.radius,
                                                       b.center.z + b.radius};
                                } else {
                                    worldBounds = b.ToAABB();
                                }
                                worldBounds.Transform(DirectX::XMLoadFloat4x4(&staticComp->cachedWorld));
                            },
                            meshComp->localBounds);
                        staticComp->cachedWorldBounds = worldBounds;
                        staticComp->hasCachedWorldBounds = true;
                    }
                    // 统一剔除语义（CPU 侧与 GPU CS 一致——球测试，FrustumCullSphere 内部 radius×1.15 保守）
                    const Math::BoundingSphere worldSphere{staticComp->cachedWorldBounds.GetCenter(),
                                                           staticComp->cachedWorldBounds.GetRadius()};
                    if (!FrustumCullSphere(worldSphere, *m_frustum)) {
                        continue;
                    }
                } else {
                    if (!FrustumCull(meshComp->localBounds, transform->GetMatrix(), *m_frustum)) {
                        continue;
                    }
                }
            }

            // 距离剔除（MPD @CullFar 球体剔除）：有效距离 = cullDistance × maxScale
            // 2026-12-03：再与**雾的最大可见距离**取 min。雾截断只在 CPU 侧对"显式声明了可见距离"
            //   的对象生效；没有 cullDistance 的连续几何（地形 / map 区块 / 程序化地面 / 水）
            //   保持"一直画"，不会被雾剔出空洞（此前 CS 全局截断误剔了 City 381 个地块）。
            if (transform->cullDistance > 0.0f) {
                float effCull = transform->GetEffectiveCullDistance();
                if (effCull > 0.0f && m_maxViewDistance > 0.0f && effCull > m_maxViewDistance)
                    effCull = m_maxViewDistance;
                if (effCull > 0.0f) {
                    const float dx = transform->position.x - m_cameraPos.x;
                    const float dy = transform->position.y - m_cameraPos.y;
                    const float dz = transform->position.z - m_cameraPos.z;
                    if (dx * dx + dy * dy + dz * dz > effCull * effCull) {
                        continue;
                    }
                }
            }

            // LOD 选择（与旧路径一致——剔除单元仍为实体，meshletIndex 后续接入）
            GeometryHandle geoHandle;
            if (m_lodSystem && meshComp->lodMeshHandle.IsValid()) {
                const auto *lodMesh = m_lodSystem->GetLODMesh(meshComp->lodMeshHandle);
                if (lodMesh) {
                    geoHandle = PickLOD(*lodMesh, transform->position, m_cameraPos, m_lodSystem->GetLODConfig());
                }
            }
            if (!geoHandle.IsValid()) {
                continue;
            }

            // 世界矩阵（静态实体用烘焙矩阵，动态实体实时计算）
            DirectX::XMMATRIX world;
            if (entityStatic) {
                world = DirectX::XMLoadFloat4x4(&staticComp->cachedWorld);
            } else {
                world = transform->GetMatrix();
            }

            // CullData 组装（剔除输入——CS 阶段一消费）
            // 2026-08-18：meshletIndex/instanceDataIndex 已删除（旧 L2b 遗留——实例数据经命令
            // StartInstanceLocation 索引，不存 CullData；CS 只读 groupId）
            CullData cd{};
            DirectX::XMStoreFloat4(&cd.worldPos, world.r[3]); // 世界坐标 = 矩阵平移列
            // 2026-08-18：cd.bucketIndex 已删除（无桶/无槽概念——流程定案，见 BindlessMerge_Snapshot §十三）
            cd.viewMask = 0;
            cd.flags = meshComp->castsShadow ? kCullFlagCastsShadow : 0u;
            // 雾距离截断 opt-in（2026-12-03）：只有显式声明了可见距离的对象才置位，
            //   让 GPU 阶段一与 CPU 侧保持同一口径；地形/map 块/水等连续几何默认不参与。
            if (m_maxViewDistance > 0.0f && transform->cullDistance > 0.0f)
                cd.flags |= kCullFlagFogCullOptIn;
            // 包围球半径（世界空间，CPU/GPU 语义一致）
            float radius = 0.0f;
            std::visit(
                [&](const auto &b) {
                    using T = std::decay_t<decltype(b)>;
                    if constexpr (std::is_same_v<T, Math::BoundingSphere>) {
                        radius = b.radius;
                    } else if constexpr (std::is_same_v<T, Math::BoundingAABB>) {
                        radius = b.GetRadius();
                    } else {
                        radius = b.ToSphere().radius;
                    }
                },
                meshComp->localBounds);
            const float maxScale =
                (std::max)({std::abs(transform->scale.x), std::abs(transform->scale.y), std::abs(transform->scale.z)});
            float boundingRadius = (std::max)(radius * maxScale, 1e-3f); // 防御性下限（球测试失效防护）

            // 世界 AABB（HZB 遮挡测试输入；无几何体时退化为球包围盒）
            {
                DirectX::XMFLOAT3 center;
                DirectX::XMStoreFloat3(&center, world.r[3]);
                cd.aabbMin = {center.x - boundingRadius, center.y - boundingRadius, center.z - boundingRadius, 1.0f};
                cd.aabbMax = {center.x + boundingRadius, center.y + boundingRadius, center.z + boundingRadius,
                              boundingRadius};
            }

            // 2026-08-18 合批化：BatchKey 聚合——同 {geometry, materialIdx, 子网格区间} 的实例
            // 共享一条合批命令（N:1 映射）；命令只在 BatchKey 首次出现时创建（实例计数由 CS 原子累计）
            const auto &slot = entry.slot;
            uint32_t materialIdx = m_materialManager ? m_materialManager->GetGPUIndex(slot.material) : 0u;

            // 2026-08-23 批次模式（参考 BuildOpaqueRenderItem 388-402）：组装实例数据公共部分——
            // World/WIT（静态用烘焙矩阵、动态实时计算）+ ReceiveShadow；MaterialIndex 在 range 循环内
            // 填充（批内材质一致，材质 ID 放回实例数据——不再经根常量 gMaterialInstanceIndex）
            InstanceData baseInstData = {};
            if (entityStatic) {
                baseInstData.World = staticComp->cachedWorld;
                baseInstData.WorldInvTranspose = staticComp->cachedWorldInvTranspose;
            } else {
                XMStoreFloat4x4(&baseInstData.World, world);
                XMMATRIX worldInvTranspose = XMMatrixTranspose(XMMatrixInverse(nullptr, world));
                XMStoreFloat4x4(&baseInstData.WorldInvTranspose, worldInvTranspose);
            }
            baseInstData.ReceiveShadow = meshComp->receivesShadow ? 1 : 0;

            uint32_t cmdIndex = 0;
            for (size_t ri = 0; ri < slot.subMeshRanges.size(); ++ri) {
                const auto &range = slot.subMeshRanges[ri];
                BatchKey key{geoHandle, materialIdx, range.startIndex, 0, range.indexCount};
                auto it = batchToCmdIndex.find(key);
                if (it == batchToCmdIndex.end()) {
                    // 2026-08-23 批次模式：批首次出现 → 记录批顺序（回填循环按序算前缀和）；
                    // 命令 StartInstanceLocation/startInst 由回填循环统一赋值（cmd{} 零初始化默认 0，
                    // 不在此占位——避免两阶段写入：着色器间接绘制不递增实例化 ID，批偏移经
                    // root constant gStartInstance 补齐，见下方回填循环）
                    batchOrder.push_back(key);
                    OpaqueIndirectCommand cmd{};
                    cmd.drawArgs.InstanceCount = 0; // InstanceCount 由剔除 CS 从 0 原子累计（路径一核心）

                    cmd.drawArgs.StartIndexLocation = range.startIndex; // 子网格索引区间（BatchKey 携带）
                    cmd.drawArgs.IndexCountPerInstance = range.indexCount;
                    cmd.drawArgs.BaseVertexLocation = 0; // 恒 0：dxmesh 索引已绝对化（SubMeshMaterialSlots.md §2.3）
                    // vbView/ibView：GPU 地址经 GpuResourceManager 单例查询（GetResource 纯查询——多线程安全；
                    // 构建器基于 ECS 实体分发，网格加载完成前实体不会创建——无需 isGpuReady 防御）
                    const GeometryBase *geoBase =
                        m_geometryManager ? m_geometryManager->GetGeometryBase(geoHandle) : nullptr;
                    if (geoBase) {
                        auto &gpuMgr = GpuResourceManager::GetInstance();
                        ID3D12Resource *vb = gpuMgr.GetResource(geoBase->vertexBufferHandle);
                        ID3D12Resource *ib = gpuMgr.GetResource(geoBase->indexBufferHandle);
                        if (vb && ib) {
                            cmd.vbView.BufferLocation = vb->GetGPUVirtualAddress();
                            cmd.vbView.SizeInBytes = static_cast<UINT>(geoBase->vertexCount * geoBase->vertexStride);
                            cmd.vbView.StrideInBytes = geoBase->vertexStride;
                            cmd.ibView.BufferLocation = ib->GetGPUVirtualAddress();
                            cmd.ibView.SizeInBytes = static_cast<UINT>(
                                geoBase->indexCount * (geoBase->indexFormat == DXGI_FORMAT_R32_UINT ? 4u : 2u));
                            cmd.ibView.Format = geoBase->indexFormat;
                        }
                    }
                    // 查询失败时 vbView/ibView 保持零初始化：InstanceCount=0 不产生任何实例绘制（安全占位）
                    cmdIndex = static_cast<uint32_t>(m_indirectDrawCommands.size());
                    m_indirectDrawCommands.push_back(cmd);
                    batchToCmdIndex.emplace(key, cmdIndex);

                } else {
                    cmdIndex = it->second; // 复用已建合批命令（同 BatchKey 实例共享——InstanceCount 累计）
                }
                // 2026-08-23 批次模式：批内连续实例数组聚合（每实体每子网格区间一个实例——
                // 材质 ID 放回实例数据，批内实例顺序 = push 顺序 = GPU 批段内 0..N-1 索引）
                auto &batchInst = batchInstances[key];
                const uint32_t inBatchIdx = static_cast<uint32_t>(batchInst.size()); // 批内序号（push 前）
                InstanceData instData = baseInstData;
                instData.MaterialIndex = materialIdx;
                batchInst.push_back(instData);

                // 2026-08-23 三阶段：每实例一条 CullData（剔除粒度 = 实例——修复多 range 实体
                // 只画首段缺陷；groupId = 所属批命令索引，srcSlot 暂存批内序号，回填后补批前缀和）
                CullData instCd = cd;
                instCd.groupId = cmdIndex;
                instCd.srcSlot = inBatchIdx;
                m_indirectCullData.push_back(instCd);
            }
        }
    });

    // 2026-08-23 批次模式：按批创建顺序生成 m_pendingBatches（批内连续实例数组——FrameSync 把所有批
    // 合并上传到一个连续 RingBuffer 段，渲染器 begin 绑定段基址）。
    // 2026-11-02 标准模式（对齐 UE/Unity）：组起始偏移只由 GPU 侧阶段三回填到
    //   DrawIndexed 的 StartInstanceLocation；命令签名不再带 CONSTANT，VS 直接用
    //   SV_InstanceID（已含该偏移）索引紧凑列表。构建器侧不再写任何偏移字段。
    // 2026-11-02 回退：本机驱动下 SV_InstanceID 不含 StartInstanceLocation（三次实测），
    // 组起始偏移必须由命令结构的 startInst 承载（命令签名 CONSTANT → b4 gStartInstance）。
    uint32_t batchStartSlot = 0;
    for (size_t i = 0; i < batchOrder.size(); ++i) {
        auto it = batchInstances.find(batchOrder[i]);
        if (it == batchInstances.end() || it->second.empty())
            continue;
        // 批前缀和 = 该批在合并连续缓冲中的起始槽位（回填到命令 startInst，供 b4 传偏移）
        const uint32_t cmdIdx = batchToCmdIndex[batchOrder[i]];
        const uint32_t instCount = static_cast<uint32_t>(it->second.size());
        m_indirectDrawCommands[cmdIdx].startInst = batchStartSlot;
        m_pendingBatches.push_back({std::move(it->second), static_cast<uint32_t>(i)});
        batchStartSlot += instCount; // 注意：先取 size 再 move（move 后 vector 已空）
    }

    // 2026-08-23 三阶段：CullData.srcSlot 补批前缀和 = 命令 startInst + 批内序号
    // （阶段一写 visibleList 源槽位，阶段三按此从源实例段拷贝数据到紧凑列表）。
    // 注：CullData.groupId 为段内命令索引（单构建器 = 全局索引），可直接索引 m_indirectDrawCommands。
    for (auto &cd : m_indirectCullData)
        cd.srcSlot += m_indirectDrawCommands[cd.groupId].startInst;
}

// ========================================================================
// BuildTyped — 基类纯虚实现（类型擦除入口，2026-08-17 用户定案）
// 默认委托非间接绘制路径 BuildOpaqueRenderItem；GPU 驱动间接绘制由调用方
// 直接调 BuildOpaqueRenderItemIndirect（不入类型擦除通道）
// ========================================================================
void OpaqueRenderItemBuilder::BuildTyped(ECS::Registry &registry, TRenderQueue<OpaqueRenderItem> &outQueue) {
    BuildOpaqueRenderItemIndirect();
}

} // namespace DX12Engine::Renderer
