#include "Viewports/Scene3DViewport.h"

#include "Common/d3dUtil.h"
#include "DebugUI/DebugUIManager.h"
#include "Framework/SystemRegistry.h"
#include "Renderer/World/Environment/Fog/FogManager.h"
#include "Renderer/World/Environment/Weather/WeatherManager.h"
#include "Renderer/World/Environment/Hdr/HdrManager.h"
#include "Renderer/World/Scene/Water/WaterManager.h" // 大气环境层（统一入口：雾 CB 地址）
#include "Renderer/World/Environment/Fog/FogManager.h"   // 解析雾常量地址（天空 slot 4 / b3）
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Renderer/Pipeline/SkyRenderer.h"
#include "Renderer/Effects/Bloom/BloomManager.h" // 尺寸就绪时 Prepare（只建链不写入，PipelineWarmup.md §三）
#include "Renderer/Effects/Taa/TaaManager.h"     // 尺寸就绪时 Prepare（只建历史不写入）
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/World/Scene/GridManager.h"
#include "Renderer/Pipeline/GridRenderer.h"
#include "Renderer/World/Environment/Sky/SkyboxManager.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include "Resource/Pool/RenderTargetPool.h"
#include "Scheduler/FrameDriver.h"
#include "Scheduler/RenderPhase.h"
#include "ThirdParty/imgui/imgui.h"

#include <d3d12.h>
#include <d3dcompiler.h>

using namespace DX12Engine;
using namespace DX12Engine::Resource;
using namespace DX12Engine::Scheduler;

// ========================================================================
// 单例
// ========================================================================

Scene3DViewport &Scene3DViewport::Get() {
    static Scene3DViewport instance;
    return instance;
}

// ========================================================================
// 初始化
// ========================================================================

bool Scene3DViewport::Initialize(Boot::GameContext *context, uint32_t width, uint32_t height) {
    if (context)
        m_context = context; // 幂等：重复调用允许刷新 context
    if (!m_context || !m_context->DescriptorHeaps)
        return false;
    if (m_initialized)
        return true; // V1a：单例幂等，避免重复建 RT / 重复注册系统

    m_context->Logging->Info("[Scene3DViewport] Initializing...");

    if (!CreateRenderTarget(width, height)) {
        m_context->Logging->Error("[Scene3DViewport] Failed to create render target");
        return false;
    }

    if (!CreateRenderResources()) {
        m_context->Logging->Error("[Scene3DViewport] Failed to create render resources");
        return false;
    }

    RegisterRenderSystems();

    m_initialized = true;
    m_context->Logging->Info("[Scene3DViewport] Initialized ({}x{})", m_width, m_height);
    return true;
}

// ========================================================================
// 离屏 RT + 深度缓冲（通过 WindowFrameResources 统一管理）
// ========================================================================

bool Scene3DViewport::CreateRenderTarget(uint32_t width, uint32_t height) {
    if (!m_context || !m_context->DescriptorHeaps || !m_context->DeviceContext) {
        if (m_context && m_context->Logging)
            m_context->Logging->Error("[Scene3DViewport] CreateRenderTarget: null context/heaps/deviceContext");
        return false;
    }

    // 释放旧资源前先等待 GPU 空闲（2026-12-03 修 #921）：
    //   已提交的命令列表仍可能引用 SceneColor/DepthStencil/GBuffer，直接释放会触发
    //   OBJECT_DELETED_WHILE_STILL_IN_USE → DXGI_ERROR_INVALID_CALL 设备移除。
    m_context->DeviceContext->FlushCommandQueue();

    // 释放旧资源
    DestroyRenderTarget();

    auto *device = m_context->DeviceContext->GetDevice();
    auto *heaps = m_context->DescriptorHeaps;

    // ── 1. 初始化 WindowFrameResources ──
    DXGI_FORMAT depthFormat = m_context->DeviceContext->GetDepthStencilFormat();
    DX12Engine::Renderer::WindowFrameResources::Desc desc;
    desc.depthFormat = depthFormat;
    // G-buffer 格式使用默认值（匹配 OpaqueRenderer PSO 的 RTV 格式）
    // SceneColor 格式随 HDR：恒为 GetSceneColorFormat()（所有写 sceneColor 的 PSO 的 RTV[0] 必须一致）
    desc.sceneColorFormat = m_context->DeviceContext->GetSceneColorFormat();

    m_windowResources = std::make_unique<DX12Engine::Renderer::WindowFrameResources>();
    m_windowResources->Initialize(device, heaps, width, height, HeapTag::EditorViewport, desc);

    if (!m_windowResources->IsInitialized()) {
        m_context->Logging->Error("[Scene3DViewport] CreateRenderTarget: WindowFrameResources init failed");
        m_windowResources.reset();
        return false;
    }

    if (!CreateLdrOutput(width, height))
        m_context->Logging->Warn("[Scene3DViewport] LDR 输出靶创建失败，暂时回退采样 sceneColor（画面会缺色调映射）");

    // ── 2. 分配 ImGui 输出 SRV（独立于 WindowFrameResources）──
    AllocateOutputSRV();

    // ── 3. 同步 G-buffer RTV 句柄缓存 ──
    SyncGbufferRtvHandles();

    m_width = width;
    m_height = height;
    return true;
}

void Scene3DViewport::DestroyRenderTarget() {
    FreeOutputSRV();
    ReleaseLdrOutput();
    m_windowResources.reset();
    for (auto &h : m_gbufferRtvHandles)
        h = {};
    m_width = m_height = 0;
}

// ============================================================================
//   Tonemap pass 把 HDR sceneColor 渲染到这里，ImGui 采样这张 LDR 图。
//   格式 = backBufferFormat（与交换链一致），初始状态 COMMON（规则 8：不做状态假设）。
// ============================================================================
bool Scene3DViewport::CreateLdrOutput(uint32_t width, uint32_t height) {
    ReleaseLdrOutput();

    auto *device = m_context->DeviceContext->GetDevice();
    auto *heaps = m_context->DescriptorHeaps;
    if (!device || !heaps)
        return false;

    const DXGI_FORMAT format = m_context->DeviceContext->GetBackBufferFormat();

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_DEFAULT);
    HRESULT hr = device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                 nullptr, IID_PPV_ARGS(&m_ldrColor));
    if (FAILED(hr)) {
        m_context->Logging->Error("[Scene3DViewport] LDR output CreateCommittedResource failed hr=0x{:X}",
                                  static_cast<unsigned>(hr));
        return false;
    }
    m_ldrColor->SetName(L"Scene3DViewport_HdrLdrOutput");

    // RTV
    m_ldrRtvSlot = heaps->Allocate(HeapTag::EditorViewport, Resource::PartitionType::Rtv);
    if (m_ldrRtvSlot == UINT32_MAX) {
        m_context->Logging->Error("[Scene3DViewport] LDR output RTV allocate failed");
        ReleaseLdrOutput();
        return false;
    }
    m_ldrRtvHandle = heaps->GetPartitionCpuHandle(Resource::PartitionType::Rtv, m_ldrRtvSlot, HeapTag::EditorViewport);
    device->CreateRenderTargetView(m_ldrColor.Get(), nullptr, m_ldrRtvHandle);

    // SRV（ImGui 采样源）
    m_ldrSrvSlot = heaps->Allocate(HeapTag::EditorViewport, Resource::PartitionType::Texture);
    if (m_ldrSrvSlot == UINT32_MAX) {
        m_context->Logging->Error("[Scene3DViewport] LDR output SRV allocate failed");
        ReleaseLdrOutput();
        return false;
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE srvCpu =
        heaps->GetPartitionCpuHandle(Resource::PartitionType::Texture, m_ldrSrvSlot, HeapTag::EditorViewport);
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = format;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(m_ldrColor.Get(), &srvDesc, srvCpu);
    m_ldrSrvHandle =
        heaps->GetPartitionGpuHandle(Resource::PartitionType::Texture, m_ldrSrvSlot, HeapTag::EditorViewport);

    // ── A 类资源准备（PipelineWarmup.md §三，2026-12-06）──
    //   尺寸已落定 → 立刻把"只依赖尺寸"的 A 类资源建好：**只建不写**，不跑任何着色器。
    //   Bloom 链 / TAA 历史在此建（此前分别惰性建在 Execute 里 → 首帧才建 = 跳变）；
    //   HZB 链与 SSR 反射链由各自的 Initialize/OnResize 承担（同在视口尺寸就绪时）。
    //   注意：这里**不**清理内容 —— 切换场景时的"重置为无效值"是另一条路径（WorldController::SetWorld）。
    DX12Engine::World::BloomManager::GetInstance().Prepare(width, height);
    DX12Engine::Renderer::TaaManager::GetInstance().Prepare(width, height);

    m_context->Logging->Info("[Scene3DViewport] HDR LDR output created ({}x{}, fmt={})", width, height,
                             static_cast<int>(format));
    return true;
}

void Scene3DViewport::ReleaseLdrOutput() {
    auto *heaps = m_context ? m_context->DescriptorHeaps : nullptr;
    if (heaps) {
        if (m_ldrRtvSlot != UINT32_MAX) {
            heaps->Free(HeapTag::EditorViewport, Resource::PartitionType::Rtv, m_ldrRtvSlot, 0);
            m_ldrRtvSlot = UINT32_MAX;
        }
        if (m_ldrSrvSlot != UINT32_MAX) {
            heaps->Free(HeapTag::EditorViewport, Resource::PartitionType::Texture, m_ldrSrvSlot, 0);
            m_ldrSrvSlot = UINT32_MAX;
        }
    }
    m_ldrColor.Reset();
    m_ldrRtvHandle = {};
    m_ldrSrvHandle = {};
}

void Scene3DViewport::AllocateOutputSRV() {
    FreeOutputSRV();

    // 2026-12-02 首帧显示错位修复：
    //   先确认要采样的资源存在，再分配槽位并写 SRV；任一环节失败都不留下"已分配未写入"的槽位
    //   （否则 ImGui 会采到同堆里的 stale 描述符，表现为"首帧把阴影图画出来"）。
    ID3D12Resource *sceneColorRes = m_windowResources ? m_windowResources->GetSceneColorResource() : nullptr;
    if (!sceneColorRes) {
        m_context->Logging->Error("[Scene3DViewport] AllocateOutputSRV: no sceneColor resource（本次不分配输出 SRV）");
        return;
    }

    ID3D12Resource *displayRes = m_ldrColor ? m_ldrColor.Get() : sceneColorRes;
    if (!m_ldrColor)
        m_context->Logging->Warn("[Scene3DViewport] LDR 输出靶未创建，暂时回退采样 sceneColor");

    auto &debugUI = DX12Engine::DebugUI::DebugUIManager::Get();
    debugUI.AllocateSrvDescriptor(&m_srvCpu, &m_srvGpu);
    if (m_srvCpu.ptr == 0 || m_srvGpu.ptr == 0) {
        m_context->Logging->Error("[Scene3DViewport] AllocateOutputSRV: AllocateSrvDescriptor failed");
        m_srvCpu = {};
        m_srvGpu = {};
        m_outputSRV = {};
        return;
    }

    auto *device = m_context->DeviceContext->GetDevice();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = DXGI_FORMAT_UNKNOWN; // 由资源描述推断（sceneColor 与 LDR 靶格式不同）
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;
    // 关键：必须对 displayRes 建 SRV —— HDR 恒开时它指向 Tonemap 的 LDR 输出靶；
    //   若用 sceneColorRes，主视口会一直显示未色调映射的 HDR 图（Tonemap 结果无处可见）。
    device->CreateShaderResourceView(displayRes, &srvDesc, m_srvCpu);
    m_outputSRV = m_srvGpu;
}

void Scene3DViewport::FreeOutputSRV() {
    if (m_srvCpu.ptr != 0 && m_srvGpu.ptr != 0) {
        DX12Engine::DebugUI::DebugUIManager::Get().FreeSrvDescriptor(m_srvCpu, m_srvGpu);
    }
    m_srvCpu = {};
    m_srvGpu = {};
    m_outputSRV = {};
}

void Scene3DViewport::SyncGbufferRtvHandles() {
    for (int i = 0; i < DX12Engine::Renderer::WindowFrameResources::kGBufferCount; ++i) {
        m_gbufferRtvHandles[i] =
            m_windowResources ? m_windowResources->GetGBufferRTV(i) : D3D12_CPU_DESCRIPTOR_HANDLE{};
    }
}

// ========================================================================
// 渲染器资源
// ========================================================================

bool Scene3DViewport::CreateRenderResources() {
    // [网格已注释] 网格渲染存在输入上下文及控制流程问题，待参考大型引擎模式重构

    // SkyRenderer
    m_skyRenderer = std::make_unique<Renderer::SkyRenderer>();
    m_skyRenderer->SetDeviceContext(m_context->DeviceContext);
    m_skyRenderer->SetGeometryResourceManager(m_context->GeometryResourceManager);
    m_skyRenderer->Initialize();

    m_context->Logging->Info("[Scene3DViewport] Render resources created");
    return true;
}

void Scene3DViewport::DestroyRenderResources() { m_skyRenderer.reset(); }

// ========================================================================
// 注册渲染 System（Clear + Skybox，共享本视口资源）
//   ⚠️ 系统名**故意保持旧名**（EditorViewportClearSystem / EditorSkyboxRenderSystem）：
//      `EditorWireframeSystem.cpp:91` 用 `GetSystemByName("EditorSkyboxRenderSystem")` 建依赖，
//      改名会静默打断排序（V1 是"纯搬运、零行为变化"，改名留到 S2 命名收口一起做）。
//   注：原文件里的 GridRenderSystem 整段已被注释且引用已不存在的成员（m_appRTs/m_gridRenderer/
//   m_rtvHandle），属陈旧残留，搬迁时不再带入；网格渲染重构时按新接口重新接线。
// ========================================================================

void Scene3DViewport::RegisterRenderSystems() {
    // ── Scene3DViewportClearSystem：清除离屏 RT + depth，设置视口 ──
    SystemRegistry::Register(
        {.name = "EditorViewportClearSystem",
         .func =
             [this](const MessageContext &) {
                 if (!m_initialized)
                     return;
                 // 相位守卫（2026-12-03）：禁用相位不录制不提交（模块本身照常执行）
                 if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive())
                     return;
                 auto rtv = GetRTVHandle();
                 auto dsv = GetDSVHandle();
                 if (rtv.ptr == 0 || dsv.ptr == 0)
                     return;

                 ID3D12Resource *colorRes = GetSceneColorResource();
                 ID3D12Resource *depthRes = GetDepthResource();
                 if (!colorRes || !depthRes)
                     return;

                 uint64_t completedFence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                 auto allocHandle = m_context->GetAllocatorHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(completedFence);
                 auto *alloc = m_context->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocHandle);
                 auto cmdHandle = m_context->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                 auto cmdList = m_context->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdHandle);

                 // Barrier: COMMON → RENDER_TARGET / DEPTH_WRITE
                 auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(colorRes, D3D12_RESOURCE_STATE_COMMON,
                                                                     D3D12_RESOURCE_STATE_RENDER_TARGET);
                 cmdList.Get()->ResourceBarrier(1, &barrier);

                 auto depthBarrier = CD3DX12_RESOURCE_BARRIER::Transition(depthRes, D3D12_RESOURCE_STATE_COMMON,
                                                                          D3D12_RESOURCE_STATE_DEPTH_WRITE);
                 cmdList.Get()->ResourceBarrier(1, &depthBarrier);

                 // Clear RT + depth
                 const float clearColor[] = {0.0f, 0.0f, 0.0f, 0.0f};
                 cmdList.Get()->ClearRenderTargetView(rtv, clearColor, 0, nullptr);
                 cmdList.Get()->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.0f, 0,
                                                      0, nullptr); // Reversed-Z：远值 = 0

                 // 设置视口 + 裁剪矩形 + 渲染目标
                 D3D12_VIEWPORT vp = {0, 0, (float)m_width, (float)m_height, 0, 1};
                 D3D12_RECT sr = {0, 0, (LONG)m_width, (LONG)m_height};
                 cmdList.Get()->RSSetViewports(1, &vp);
                 cmdList.Get()->RSSetScissorRects(1, &sr);
                 cmdList.Get()->OMSetRenderTargets(1, &rtv, FALSE, &dsv);

                 // Barrier 回退: RENDER_TARGET → COMMON / DEPTH_WRITE → COMMON（规则 10：对称屏障）
                 auto barrierBack = CD3DX12_RESOURCE_BARRIER::Transition(colorRes, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                                         D3D12_RESOURCE_STATE_COMMON);
                 cmdList.Get()->ResourceBarrier(1, &barrierBack);

                 auto depthBarrierBack = CD3DX12_RESOURCE_BARRIER::Transition(
                     depthRes, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
                 cmdList.Get()->ResourceBarrier(1, &depthBarrierBack);

                 cmdList.Close();
                 m_context->FrameDriver->SubmitRenderCommand(RenderPhase::PrePass, cmdHandle);
                 uint64_t seq = m_context->GetNextSequence();
                 m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocHandle, seq);
             },
         .phase = TaskPhase::Render,
         .threadType = ThreadType::Render,
         .priority = TaskPriority::Normal,
         .renderPhase = RenderPhase::PrePass,
         .alwaysRun = true});

    // ── Scene3DViewportSkyboxSystem（仅渲染天空盒，不清除） ──
    SystemRegistry::Register(
        {.name = "EditorSkyboxRenderSystem",
         .func =
             [this](const MessageContext &) {
                 // 相位守卫（2026-12-05）：天空盒录在 RenderPhase::PostProcess，
                 //   预览上下文不含该相位（"只要延迟渲染 + LDR"）→ 不录制也不提交
                 if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                     !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::PostProcess))
                     return;
                 if (!m_initialized || !m_skyRenderer || !m_context->CameraMgr)
                     return;
                 auto rtv = GetRTVHandle();
                 auto dsv = GetDSVHandle();
                 if (rtv.ptr == 0 || dsv.ptr == 0)
                     return;
                 ID3D12Resource *colorRes = GetSceneColorResource();
                 ID3D12Resource *depthRes = GetDepthResource();
                 if (!colorRes || !depthRes)
                     return;

                 // 先检查天空盒有效性，无效时提前返回，不创建命令列表
                 auto &skyMgr = World::SkyboxManager::GetInstance();
                 if (!skyMgr.IsValid()) {
                     m_context->Logging->Warn(
                         "[EditorSkyboxRenderSystem] SkyboxManager not valid yet (async load pending)");
                     return;
                 }

                 uint64_t completedFence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                 auto allocHandle = m_context->GetAllocatorHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(completedFence);
                 auto *alloc = m_context->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocHandle);
                 auto cmdHandle = m_context->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                 auto cmdList = m_context->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdHandle);

                 ID3D12DescriptorHeap *descHeaps[] = {
                     m_context->DescriptorHeaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                                         HeapTag::EditorViewport),
                     m_context->DescriptorHeaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, HeapTag::EditorViewport)};
                 cmdList.Get()->SetDescriptorHeaps(2, descHeaps);

                 auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(colorRes, D3D12_RESOURCE_STATE_COMMON,
                                                                     D3D12_RESOURCE_STATE_RENDER_TARGET);
                 cmdList.Get()->ResourceBarrier(1, &barrier);

                 auto depthBarrier = CD3DX12_RESOURCE_BARRIER::Transition(depthRes, D3D12_RESOURCE_STATE_COMMON,
                                                                          D3D12_RESOURCE_STATE_DEPTH_WRITE);
                 cmdList.Get()->ResourceBarrier(1, &depthBarrier);

                 // 绑定渲染目标（每个 System 自己的命令列表需要重新绑定）
                 D3D12_VIEWPORT vp = {0, 0, (float)m_width, (float)m_height, 0, 1};
                 D3D12_RECT sr = {0, 0, (LONG)m_width, (LONG)m_height};
                 cmdList.Get()->RSSetViewports(1, &vp);
                 cmdList.Get()->RSSetScissorRects(1, &sr);
                 cmdList.Get()->OMSetRenderTargets(1, &rtv, FALSE, &dsv);

                 // 天空盒渲染（此时 skyMgr.IsValid() 已确认）
                 D3D12_GPU_VIRTUAL_ADDRESS passCBAddr = m_context->FrameResourceManager->GetPassCBAddress();
                 // 天空亮度乘子：来自场景 skybox.intensity（LDR 天空 ≤1 乘上后进入 HDR，tonemap 才有高光）
                 m_skyRenderer->SetIntensity(skyMgr.GetIntensity());
                 // 解析雾（slot 4, b3）：天空只在地平线带融雾，与 lighting/water 共用同一套参数
                 m_skyRenderer->BeginFrame(cmdList, passCBAddr, skyMgr.GetCubeSRV(),
                                           DX12Engine::World::FogManager::GetInstance().GetCBAddress());
                 m_skyRenderer->DrawSky(cmdList, skyMgr.GetGeometry(), skyMgr.GetObjectCBAddress());
                 m_skyRenderer->EndFrame();

                 auto barrierBack = CD3DX12_RESOURCE_BARRIER::Transition(colorRes, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                                         D3D12_RESOURCE_STATE_COMMON);
                 cmdList.Get()->ResourceBarrier(1, &barrierBack);

                 auto depthBarrierBack = CD3DX12_RESOURCE_BARRIER::Transition(
                     depthRes, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
                 cmdList.Get()->ResourceBarrier(1, &depthBarrierBack);

                 cmdList.Close();
                 m_context->FrameDriver->SubmitRenderCommand(RenderPhase::PostProcess, cmdHandle);
                 uint64_t seq = m_context->GetNextSequence();
                 m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocHandle, seq);
             },
         .phase = TaskPhase::Render,
         .threadType = ThreadType::Render,
         .priority = TaskPriority::Normal,
         .renderPhase = RenderPhase::PostProcess,
         .alwaysRun = true});
}

// ========================================================================
// 视口尺寸变化（防抖）
// ========================================================================

void Scene3DViewport::OnResize(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0)
        return;
    if (width == m_width && height == m_height) {
        // 尺寸已稳定，清除 pending
        m_pendingWidth = 0;
        m_pendingHeight = 0;
        return;
    }

    // 防抖：仅当连续两次请求同一尺寸时才执行实际重建
    if (width == m_pendingWidth && height == m_pendingHeight) {
        m_pendingWidth = 0;
        m_pendingHeight = 0;
        m_context->Logging->Info("[Scene3DViewport] OnResize: {}x{} (current={}x{})", width, height, m_width, m_height);
        if (!CreateRenderTarget(width, height)) {
            m_context->Logging->Error("[Scene3DViewport] OnResize FAILED for {}x{}", width, height);
            // 失败时也将尺寸记录为当前尺寸，避免同尺寸反复重试
            m_width = width;
            m_height = height;
        }
    } else {
        // 第一次请求，记录 pending，等待下一帧确认
        m_pendingWidth = width;
        m_pendingHeight = height;
    }
}

// ========================================================================
// 关闭
// ========================================================================

void Scene3DViewport::Shutdown() {
    if (!m_initialized)
        return;
    // 释放前等待 GPU 空闲（#921 同源）：避免销毁仍在被命令列表引用的 RT
    if (m_context && m_context->DeviceContext)
        m_context->DeviceContext->FlushCommandQueue();
    DestroyRenderResources();
    DestroyRenderTarget();
    m_initialized = false;
    if (m_context && m_context->Logging)
        m_context->Logging->Info("[Scene3DViewport] Shutdown");
}
