#include "Editor.h"
#include "Event/MessageDispatcher.h"
#include "Framework/SystemRegistry.h"
#include "Logger/Logger.h" // 2026-08-19：backbuffer 录制索引诊断（显式 include，不依赖传递链）
#include "Platform/Windows/Window.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Scene/CameraManager.h"
#include "Scheduler/FrameDriver.h"

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;
using namespace DX12Engine::Scheduler;
using namespace DX12Engine::ECS;

// ========================================================================
// Editor::RegisterEditorCoreSystems — 引擎级 System 注册（EditorEngineSystems.cpp）
//
// 拆分来源：Editor.cpp（2026-08-19 重构——Editor.cpp 2880 行拆分为多个文件）。
// 内容：WindowResizeSystem / FullscreenSystem / EditorMainClearSystem /
//       EditorCullingCameraUpdate / PreviewRenderSystem / AnimationViewportRenderSystem。
// 八叉树粗筛（EditorOctreeCulling）单独在 EditorOctreeCullingSystem.cpp。
// ========================================================================
void Editor::RegisterEditorCoreSystems() {
    // WindowResizeSystem
    SystemRegistry::Register({.name = "WindowResizeSystem",
                              .func =
                                  [this](const MessageContext &ctx) {
                                      uint32_t width = ctx.GetLow32();
                                      uint32_t height = ctx.GetHigh32();
                                      if (m_context && m_context->DeviceContext) {
                                          m_context->DeviceContext->OnResize(width, height);
                                      }
                                      if (m_context && m_context->CameraMgr) {
                                          m_context->CameraMgr->OnResize(width, height);
                                      }
                                      // SSAO RT 尺寸【不】跟随窗口——2026-08-12 修复：必须跟随 viewport
                                      // （ImGui 面板）尺寸，与 HZB/SSR 一致（见 EditorCameraUpdate 视口尺寸
                                      // 检查处 aoMgr.OnResize(vpW,vpH)）。窗口尺寸 ≠ 面板尺寸时若在此重建 →
                                      // SSAO 图与 viewport 错位 → Lighting 采样错乱 → 反射图垃圾值/颜色颠倒
                                      // HZB 尺寸【不】跟随窗口——必须跟随 viewport（ImGui 面板）尺寸，
                                      // 与深度图一致（见 EditorCameraUpdate 视口尺寸检查处 hzbMgr.OnResize(vpW,vpH)）。
                                      // 窗口尺寸 ≠ 面板尺寸时若在此重建 → HZB 与深度图错位 → 遮挡测试采样错乱
                                  },
                              .phase = TaskPhase::EarlyUpdate,
                              .threadType = ThreadType::Main,
                              .interestedMessages = {Event::WindowResizeEvent::StaticTypeHash}});

    // FullscreenSystem
    SystemRegistry::Register({.name = "FullscreenSystem",
                              .func =
                                  [this](const MessageContext &ctx) {
                                      bool bRequestFullscreen = ctx.GetLow32() != 0;
                                      m_context->Window->SetFullscreen(bRequestFullscreen);
                                  },
                              .phase = TaskPhase::EarlyUpdate,
                              .threadType = ThreadType::Main,
                              .priority = TaskPriority::High,
                              .interestedMessages = {Event::FullscreenToggleEvent::StaticTypeHash}});

    // ── EditorMainClearSystem：清除交换链 backbuffer + depth ──
    SystemRegistry::Register(
        {.name = "EditorMainClearSystem",
         .func =
             [this](const MessageContext &) {
                 if (!m_context || !m_context->DeviceContext)
                     return;

                 auto *deviceCtx = m_context->DeviceContext;
                 auto &cmdMgr = deviceCtx->GetCommandManager();

                 uint64_t completedFence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                 auto allocHandle = cmdMgr.AcquireAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(completedFence);
                 auto *alloc = cmdMgr.GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocHandle);
                 auto cmdHandle = cmdMgr.AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                 auto cmdList = cmdMgr.GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdHandle);

                 auto backBuffer = m_context->GetBackBuffer();
                 auto rtvHandle = deviceCtx->GetCurrentBackBufferView();
                 auto dsvHandle = deviceCtx->GetDepthStencilView();

                 // Barrier: PRESENT → RENDER_TARGET
                 D3D12_RESOURCE_BARRIER barrier = {};
                 barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                 barrier.Transition.pResource = backBuffer;
                 barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                 barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                 barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                 cmdList.Get()->ResourceBarrier(1, &barrier);

                 // 深度缓冲从 DEPTH_WRITE → DEPTH_WRITE（保持状态，仅为一致性）
                 // 注：深度缓冲初始状态为 DEPTH_WRITE，无需转换

                 // Clear backbuffer + depth
                 const float clearColor[] = {0.0f, 0.0f, 0.0f, 0.0f};
                 cmdList.Get()->ClearRenderTargetView(rtvHandle, clearColor, 0, nullptr);
                 cmdList.Get()->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
                                                      0.0f, 0, 0, nullptr); // Reversed-Z：远值 = 0

                 // 设置视口 + 裁剪矩形
                 const auto &viewport = deviceCtx->GetViewport();
                 const auto &scissorRect = deviceCtx->GetScissorRect();
                 cmdList.Get()->RSSetViewports(1, &viewport);
                 cmdList.Get()->RSSetScissorRects(1, &scissorRect);
                 cmdList.Get()->OMSetRenderTargets(1, &rtvHandle, FALSE, &dsvHandle);

                 // Barrier 回退: RENDER_TARGET → PRESENT
                 barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                 barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                 cmdList.Get()->ResourceBarrier(1, &barrier);

                 cmdList.Close();
                 // 2026-08-15 派生渲染项阶段：阴影贴图（派生渲染项首例）提交到 RenderPhase::DerivedCollect
                 // （Dispatch 后、PrePass 前——PrePass 深度/遮挡消费阴影贴图；与 .renderPhase 字段一致）
                 m_context->FrameDriver->SubmitRenderCommand(RenderPhase::DerivedCollect, cmdHandle);

                 uint64_t seq = m_context->GetNextSequence();
                 cmdMgr.ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocHandle, seq);
             },
         .phase = TaskPhase::Render,
         .threadType = ThreadType::Render,
         .priority = TaskPriority::Normal,
         .renderPhase = RenderPhase::DerivedCollect,
         .alwaysRun = true});

    // 2026-11-01 移除：原 EditorCullingCameraUpdate（LateUpdate）只把预测相机写进
    // GameContext::predictedCameraData 供其它系统读。该成员已删（预测相机 = 主相机衍生视图，
    // 改为消费方各自向 CameraMgr 即时索取），此系统只剩一次无人消费的计算，故删除。
    // 后续若引入 FrameViews/视口聚合器（见 Docs/todos/ViewportAggregator_Replan.md），
    // 每帧视图快照将由聚合器统一生成，届时在此处接回。

    // ── PreviewRenderSystem：遍历预览上下文，直接调用渲染回调 ──
    SystemRegistry::Register({.name = "PreviewRenderSystem",
                              .func =
                                  [this](const MessageContext &) {
                                      if (!m_isInitialized)
                                          return;
                                      m_previewManager.RenderPreviews();
                                  },
                              .phase = TaskPhase::Render,
                              .threadType = ThreadType::Render,
                              .priority = TaskPriority::Low,
                              .renderPhase = RenderPhase::PostProcess,
                              .alwaysRun = true});

    // ── AnimationViewportRenderSystem：渲染动画视口静态帧（独立于预览池） ──
    SystemRegistry::Register({.name = "AnimationViewportRenderSystem",
                              .func =
                                  [this](const MessageContext &) {
                                      if (!m_isInitialized)
                                          return;
                                      m_animViewportPanel.RenderFrame();
                                  },
                              .phase = TaskPhase::Render,
                              .threadType = ThreadType::Render,
                              .priority = TaskPriority::Low,
                              .renderPhase = RenderPhase::PostProcess,
                              .alwaysRun = true});
}
