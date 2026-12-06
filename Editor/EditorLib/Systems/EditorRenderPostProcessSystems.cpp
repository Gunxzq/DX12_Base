#include "Editor.h"
#include "Container/ViewportHost/EditorViewport.h" // m_viewport（GetDepthResource/GetDepthSRV/GetGBuffer*/GetSceneColor*）
#include "Event/MessageDispatcher.h"
#include "Framework/SystemRegistry.h"
#include "Renderer/Effects/AO/AmbientOcclusionManager.h" // SSAO（depth + 法线 → 环境光遮蔽图）
#include "Renderer/Effects/Hzb/HzbManager.h"             // HZB（深度图 → mip 链）
#include "Renderer/Effects/SSR/SsrManager.h"             // SSR（屏幕空间反射）
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/World/Environment/Sky/SkyboxManager.h" // GetCubeSRV（SSR 未命中/出屏的环境补偿源）
#include "Scheduler/FrameDriver.h"
#include <DirectXMath.h>
#include <cmath> // fabsf（HZB 脏判定：ViewProj 逐元素比较）

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::World; // 环境/场景管理器已迁入 World
using namespace DX12Engine::Resource;
using namespace DX12Engine::Scheduler;
using namespace DX12Engine::ECS;

void Editor::RegisterEditorPostProcessSystems() {
    SystemRegistry::Register(
        {.name = "EditorHzbBuildSystem",
         .func =
             [this](const MessageContext &) {
                 // system 内早退（2026-12-04）：管线开着 **且** 本相位在当前上下文允许 → 否则直接 return
                 if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                     !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::HZB_Build))
                     return;
                 auto &hzbMgr = DX12Engine::Renderer::HzbManager::GetInstance();
                 // 资源可用性检查必须全部在 Acquire 之前完成（API_Constraints.md 附录 §1：
                 // early-return 不能发生在分配器获取之后，否则 cmdH/allocH 每帧泄漏）
                 if (!hzbMgr.IsInitialized())
                     return;
                 ID3D12Resource *depthRes = m_viewport ? m_viewport->GetDepthResource() : nullptr;
                 D3D12_GPU_DESCRIPTOR_HANDLE depthSRV =
                     m_viewport ? m_viewport->GetDepthSRV() : D3D12_GPU_DESCRIPTOR_HANDLE{};
                 if (!depthRes || depthSRV.ptr == 0)
                     return;

                 // ── 频率：剔除链只在"深度可能变化"时重建（定案 HzbChainModel.md §4.2）──
                 // 管理器只看 dirty（机制），"该不该建"由本层决定（功能）。
                 // 静态场景（City：entityMotionPolicy=static）下主相机 ViewProj 变化即深度变化；
                 // 接入动态实体/形变内容后，必须把那些变化也纳入 MarkDirty，否则 HZB 会过期。
                 // 早退在 Acquire 之前（API_Constraints.md 附录 §1：避免 cmdH/allocH 泄漏）
                 {
                     static DirectX::XMFLOAT4X4 s_lastViewProj{};
                     static bool s_hasLast = false;
                     static uint64_t s_lastSceneId = UINT64_MAX;
                     DirectX::XMFLOAT4X4 cur{};
                     DirectX::XMStoreFloat4x4(&cur, m_context->CameraMgr->GetMainCamera().ViewProjMatrix);
                     const uint64_t sceneId = m_sceneEditor.GetActiveSceneId();
                     // 场景切换 = 内容全变，即便相机没动也必须重建
                     bool changed = !s_hasLast || sceneId != s_lastSceneId;
                     if (!changed) {
                         const float *a = reinterpret_cast<const float *>(&cur);
                         const float *b = reinterpret_cast<const float *>(&s_lastViewProj);
                         for (int i = 0; i < 16; ++i) {
                             if (fabsf(a[i] - b[i]) > 1e-6f) {
                                 changed = true;
                                 break;
                             }
                         }
                     }
                     if (changed) {
                         // 只声明"深度可能变化"；建不建由管理器 NeedsBuild 决定
                         hzbMgr.MarkDirty();
                         s_lastViewProj = cur;
                         s_lastSceneId = sceneId;
                         s_hasLast = true;
                     }
                 }

                 // 深度源表（2026-11-30 多视口修正）：当前仅主视口 depth 一个源（id=0）；
                 // 将来阴影视口/多视口在此按 sourceId 追加，链在自己的 depthSourceId 上取源。
                 DX12Engine::Renderer::HzbDepthSource depthSources[1] = {};
                 depthSources[0].resource = depthRes;
                 depthSources[0].srv = depthSRV;
                 depthSources[0].valid = true;
                 // 构建端不再需要投影 Z 行系数：HZB 内容恒为 NDC 原样值（2026-12-01 定案），
                 // 线性化由消费端（如 SSR 的 LinearizeNdc）在比较时自行处理。

                 // 自动化：每帧调一次批量更新；没有"待建且源可用"的链时连命令列表都不取。
                 // （当前只有 OnDemand 的剔除链 → 静止恒 false；接入 EveryFrame 射线链后恒 true）
                 if (!hzbMgr.HasPendingBuild(depthSources, 1))
                     return;

                 auto &cmdMgr = m_context->DeviceContext->GetCommandManager();
                 uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                 auto allocH = cmdMgr.AcquireAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                 auto *alloc = cmdMgr.GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                 auto cmdH = cmdMgr.AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                 auto cmd = cmdMgr.GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                 // HZB 生成（深度图 → mip 链；内部对称屏障：COMMON→SRV/UAV→COMMON，规则 10）
                 hzbMgr.UpdateAndBuild(cmd, depthSources, 1);

                 cmd.Close();
                 m_context->FrameDriver->SubmitRenderCommand(RenderPhase::HZB_Build, cmdH);
                 uint64_t seq = m_context->GetNextSequence();
                 m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
             },
         .phase = TaskPhase::Render,
         .threadType = ThreadType::Render,
         .priority = TaskPriority::Normal,
         .renderPhase = RenderPhase::HZB_Build,
         .alwaysRun = true});

    // ── EditorSsaoRenderSystem：SSAO 生成（RenderPhase::DynamicAOcclusion，HZB_Build 后、Lighting 前） ──
    // 对齐 Game 端 RegisterSsaoSystem（GameRenderPipeline.cpp L1348）：读取 G-buffer 法线 + 主深度，
    // 经 AmbientOcclusionManager::Execute（SSAO compute + Blur）生成环境光遮蔽图，供 Lighting 采样。
    // 对称屏障（规则 10）：入口 depth/法线 COMMON→PSR + ambient0/1 COMMON→RENDER_TARGET，出口对称恢复。
    SystemRegistry::Register(
        {.name = "EditorSsaoRenderSystem",
         .func =
             [this](const MessageContext &) {
                 if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                     !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::DynamicAOcclusion))
                     return;
                 auto &aoMgr = DX12Engine::Renderer::AmbientOcclusionManager::GetInstance();
                 // 资源可用性检查必须全部在 Acquire 之前完成（规则 26：early-return 先于分配器获取）
                 if (!aoMgr.IsInitialized() || !m_viewport)
                     return;
                 D3D12_GPU_DESCRIPTOR_HANDLE depthSRV = m_viewport->GetDepthSRV();
                 D3D12_GPU_DESCRIPTOR_HANDLE normalSRV = m_viewport->GetGBufferSRV(
                     static_cast<int>(DX12Engine::Renderer::WindowFrameResources::GBufferSlot::Normal));
                 if (depthSRV.ptr == 0 || normalSRV.ptr == 0)
                     return;

                 auto &cmdMgr = m_context->DeviceContext->GetCommandManager();
                 uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                 auto allocH = cmdMgr.AcquireAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                 auto *alloc = cmdMgr.GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                 auto cmdH = cmdMgr.AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                 auto cmd = cmdMgr.GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                 // 入口屏障：depth/法线 COMMON → PSR；ambient0/1 COMMON → RENDER_TARGET（规则 10 对称）
                 auto barrier = [&](ID3D12Resource *res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                     if (!res)
                         return;
                     auto b = CD3DX12_RESOURCE_BARRIER::Transition(res, from, to);
                     cmd.Get()->ResourceBarrier(1, &b);
                 };
                 barrier(m_viewport->GetDepthResource(), D3D12_RESOURCE_STATE_COMMON,
                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                 barrier(m_viewport->GetGBufferResource(
                             static_cast<int>(DX12Engine::Renderer::WindowFrameResources::GBufferSlot::Normal)),
                         D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                 barrier(aoMgr.GetAmbientResource0(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
                 barrier(aoMgr.GetAmbientResource1(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);

                 // 视口/裁剪（新分配的命令列表无默认视口——规则 4）
                 D3D12_VIEWPORT vp = {0, 0, (float)m_viewport->GetWidth(), (float)m_viewport->GetHeight(), 0, 1};
                 D3D12_RECT sr = {0, 0, (LONG)m_viewport->GetWidth(), (LONG)m_viewport->GetHeight()};
                 cmd.Get()->RSSetViewports(1, &vp);
                 cmd.Get()->RSSetScissorRects(1, &sr);

                 // 相机矩阵（row_major 存储，规则 13）
                 DirectX::XMFLOAT4X4 view = {}, proj = {};
                 const auto &cam = m_context->CameraMgr->GetMainCamera();
                 DirectX::XMStoreFloat4x4(&view, cam.ViewMatrix);
                 DirectX::XMStoreFloat4x4(&proj, cam.ProjMatrix);

                 // SSAO 生成（depth + 法线 → 环境光遮蔽图；内部 SSAO compute + Blur）
                 aoMgr.Execute(cmd.Get(), depthSRV, normalSRV, view, proj);

                 // 出口屏障：ambient0/1 RENDER_TARGET → COMMON；depth/法线 PSR → COMMON（对称恢复，规则 10）
                 barrier(aoMgr.GetAmbientResource0(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
                 barrier(aoMgr.GetAmbientResource1(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
                 barrier(m_viewport->GetGBufferResource(
                             static_cast<int>(DX12Engine::Renderer::WindowFrameResources::GBufferSlot::Normal)),
                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                 barrier(m_viewport->GetDepthResource(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                         D3D12_RESOURCE_STATE_COMMON);

                 cmd.Close();
                 m_context->FrameDriver->SubmitRenderCommand(RenderPhase::DynamicAOcclusion, cmdH);
                 uint64_t seq = m_context->GetNextSequence();
                 m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
             },
         .phase = TaskPhase::Render,
         .threadType = ThreadType::Render,
         .priority = TaskPriority::Normal,
         .renderPhase = RenderPhase::DynamicAOcclusion,
         .alwaysRun = true});

    // ── EditorSsrRenderSystem：屏幕空间反射（RenderPhase::SSR，Lighting 后、Transparent 前） ──
    // 全屏 quad 一次 HZB 层级步进：输入 G-buffer（法线/深度/材质粗糙度）+ HZB + sceneColor
    // （Lighting 输出）→ 输出半分辨率反射图（SsrManager 持有）。水/光滑表面在 Transparent 采样。
    // 对称屏障（规则 10）：入口 G-buffer/HZB/sceneColor COMMON→PSR，出口恢复 COMMON。
    SystemRegistry::Register(
        {.name = "EditorSsrRenderSystem",
         .func =
             [this](const MessageContext &) {
                 if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                     !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::SSR))
                     return;
                 auto &ssrMgr = DX12Engine::Renderer::SsrManager::GetInstance();
                 // 资源可用性检查必须全部在 Acquire 之前完成（规则 26：early-return 先于分配器获取）
                 if (!ssrMgr.IsInitialized() || !m_viewport)
                     return;
                 D3D12_GPU_DESCRIPTOR_HANDLE normalSRV = m_viewport->GetGBufferSRV(
                     static_cast<int>(DX12Engine::Renderer::WindowFrameResources::GBufferSlot::Normal));
                 D3D12_GPU_DESCRIPTOR_HANDLE depthSRV = m_viewport->GetDepthSRV(); // 深度
                 D3D12_GPU_DESCRIPTOR_HANDLE materialSRV = m_viewport->GetGBufferSRV(static_cast<int>(
                     DX12Engine::Renderer::WindowFrameResources::GBufferSlot::Material)); // R=金属度 G=粗糙度 B=AO
                 // 2026-12-01：HZB 射线链停用（不参与门控）——SSR 只依赖 G-buffer + sceneColor。
                 // 原 `hzbSRV.ptr == 0 → return` 会在射线链缺失时让整条 SSR 系统静默不录制任何命令
                 // （RenderDoc 看不到 pass、反射图无中间结果），这是本次"SSR 不执行"的直接门槛。
                 D3D12_GPU_DESCRIPTOR_HANDLE hzbSRV = ssrMgr.GetHzbSRV(); // 仅作可选绑定，允许为空
                 D3D12_GPU_DESCRIPTOR_HANDLE sceneColorSRV = m_viewport->GetSceneColorSRV(); // Lighting 输出
                 if (normalSRV.ptr == 0 || depthSRV.ptr == 0 || materialSRV.ptr == 0 || sceneColorSRV.ptr == 0)
                     return;

                 auto &cmdMgr = m_context->DeviceContext->GetCommandManager();
                 uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                 auto allocH = cmdMgr.AcquireAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                 auto *alloc = cmdMgr.GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                 auto cmdH = cmdMgr.AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                 auto cmd = cmdMgr.GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                 // 入口屏障：G-buffer/HZB/sceneColor COMMON → PIXEL_SHADER_RESOURCE（规则 10 对称）
                 auto barrierToPSR = [&](ID3D12Resource *res) {
                     if (!res)
                         return;
                     auto b = CD3DX12_RESOURCE_BARRIER::Transition(res, D3D12_RESOURCE_STATE_COMMON,
                                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                     cmd.Get()->ResourceBarrier(1, &b);
                 };
                 barrierToPSR(m_viewport->GetGBufferResource(
                     static_cast<int>(DX12Engine::Renderer::WindowFrameResources::GBufferSlot::Normal)));
                 barrierToPSR(m_viewport->GetDepthResource());
                 barrierToPSR(m_viewport->GetGBufferResource(
                     static_cast<int>(DX12Engine::Renderer::WindowFrameResources::GBufferSlot::Material)));
                 barrierToPSR(ssrMgr.GetHzbResource()); // 射线链（NDC/Max=最近面），与 hzbSRV 同源
                 barrierToPSR(m_viewport->GetSceneColorResource());

                 // 相机矩阵（row_major，规则 13——SSR.hlsl 声明 row_major float4x4）
                 DirectX::XMFLOAT4X4 viewProj = {}, invViewProj = {};
                 DirectX::XMFLOAT3 cameraPos = {};
                 const auto &cam = m_context->CameraMgr->GetMainCamera();
                 DirectX::XMStoreFloat4x4(&viewProj, cam.ViewProjMatrix);
                 DirectX::XMStoreFloat4x4(&invViewProj, cam.InverseViewProj);
                 cameraPos = {cam.Position.x, cam.Position.y, cam.Position.z};
                 // 投影矩阵 Z 行系数（与本帧 HZB 构建链使用同一来源，保证两侧度量一致）
                 DirectX::XMFLOAT4X4 ssrProj{};
                 DirectX::XMStoreFloat4x4(&ssrProj, cam.ProjMatrix);

                 // SSR 生成（G-buffer/HZB/sceneColor → 半分辨率反射图；内部 RTV 屏障，规则 10）
                 // 随机采样相位：与 TAA 共用 FrameCount（契约见 TemporalAA.md §8）
                 ssrMgr.SetFrameIndex(m_context->FrameDriver->GetFrameStats().frameNumber);
                 ssrMgr.Execute(cmd, normalSRV, depthSRV, materialSRV, hzbSRV, sceneColorSRV, viewProj, invViewProj,
                                cameraPos, ssrProj.m[2][2], ssrProj.m[3][2]);

                 // ── SSR 合成（全场景光滑表面）：反射图按菲涅尔叠加到 sceneColor ──
                 // 2026-12-01：为验证 mip 选层 / 双边滤波上采样 / 环境补偿而重新打开。
                 // 历史背景：2026-08-12 前后打开过两次均出现"画面颠倒/变灰"，未定性（怀疑写入链路
                 // VS/视口/RTV 或反射图内容），随后关闭止损。本次打开后若复现，按同一路径定位：
                 // RenderDoc 先看 EID/pass 身份 → 再看 sceneColor 拷贝是否正确 → 最后看反射图内容。
                 constexpr bool kSsrCompositeEnabled = true;
                 if (kSsrCompositeEnabled) {
                     // 合成基底 = sceneColor 拷贝到预水快照（避免合成 RTV 输出 + SRV 输入同资源冲突；
                     // 预水快照复用为基底——水已改用反射图，不再依赖其内容）
                     ID3D12Resource *preWaterRes = m_viewport->GetPreWaterSceneColorResource();
                     ID3D12Resource *sceneColorRes2 = m_viewport->GetSceneColorResource();
                     if (preWaterRes && sceneColorRes2) {
                         // sceneColor PSR（入口已转）→ COPY_SOURCE；预水快照 COMMON → COPY_DEST
                         auto scCopySrc = CD3DX12_RESOURCE_BARRIER::Transition(
                             sceneColorRes2, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_COPY_SOURCE);
                         cmd.Get()->ResourceBarrier(1, &scCopySrc);
                         auto pwCopyDst = CD3DX12_RESOURCE_BARRIER::Transition(preWaterRes, D3D12_RESOURCE_STATE_COMMON,
                                                                               D3D12_RESOURCE_STATE_COPY_DEST);
                         cmd.Get()->ResourceBarrier(1, &pwCopyDst);
                         cmd.Get()->CopyResource(preWaterRes, sceneColorRes2); // 基底 = SSR 前场景
                         auto pwToPSR = CD3DX12_RESOURCE_BARRIER::Transition(
                             preWaterRes, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                         cmd.Get()->ResourceBarrier(1, &pwToPSR);
                         auto scToRT = CD3DX12_RESOURCE_BARRIER::Transition(
                             sceneColorRes2, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
                         cmd.Get()->ResourceBarrier(1, &scToRT);

                         // 合成（CompositePS：基底 + 反射图 + G-buffer → sceneColor；反射图屏障在 SsrManager 内部）
                         // 环境 Cubemap = 未命中/出屏的 (1-A) 补偿源（SkyboxManager 已内置 BlackCube fallback）
                         D3D12_CPU_DESCRIPTOR_HANDLE sceneRTV = m_viewport->GetRTVHandle();
                         D3D12_GPU_DESCRIPTOR_HANDLE envSRV = DX12Engine::World::SkyboxManager::GetInstance().GetCubeSRV();
                         ssrMgr.Composite(cmd, sceneRTV, m_viewport->GetPreWaterSceneColorSRV(), normalSRV, depthSRV,
                                          materialSRV, envSRV);

                         // 出口：预水快照 PSR → COMMON；sceneColor RENDER_TARGET → COMMON（规则 10 对称）
                         auto pwBack = CD3DX12_RESOURCE_BARRIER::Transition(
                             preWaterRes, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                         cmd.Get()->ResourceBarrier(1, &pwBack);
                         auto scBack = CD3DX12_RESOURCE_BARRIER::Transition(
                             sceneColorRes2, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
                         cmd.Get()->ResourceBarrier(1, &scBack);
                     }
                 } // if (kSsrCompositeEnabled)

                 // 出口屏障：全部 PSR → COMMON（对称恢复，规则 10）
                 auto barrierFromPSR = [&](ID3D12Resource *res) {
                     if (!res)
                         return;
                     auto b = CD3DX12_RESOURCE_BARRIER::Transition(res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                                   D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &b);
                 };
                 barrierFromPSR(m_viewport->GetGBufferResource(
                     static_cast<int>(DX12Engine::Renderer::WindowFrameResources::GBufferSlot::Normal)));
                 barrierFromPSR(m_viewport->GetDepthResource());
                 barrierFromPSR(m_viewport->GetGBufferResource(
                     static_cast<int>(DX12Engine::Renderer::WindowFrameResources::GBufferSlot::Material)));
                 barrierFromPSR(ssrMgr.GetHzbResource()); // 与入口对称（规则 10）
                 barrierFromPSR(m_viewport->GetSceneColorResource());

                 cmd.Close();
                 m_context->FrameDriver->SubmitRenderCommand(RenderPhase::SSR, cmdH);
                 uint64_t seq = m_context->GetNextSequence();
                 m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
             },
         .phase = TaskPhase::Render,
         .threadType = ThreadType::Render,
         .priority = TaskPriority::Normal,
         .renderPhase = RenderPhase::SSR,
         .alwaysRun = true});
}
