#include "ECS/SceneTagComponent.h" // SceneTagComponent（分发过滤）
#include "Editor.h"
#include "EditorSceneManager.h"
#include "Event/MessageDispatcher.h"
#include "Framework/SystemBuilder.h"
#include "Framework/SystemRegistry.h"
#include "Logger/Logger.h"                      // 2026-08-19：FrameSync 上传段诊断日志（显式 include，不依赖传递链）
#include "Renderer/CullingLayer/CullData.h"     // CullData（FrameSyncAccumFlatten 产出 → FrameSync 回调消费）
#include "Renderer/CullingLayer/CullingLayer.h" // 剔除层门面（SetCullData/SetDrawCommands/CreateCullingPipeline）
#include "Renderer/FrameResources/FrameResourceManager.h"      // Allocate/GetBufferResource/AllocateTemporarySrvSlot
#include "Renderer/FrameResources/Struct/FrameResourceTypes.h" // ObjectConstants（水队列每帧上传）
#include "Renderer/PipelineLayer/RenderSlotCache.h"            // 缓存表 CRUD（IsDirty/Rebuild/Dispatch）
#include "Renderer/ViewLayer/ViewRegistry.h"                   // M2-2：每视口独立缓冲登记（kPerViewResources）
#include "Renderer/RHI/D3D12DeviceContext.h" // m_context->DeviceContext 完整类型（GetDevice/GetCommandManager）
#include "Renderer/RenderItemBuilder/OpaqueRenderItemBuilder.h"
#include "Renderer/Scene/LightManager/LightManager.h" // 阴影盒半宽（GetShadowDistance）传给阴影构建器
#include "Renderer/Environment/EnvironmentLayer.h"          // 大气环境层（统一入口：雾的最大可见距离）
#include "Renderer/Environment/Fog/FogManager.h"            // 雾：完整类型（GetMaxViewDistance）
#include "Renderer/RenderItemBuilder/TRenderQueue.h"
#include "Renderer/RenderItemBuilder/WaterRenderItemBuilder.h"
#include "Scene/EditorSceneManager.h"
#include "Scheduler/FrameDriver.h"

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;
using namespace DX12Engine::Scheduler;
using namespace DX12Engine::ECS;
using namespace DX12Engine::CullingLayer;

// ========================================================================
// Editor::RegisterEditorBuilderSystems — 构建器 System 注册（EditorRenderBuilderSystems.cpp）
//
// 拆分来源：Editor.cpp 的 RegisterEditorRenderSystems（2026-08-19 重构——Editor.cpp 2880 行
// 拆分为多个文件）。内容：EditorBuilderUpload / EditorBuildOpaque / EditorBuildWater。
// 阶段必须与 Game 端一致，否则会产生异常。
// ========================================================================
void Editor::RegisterEditorBuilderSystems() {
    // ── BuilderUpload：设置相机/视锥到构建器 + 重建分桶缓存并分发（PreRender 阶段） ──
    REGISTER_SYSTEM(EditorBuilderUpload, PreRender, Worker)
        .Func([this](const MessageContext &) {
            if (!m_context->CameraMgr)
                return;
            // 2026-08-10 清理：执行体细分计时/日志已移除（CORE 开销已记录 EngineCoreFixedOverhead.md §一.3）
            // 2026-11-01：构建器视锥用预测相机即时生成（预测只服务剔除侧的保守化，不参与渲染）。
            // 此前是 `Frustum & frustum;`（未初始化引用）+ 旧成员式 BuildFromCamera + 未定义的 dt/预测因子。
            Frustum frustum;
            FrustumUtils::BuildFromCamera(frustum, m_context->CameraMgr->GetPredictedCamera(
                                                       m_context->MainTimer->GetDeltaTime()));

            auto camPos = m_context->CameraMgr->GetMainCamera().Position;

            m_opaqueBuilder->SetFrustum(&frustum); // §4.1d：CulledSet 仅八叉树粗筛，Builder 内部仍需精确筛选
            m_opaqueBuilder->SetCameraPos(camPos);
            // 雾最大可见距离：仅对"显式声明了可见距离"（cullDistance>0）的实体做 min 收紧；
            //   地形/map 块/程序化地面/水没有 cullDistance → 天然豁免，不会被雾剔出空洞。
            m_opaqueBuilder->SetMaxViewDistance(
                DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Fog().GetMaxViewDistance());
            m_opaqueBuilder->SetLODSystem(m_context->LODSystem);

            // §4.1b/c/d：缓存表 CRUD 驱动（实体增删改时 MarkDirty，见 SceneConstructor/SceneManager/
            // MeshEditor），BuilderUpload 每帧仅检查脏 → 脏才 Rebuild（缓存表驻留），随后把
            // 八叉树粗筛候选（m_octreeCoarse）分发到桶（桶内容 = 粗筛可见，每帧更新）。
            // 场景过滤保留到分发前（按 SceneTagComponent，Q2 定案），Builder 保持无过滤状态。
            auto *registry = m_editorSceneMgr.GetRegistry();
            auto *cache = m_context->RenderSlotCache;
            if (!registry || !cache)
                return;
            // 2026-08-10 清理：IsDirty/Rebuild 日志已移除（IsDirty=0 恒定已确认——Rebuild 非每帧，
            // 缓存表驻留仅在 CRUD 后重建——见 EngineCoreFixedOverhead.md §一.3）
            if (cache->IsDirty())
                cache->Rebuild(*registry);
            uint64_t activeSceneId = m_editorSceneMgr.GetActiveSceneId();
            cache->Dispatch(*registry, m_octreeCoarse,
                            [activeSceneId, registry](DX12Engine::ECS::Entity entity) -> bool {
                                auto *tag = registry->TryGetComponent<SceneTagComponent>(entity);
                                return tag && tag->sceneId == activeSceneId;
                            });
            m_opaqueBuilder->SetRenderSlotCache(cache);
            m_opaqueBuilder->SetLODSystem(m_context->LODSystem);

            // 水构建器：挂载视锥/相机/LOD/缓存
            if (m_waterBuilder) {
                m_waterBuilder->SetFrustum(&frustum);
                m_waterBuilder->SetCameraPos(camPos);
                m_waterBuilder->SetLODSystem(m_context->LODSystem);
                m_waterBuilder->SetCache(cache);
            }

            // 公告牌构建器：挂载视锥/相机/桶缓存（规则 24：只消费 "billboard" 桶）
            if (m_billboardBuilder) {
                m_billboardBuilder->SetFrustum(&frustum);
                m_billboardBuilder->SetCameraPos(camPos);
                m_billboardBuilder->SetRenderSlotCache(cache);
            }

            // 阴影构建器（2026-12-03 恢复）：只消费 "opaque" 桶 + castsShadow 过滤；
            // **不设视锥**——光源可见的投射者必须入影（S7 §2.1），CPU 侧不做视锥剔除。
            if (m_shadowBuilder) {
                m_shadowBuilder->SetRenderSlotCache(cache);
                m_shadowBuilder->SetLODSystem(m_context->LODSystem);
                m_shadowBuilder->SetCameraPos(camPos);
                // 阴影盒跟随相机且半宽很小（LightManager 默认 60）→ 盒外投射体不画进影子图
                m_shadowBuilder->SetShadowCullRadius(
                    DX12Engine::Renderer::LightManager::GetInstance().GetShadowDistance());
                // 雾的最大可见距离：与主视口剔除同一个数值（FogManager 单一来源）→ 雾吞掉多远，
                //   阴影段的投射体就收到多远，避免给看不见的远处几何白算阴影。
                m_shadowBuilder->SetMaxViewDistance(
                    DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Fog().GetMaxViewDistance());
            }
        })
        .AlwaysRun()
        .Build();

    REGISTER_SYSTEM(EditorBuildOpaque, PreRender, Worker)
        .Func([this](const MessageContext &) { m_opaqueBuilder->BuildOpaqueRenderItemIndirect(); })
        .AlwaysRun()
        .DependsOn("EditorBuilderUpload")
        .Build();

    // ── BuildWater：水构建器（桶模式，消费 "water" 桶，依赖 BuilderUpload）──
    if (m_waterBuilder) {
        REGISTER_SYSTEM(EditorBuildWater, PreRender, Worker)
            .Func([this](const MessageContext &) {
                m_waterBuilder->BuildTyped(*m_editorSceneMgr.GetRegistry(), m_waterQueue);
            })
            .AlwaysRun()
            .DependsOn("EditorBuilderUpload")
            .Build();
    }

    // ── BuildBillboard：公告牌（桶模式，消费 "billboard" 桶，依赖 BuilderUpload）──
    if (m_billboardBuilder) {
        REGISTER_SYSTEM(EditorBuildBillboard, PreRender, Worker)
            .Func([this](const MessageContext &) {
                auto *registry = m_editorSceneMgr.GetRegistry();
                if (!registry)
                    return;
                m_billboardBuilder->BuildTyped(*registry, m_billboardQueue);
            })
            .AlwaysRun()
            .DependsOn("EditorBuilderUpload")
            .Build();
    }

    // ── BuildShadow：阴影投射者渲染项（独立构建器 → 独立段，2026-12-03 恢复）──
    // 与 BuildOpaque 并列、同依赖 BuilderUpload；产物在 EditorFrameAccumFlatten 里作为
    // **追加段**进入全局 CullData/命令缓冲（段表随之加一项），阴影 pass 只消费本段。
    if (m_shadowBuilder) {
        REGISTER_SYSTEM(EditorBuildShadow, PreRender, Worker)
            .Func([this](const MessageContext &) { m_shadowBuilder->BuildIndirect(); })
            .AlwaysRun()
            .DependsOn("EditorBuilderUpload")
            .Build();
    }
}

void Editor::RegisterEditorFrameSync() {

    REGISTER_SYSTEM(EditorFrameAccumFlatten, FrameSync, Worker)
        .Func([this](const MessageContext &) {
            m_frameCullData.clear();
            m_frameDrawCommands.clear();
            m_frameCullSegTable.clear();
            m_frameBatchSegTable.clear();
            m_shadowSegmentIndex = 0xFFFFFFFFu; // 本帧阴影段序号（无阴影段则保持无效）

            uint32_t cmdOffset = 0;
            uint32_t cullOffset = 0;
            {
                const auto &cullData = m_opaqueBuilder->GetIndirectCullData();
                const auto &drawCmds = m_opaqueBuilder->GetIndirectDrawCommands();
                m_frameCullData.insert(m_frameCullData.end(), cullData.begin(), cullData.end());
                m_frameDrawCommands.insert(m_frameDrawCommands.end(), drawCmds.begin(), drawCmds.end());
                // 回填本构建器全局命令偏移（多构建器并行时各占一段；当前单构建器 = 0）
                m_opaqueBuilder->SetGlobalCommandOffset(cmdOffset);
                cullOffset += static_cast<uint32_t>(cullData.size());
                cmdOffset += static_cast<uint32_t>(drawCmds.size());
                // 段表前缀和（累积起始偏移；单段退化 [0]=总长度，CS 不访问）
                m_frameCullSegTable.push_back(cullOffset);
                m_frameBatchSegTable.push_back(cmdOffset);
            }

            // 公告牌段（2026-12-01）：与不透明实体同链路，作为独立段追加。
            // 实例并入**同一个源实例段**（CS 阶段三只绑一对 source/compact），
            // 因此 CullData.srcSlot 需加上不透明实例总数作为全局前缀。
            uint32_t opaqueInstanceTotal = 0;
            for (const auto &batch : m_opaqueBuilder->GetPendingBatches())
                opaqueInstanceTotal += static_cast<uint32_t>(batch.instances.size());

            if (m_billboardBuilder) {
                const auto &bbCull = m_billboardBuilder->GetCullData();
                const auto &bbCmds = m_billboardBuilder->GetCommands();
                if (!bbCull.empty() && !bbCmds.empty()) {
                    for (const auto &cd : bbCull) {
                        auto shifted = cd;
                        shifted.srcSlot += opaqueInstanceTotal;
                        m_frameCullData.push_back(shifted);
                    }
                    m_frameDrawCommands.insert(m_frameDrawCommands.end(), bbCmds.begin(), bbCmds.end());
                    m_billboardBuilder->SetGlobalCommandOffset(cmdOffset);
                    cullOffset += static_cast<uint32_t>(bbCull.size());
                    cmdOffset += static_cast<uint32_t>(bbCmds.size());
                    m_frameCullSegTable.push_back(cullOffset);
                    m_frameBatchSegTable.push_back(cmdOffset);
                }
            }

            // ── 阴影段（2026-12-03 恢复）：独立构建器产物作为**追加段** ──
            // 段语义：groupId = 段内命令索引（每几何一条整区间命令），全局命令索引由
            //   批次段表[seg] + groupId 换算（CS 阶段一）；srcSlot 加全局实例前缀。
            // 消费端（阴影 pass）按 [m_frameBatchSegTable[idx-1], m_frameBatchSegTable[idx]) 取命令区间。
            if (m_shadowBuilder) {
                const auto &sdCull = m_shadowBuilder->GetCullData();
                const auto &sdCmds = m_shadowBuilder->GetCommands();
                if (!sdCull.empty() && !sdCmds.empty()) {
                    const uint32_t bbInstanceTotal = m_billboardBuilder
                                                         ? static_cast<uint32_t>(m_billboardBuilder->GetInstances().size())
                                                         : 0u;
                    const uint32_t shadowSrcPrefix = opaqueInstanceTotal + bbInstanceTotal;
                    for (const auto &cd : sdCull) {
                        auto shifted = cd;
                        shifted.srcSlot += shadowSrcPrefix;
                        m_frameCullData.push_back(shifted);
                    }
                    m_frameDrawCommands.insert(m_frameDrawCommands.end(), sdCmds.begin(), sdCmds.end());
                    m_shadowBuilder->SetGlobalCommandOffset(cmdOffset);
                    cullOffset += static_cast<uint32_t>(sdCull.size());
                    cmdOffset += static_cast<uint32_t>(sdCmds.size());
                    m_frameCullSegTable.push_back(cullOffset);
                    m_frameBatchSegTable.push_back(cmdOffset);
                    m_shadowSegmentIndex = static_cast<uint32_t>(m_frameCullSegTable.size() - 1);
                }
            }
            m_segmentCount = static_cast<uint32_t>(m_frameCullSegTable.size());
        })
        .AlwaysRun()
        .DependsOn("EditorBuildOpaque")
        .DependsOn("EditorBuildShadow")
        .Build();

    // FrameSync 回调：上传合并后 culldata + 合批命令到 GPU RingBuffer（2026-08-18 无桶流程）
    if (m_context->FrameDriver) {
        m_context->FrameDriver->RegisterFrameSyncCallback(
            [this]() {
                auto *frameRes = m_context->FrameResourceManager;
                if (!frameRes)
                    return;
                // 本文件同时有 using namespace DX12Engine 与 DX12Engine::CullingLayer，
                // 故 `CullingLayer::...` 两段式仍二义，必须从根命名空间写全。
                auto &culling = DX12Engine::CullingLayer::CullingLayer::GetInstance();

                // 1. CullData
                D3D12_GPU_VIRTUAL_ADDRESS cullDataAddr = 0;
                if (!m_frameCullData.empty()) {
                    cullDataAddr = frameRes->Allocate("CullData", m_frameCullData.data(),
                                                      static_cast<uint32_t>(m_frameCullData.size() * sizeof(CullData)),
                                                      sizeof(CullData));
                }

                // 2. DrawCommands（CPU 命令模板）/ DrawCommandsUAV（GPU 侧副本）
                //    变量提升到 if 之外：诊断日志需要打印这两个段地址
                D3D12_GPU_VIRTUAL_ADDRESS drawCmdsAddr = 0;
                D3D12_GPU_VIRTUAL_ADDRESS uavAddr = 0;
                if (!m_frameDrawCommands.empty()) {
                    drawCmdsAddr = frameRes->Allocate(
                        "DrawCommands", m_frameDrawCommands.data(),
                        static_cast<uint32_t>(m_frameDrawCommands.size() * sizeof(OpaqueIndirectCommand)),
                        sizeof(OpaqueIndirectCommand));

                    // 2026-12-02 清理：共享段 `DrawCommandsUAV`（按视口分段）**已废弃**——
                    //   每个视口改为在下方 M2-2 块里各自 Allocate `DrawCommandsUAV_V{v}`。
                    //   `uavAddr` 保留为 0（仅诊断字段用，不再注入）。
                }

                // 注入本帧段地址（一帧有效，剔除层 Upload 消费后清零）。
                // 剔除层据此算 FirstElement = (段地址 − 资源基址) / StructureByteStride；
                // 不注入就会退化成资源基址 → FirstElement 恒 0 → 永远读写段内第 0 个元素
                // （进程第一帧的陈旧模板/陈旧剔除数据）。
                // 规范依据：Docs/bugs/BugFix_GPUInstanceData_SRV_StrideAlignment.md
                if (cullDataAddr != 0)
                    culling.SetCullDataAddr(cullDataAddr);
                if (drawCmdsAddr != 0)
                    culling.SetDrawCommandsAddr(drawCmdsAddr);
                // 2026-12-02 清理：不再注入共享 `DrawCommandsUAV` 段地址（共享段已废弃）；
                //   每视口地址由 ViewRegistry 提供，剔除层按视口取用。

                // 3. 段表（culldata 段表 / 批次段表）
                //    变量提升到 if 之外：诊断与剔除层注入都要用
                D3D12_GPU_VIRTUAL_ADDRESS cullSegAddr = 0;
                D3D12_GPU_VIRTUAL_ADDRESS batchSegAddr = 0;
                if (!m_frameCullSegTable.empty()) {
                    uint32_t segCount = static_cast<uint32_t>(m_frameCullSegTable.size());
                    uint32_t segBytes = segCount * sizeof(uint32_t);

                    cullSegAddr =
                        frameRes->Allocate("CullSegTable", m_frameCullSegTable.data(), segBytes, sizeof(uint32_t));
                    batchSegAddr =
                        frameRes->Allocate("BatchSegTable", m_frameBatchSegTable.data(), segBytes, sizeof(uint32_t));
                }

                if (cullSegAddr != 0)
                    culling.SetCullSegTableAddr(cullSegAddr);
                if (batchSegAddr != 0)
                    culling.SetBatchSegTableAddr(batchSegAddr);

                // [Diag] 段地址 vs 资源基址（节流 120 帧）
                // 2026-11-01 修：原诊断把 drawCmdsAddr 误打成 m_frameDrawCommands.empty()（bool → 0x0/0x1）。
                // 「段地址 − 基址」= 本帧在该 ring buffer 段内的字节偏移；若消费侧用资源基址建描述符，
                // 就会恒定读写段内第 0 个元素（陈旧数据）。这组 off= 是验证"段偏移是否接线"的直接依据。
                {
                    static uint32_t s_uploadDiagFrame = 0;
                    if ((++s_uploadDiagFrame % 120) == 1 && m_context->Logging) {
                        auto getBase = [&](const char *name) -> D3D12_GPU_VIRTUAL_ADDRESS {
                            ID3D12Resource *r = frameRes->GetBufferResource(name);
                            return r ? r->GetGPUVirtualAddress() : 0;
                        };
                        auto off = [](D3D12_GPU_VIRTUAL_ADDRESS seg, D3D12_GPU_VIRTUAL_ADDRESS base) -> uint64_t {
                            return seg > base ? (seg - base) : 0ull;
                        };
                        const auto cullBase = getBase("CullData");
                        const auto cmdBase = getBase("DrawCommands");
                        const auto uavBase = getBase("DrawCommandsUAV");
                        const auto cullSegBase = getBase("CullSegTable");
                        const auto batchSegBase = getBase("BatchSegTable");
                        // 2026-12-02 清理：逐帧段地址诊断已移除（cullData）
                    }
                }

                // {
                //     const auto &drawCmds = m_opaqueBuilder->GetIndirectDrawCommands();
                //     const uint32_t needBytes =
                //         static_cast<uint32_t>(drawCmds.size()) * sizeof(DX12Engine::Renderer::OpaqueIndirectCommand);
                //     // 2026-08-25 ringbuffer 化：GetAppendCapacity 返回 DrawCommandsUAV ringbuffer 段容量
                //     // （自带扩容，容量不足时重建为兜底）
                //     if (!culling.IsCullingReady() || culling.GetAppendCapacity() < needBytes) {
                //         culling.CreateCullingPipeline(&m_context->DeviceContext->GetCommandManager());
                //     }
                // }

                // 水队列：ObjectConstants 每帧上传（§10.5 数据上传铁律——Builder 填 CPU 侧
                // worldMatrix/materialIndex，FrameSync 统一从 RingBuffer 分配 + 上传 + 写回地址）
                {
                    auto &waterItems = m_waterQueue.GetItems();
                    for (auto &witem : waterItems) {
                        if (!witem.IsValid())
                            continue;
                        Renderer::ObjectConstants objCB = {};
                        XMStoreFloat4x4(&objCB.World, witem.worldMatrix);
                        XMStoreFloat4x4(&objCB.WorldInvTranspose,
                                        XMMatrixTranspose(XMMatrixInverse(nullptr, witem.worldMatrix)));
                        objCB.MaterialIndex = witem.materialIndex;
                        objCB.ReceiveShadow = 0;
                        witem.objectCBAddress = frameRes->Allocate(
                            "ObjectCB", &objCB, static_cast<uint32_t>(sizeof(Renderer::ObjectConstants)));
                    }
                }

                // 2026-08-23 批次模式：合并上传实例数据（builder 按批生成批内连续实例数组 m_pendingBatches，
                // 批间也按序连续）→ 一次性 Allocate("Instance") 上传到 RingBuffer 段 → 段基址经
                // SetInstanceSegmentAddr 存剔除层/渲染器（ExecuteIndirect 前 t12 绑定；VS gInstanceData
                // [gStartInstance + instanceID]，gStartInstance = 命令 startInst = 批前缀和——着色器
                // 间接绘制不递增实例化 ID，批偏移经 root constant 补齐）。每帧全量重建（批数据帧末清空）。
                {
                    auto &batches = m_opaqueBuilder->GetPendingBatches();
                    // 公告牌实例并入同一源实例段（CS 阶段三只绑一对 source/compact）
                    uint32_t opaqueTotal = 0;
                    for (const auto &batch : batches)
                        opaqueTotal += static_cast<uint32_t>(batch.instances.size());
                    const uint32_t bbTotal =
                        m_billboardBuilder ? static_cast<uint32_t>(m_billboardBuilder->GetInstances().size()) : 0u;
                    // 阴影段实例（2026-12-03）：排在 opaque / billboard 之后——与 FrameAccumFlatten 的
                    // srcSlot 全局前缀口径**必须一致**（opaqueInstanceTotal + bbTotal）。
                    const uint32_t sdTotal =
                        m_shadowBuilder ? static_cast<uint32_t>(m_shadowBuilder->GetInstances().size()) : 0u;
                    const uint32_t total = opaqueTotal + bbTotal + sdTotal;

                    {
                        // 变量提升到 if 之外：剔除层注入需要这两个段地址
                        D3D12_GPU_VIRTUAL_ADDRESS instanceSegAddr = 0;
                        D3D12_GPU_VIRTUAL_ADDRESS compactSegAddr = 0;
                        if (total > 0) {
                            std::vector<Renderer::InstanceData> merged;
                            merged.reserve(total);
                            for (auto &batch : batches)
                                merged.insert(merged.end(), batch.instances.begin(), batch.instances.end());
                            if (bbTotal > 0) {
                                const auto &bbInst = m_billboardBuilder->GetInstances();
                                merged.insert(merged.end(), bbInst.begin(), bbInst.end());
                            }
                            if (sdTotal > 0) {
                                const auto &sdInst = m_shadowBuilder->GetInstances();
                                merged.insert(merged.end(), sdInst.begin(), sdInst.end());
                            }
                            // 显式传 sizeof(InstanceData) 作 alignment：文档要求「分配段起始偏移按
                            // StructureByteStride 对齐」（Instance 作为根 SRV 虽不做 FirstElement 除法，
                            // 但 t12 的紧凑列表与它共用同一 stride，保持对齐可避免后续换算隐患）
                            instanceSegAddr = frameRes->Allocate(
                                "Instance", merged.data(),
                                static_cast<uint32_t>(merged.size() * sizeof(Renderer::InstanceData)),
                                sizeof(Renderer::InstanceData));

                            // 2026-12-02 Step 2 修正（关键：写穿环形缓冲的直接原因）：
                            //   着色器阶段三的每视口步长是 **gInstanceCount = CullData 条数**
                            //   （params.instanceCount 来自 m_frameCullData.size()），
                            //   而此处原先按 `total`（合并实例数）分配——两者实测不等
                            //   （City：CullData 2012 vs 合并实例 1991），于是视口 1 的区段
                            //   起点 = 1×2012 已越过按 1991×2 分配的段尾 → 写穿相邻环形段
                            //   → 长跑后渐进出错（阴影采样结果逐步变坏）。
                            //   修法：分配步长与着色器口径一致，取两者较大者兜底。
                            // 2026-12-02 清理：共享段 `CompactInstanceData`（按视口区段 ×V 扩容）**已废弃**——
                            //   每个视口在下方 M2-2 块各自 Allocate `CompactInstanceData_V{v}`
                            //   （容量 = 单视口实例数，不再需要 v*N 步长）。
                            compactSegAddr = 0;
                        }
                        batches.clear();

                        if (instanceSegAddr != 0)
                            culling.SetInstanceSegmentAddr(instanceSegAddr);
                        // 2026-12-02 清理：不再注入共享 `CompactInstanceData` 段地址（共享段已废弃）

                        // ── 2026-12-02：**每视口独立缓冲（唯一路径）** ──
                        //   共享段已删除（不再有"一份缓冲装 V 段"与 v*B/v*N 索引）。
                        //   逐个视口 Allocate 自己的 `DrawCommandsUAV_V{v}` / `CompactInstanceData_V{v}`，
                        //   并把真实地址登记进 ViewRegistry（`SetViewSlotIndex/SetViewElementMultiplier`
                        //   由 CullingLayer 按视口切换）。
                        {
                            auto &viewReg = DX12Engine::ViewLayer::ViewRegistry::GetInstance();
                            const uint32_t viewsToAlloc =
                                DX12Engine::CullingLayer::CullingResourceManager::kMaxCullingViews;
                            // 本帧"输出已写入"标记清零：消费者（阴影）据此判断能否消费，避免读模板/旧数据
                            viewReg.ResetFrameWritten();
                            const uint32_t cmdBytes = static_cast<uint32_t>(m_frameDrawCommands.size() *
                                                                            sizeof(OpaqueIndirectCommand));
                            const uint32_t cmpBytes =
                                static_cast<uint32_t>(m_frameCullData.size() * sizeof(Renderer::InstanceData));
                            for (uint32_t v = 0; v < viewsToAlloc && cmdBytes > 0 && cmpBytes > 0; ++v) {
                                const std::string cmdName = "DrawCommandsUAV_V" + std::to_string(v);
                                const std::string cmpName = "CompactInstanceData_V" + std::to_string(v);
                                DX12Engine::ViewLayer::ViewResources res{};
                                res.cmdAddr =
                                    frameRes->Allocate(cmdName, nullptr, cmdBytes, sizeof(OpaqueIndirectCommand));
                                res.compactAddr =
                                    frameRes->Allocate(cmpName, nullptr, cmpBytes, sizeof(Renderer::InstanceData));
                                res.batchCount = static_cast<uint32_t>(m_frameDrawCommands.size());
                                res.instanceCount = static_cast<uint32_t>(m_frameCullData.size());
                                viewReg.SetResources(v, res);
                            }
                        }

                        // [Diag] 实例与紧凑列表的段偏移（与上面那条同为 120 帧节流口径）。
                        // 若这两项 off 恒为 0，说明批数据没进来（Instance 从未 Allocate）→
                        // 阶段三读的是段内未初始化内存，画面必然错乱。
                        {
                            static uint32_t s_instDiagFrame = 0;
                            if ((++s_instDiagFrame % 120) == 1 && m_context->Logging) {
                                auto getBase = [&](const char *name) -> D3D12_GPU_VIRTUAL_ADDRESS {
                                    ID3D12Resource *r = frameRes->GetBufferResource(name);
                                    return r ? r->GetGPUVirtualAddress() : 0;
                                };
                                auto off = [](D3D12_GPU_VIRTUAL_ADDRESS seg,
                                              D3D12_GPU_VIRTUAL_ADDRESS base) -> uint64_t {
                                    return seg > base ? (seg - base) : 0ull;
                                };
                                const auto instBase = getBase("Instance");
                                const auto compactBase = getBase("CompactInstanceData");
                                // 2026-12-02 清理：逐帧段地址诊断已移除（inst）
                            }
                        }
                    }
                }
            },
            "FrameSync_EditorUploadInstanceData");
    }
}
