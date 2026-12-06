#include "Editor.h"
#include "Container/ViewportHost/EditorViewport.h" // m_viewport（GetSceneColorResource/GetDepthResource/GetRTVHandle/GetDSVHandle）
#include "Event/MessageDispatcher.h"
#include "Framework/SystemRegistry.h"
#include "Renderer/Debug/WireframeManager.h" // 调试线框叠加（WireframeManager::Draw）
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Scheduler/FrameDriver.h"

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::World; // 环境/场景管理器已迁入 World
using namespace DX12Engine::Resource;
using namespace DX12Engine::Scheduler;
using namespace DX12Engine::ECS;

// ========================================================================
// EditorWireframeRenderSystem：调试线框叠加（PostProcess 阶段，Skybox 之后）
//
// 设计要点：
//   - Wireframe 绘制与场景内容（实体/光源/G-buffer）完全解耦，只画 sceneColor
//   - 必须注册在 Skybox 之后：EditorSkyboxRenderSystem（PostProcess 阶段）会把 sceneColor
//     重新转 RENDER_TARGET 并 DrawSky 覆盖整屏，Wireframe 若在其前会被天空盒盖掉
//   - 注册时机：m_viewport->Initialize() 之后（EditorSkyboxRenderSystem 已注册，DependsOn 可解析）
//
// 拆分来源：Editor.cpp（2026-08-19 重构——Editor.cpp 2880 行拆分为多个文件）。
// ========================================================================
void Editor::RegisterEditorWireframeSystem() {
    SystemRegistry::Register(
        {.name = "EditorWireframeRenderSystem",
         .func =
             [this](const MessageContext &) {
                 // 相位守卫（2026-12-05）：线框录在 RenderPhase::PostProcess → 预览上下文不录
                 if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                     !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::PostProcess))
                     return;
                 if (!m_viewport)
                     return;
                 ID3D12Resource *sceneColorRes = m_viewport->GetSceneColorResource();
                 ID3D12Resource *depthRes = m_viewport->GetDepthResource();
                 D3D12_CPU_DESCRIPTOR_HANDLE sceneRTV = m_viewport->GetRTVHandle();
                 D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = m_viewport->GetDSVHandle();
                 if (!sceneColorRes || !depthRes || sceneRTV.ptr == 0 || dsvHandle.ptr == 0)
                     return;

                 uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                 auto allocH = m_context->GetAllocatorHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                 auto alloc = m_context->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                 auto cmdH = m_context->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                 auto cmd = m_context->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                 // 屏障：sceneColor COMMON → RENDER_TARGET
                 auto sceneBarrier = CD3DX12_RESOURCE_BARRIER::Transition(sceneColorRes, D3D12_RESOURCE_STATE_COMMON,
                                                                          D3D12_RESOURCE_STATE_RENDER_TARGET);
                 cmd.Get()->ResourceBarrier(1, &sceneBarrier);

                 // 屏障：深度 COMMON → DEPTH_READ（线框只读深度做测试，不写）
                 auto depthToRead = CD3DX12_RESOURCE_BARRIER::Transition(depthRes, D3D12_RESOURCE_STATE_COMMON,
                                                                         D3D12_RESOURCE_STATE_DEPTH_READ);
                 cmd.Get()->ResourceBarrier(1, &depthToRead);

                 // 绑定 sceneRTV + DSV（每个 System 自己的命令列表需要重新绑定）
                 D3D12_VIEWPORT vp = {0, 0, (float)m_viewport->GetWidth(), (float)m_viewport->GetHeight(), 0, 1};
                 D3D12_RECT sr = {0, 0, (LONG)m_viewport->GetWidth(), (LONG)m_viewport->GetHeight()};
                 cmd.Get()->RSSetViewports(1, &vp);
                 cmd.Get()->RSSetScissorRects(1, &sr);
                 cmd.Get()->OMSetRenderTargets(1, &sceneRTV, FALSE, &dsvHandle);

                 // 线框绘制（内部 SetPSO + 根签名 + VB + Draw）
                 WireframeManager::GetInstance().Draw(cmd.Get());

                 // 屏障回退：深度 DEPTH_READ → COMMON（对称屏障，规则 10）
                 auto depthBack = CD3DX12_RESOURCE_BARRIER::Transition(depthRes, D3D12_RESOURCE_STATE_DEPTH_READ,
                                                                       D3D12_RESOURCE_STATE_COMMON);
                 cmd.Get()->ResourceBarrier(1, &depthBack);

                 // 屏障回退：sceneColor RENDER_TARGET → COMMON
                 auto sceneBack = CD3DX12_RESOURCE_BARRIER::Transition(
                     sceneColorRes, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
                 cmd.Get()->ResourceBarrier(1, &sceneBack);

                 cmd.Close();
                 m_context->FrameDriver->SubmitRenderCommand(RenderPhase::PostProcess, cmdH);
                 uint64_t seq = m_context->GetNextSequence();
                 m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
             },
         .phase = TaskPhase::Render,
         .threadType = ThreadType::Render,
         .priority = TaskPriority::Normal,
         .renderPhase = RenderPhase::PostProcess,
         .alwaysRun = true});

    // 依赖 Skybox：保证在 EditorSkyboxRenderSystem 之后执行（Skybox 覆盖 sceneColor，线框须在其后）
    if (auto *skybox = SystemRegistry::GetSystemByName("EditorSkyboxRenderSystem")) {
        if (auto *wire = SystemRegistry::GetSystemByName("EditorWireframeRenderSystem")) {
            SystemRegistry::AddDependency(wire->id, skybox->id);
        }
    }
}
