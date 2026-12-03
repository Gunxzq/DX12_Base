#include "EditorViewport.h"
#include "Common/d3dUtil.h"
#include "DebugUI/DebugUIManager.h"
#include "Framework/SystemRegistry.h"
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Renderer/Environment/EnvironmentLayer.h" // 大气环境层（统一入口：雾 CB 地址）
#include "Renderer/Environment/Fog/FogManager.h" // 解析雾常量地址（天空 slot 4 / b3）
#include "Renderer/Pipeline/SkyRenderer.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Scene/GridManager.h"
#include "Renderer/Scene/GridRenderer.h"
#include "Renderer/Scene/SkyboxManager.h"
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
// 构造/析构
// ========================================================================

EditorViewport::EditorViewport(Boot::GameContext *context) : m_context(context) {}

EditorViewport::~EditorViewport() { Shutdown(); }

// ========================================================================
// 初始化
// ========================================================================

bool EditorViewport::Initialize() {
    if (!m_context || !m_context->DescriptorHeaps) {
        return false;
    }

    m_context->Logging->Info("[EditorViewport] Initializing...");

    if (!CreateRenderTarget(1280, 720)) {
        m_context->Logging->Error("[EditorViewport] Failed to create render target");
        return false;
    }

    if (!CreateRenderResources()) {
        m_context->Logging->Error("[EditorViewport] Failed to create render resources");
        return false;
    }

    RegisterRenderSystems();

    m_initialized = true;
    m_context->Logging->Info("[EditorViewport] Initialized");
    return true;
}

// ========================================================================
// 离屏 RT + 深度缓冲（通过 WindowFrameResources 统一管理）
// ========================================================================

bool EditorViewport::CreateRenderTarget(uint32_t width, uint32_t height) {
    if (!m_context || !m_context->DescriptorHeaps || !m_context->DeviceContext) {
        m_context->Logging->Error("[EditorViewport] CreateRenderTarget: null context/heaps/deviceContext");
        return false;
    }

    // 释放旧资源
    DestroyRenderTarget();

    auto *device = m_context->DeviceContext->GetDevice();
    auto *heaps = m_context->DescriptorHeaps;

    // ── 1. 初始化 WindowFrameResources ──
    DXGI_FORMAT depthFormat = m_context->DeviceContext->GetDepthStencilFormat();
    DX12Engine::Renderer::WindowFrameResources::Desc desc;
    desc.depthFormat = depthFormat;
    // G-buffer 格式使用默认值（匹配 OpaqueRenderer PSO 的 RTV 格式）：
    //   albedo=R8G8B8A8_UNORM, normal=R16G16B16A16_FLOAT,
    //   material=R8G8B8A8_UNORM, worldPos=R16G16B16A16_FLOAT
    // SceneColor 格式随 HDR 开关：关闭时 == backBufferFormat（R8G8B8A8_UNORM，历史行为）；
    // 开启时 R16G16B16A16_FLOAT（由 Tonemap pass 转 LDR 后显示）。
    // 所有写 sceneColor 的 PSO 的 RTV[0] 必须用同一个 GetSceneColorFormat() 查询结果。
    desc.sceneColorFormat = m_context->DeviceContext->GetSceneColorFormat();

    m_windowResources = std::make_unique<DX12Engine::Renderer::WindowFrameResources>();
    m_windowResources->Initialize(device, heaps, width, height, HeapTag::EditorViewport, desc);

    if (!m_windowResources->IsInitialized()) {
        m_context->Logging->Error("[EditorViewport] CreateRenderTarget: WindowFrameResources init failed");
        m_windowResources.reset();
        return false;
    }

    if (!CreateLdrOutput(width, height))
        m_context->Logging->Warn("[EditorViewport] LDR 输出靶创建失败，暂时回退采样 sceneColor（画面会缺色调映射）");

    // ── 3. 分配 ImGui 输出 SRV（Editor 特有，独立于 WindowFrameResources）──
    AllocateOutputSRV();

    // ── 3. 同步 G-buffer RTV 句柄缓存 ──
    SyncGbufferRtvHandles();

    m_width = width;
    m_height = height;
    return true;
}

void EditorViewport::DestroyRenderTarget() {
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
bool EditorViewport::CreateLdrOutput(uint32_t width, uint32_t height) {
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
        m_context->Logging->Error("[EditorViewport] LDR output CreateCommittedResource failed hr=0x{:X}",
                                  static_cast<unsigned>(hr));
        return false;
    }
    m_ldrColor->SetName(L"EditorViewport_HdrLdrOutput");

    // RTV
    m_ldrRtvSlot = heaps->Allocate(HeapTag::EditorViewport, Resource::PartitionType::Rtv);
    if (m_ldrRtvSlot == UINT32_MAX) {
        m_context->Logging->Error("[EditorViewport] LDR output RTV allocate failed");
        ReleaseLdrOutput();
        return false;
    }
    m_ldrRtvHandle = heaps->GetPartitionCpuHandle(Resource::PartitionType::Rtv, m_ldrRtvSlot, HeapTag::EditorViewport);
    device->CreateRenderTargetView(m_ldrColor.Get(), nullptr, m_ldrRtvHandle);

    // SRV（ImGui 采样源）
    m_ldrSrvSlot = heaps->Allocate(HeapTag::EditorViewport, Resource::PartitionType::Texture);
    if (m_ldrSrvSlot == UINT32_MAX) {
        m_context->Logging->Error("[EditorViewport] LDR output SRV allocate failed");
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

    m_context->Logging->Info("[EditorViewport] HDR LDR output created ({}x{}, fmt={})", width, height,
                             static_cast<int>(format));
    return true;
}

void EditorViewport::ReleaseLdrOutput() {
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

void EditorViewport::AllocateOutputSRV() {
    FreeOutputSRV();

    // 2026-12-02 首帧显示错位修复：
    //   原顺序是"先 AllocateSrvDescriptor 分配槽位 → 再取 sceneColor"，若首帧 sceneColor 尚未创建，
    //   函数只打一条 Error 就 return —— 槽位已分配、SRV 未写入、m_outputSRV 保持旧值，
    //   ImGui 视口显示会采到这个 **stale 描述符**（同一堆里可能是阴影图/其它纹理），
    //   表现就是"首帧把阴影图给画出来了"。
    //   现改为：先确认要采样的资源存在，再分配槽位并写 SRV；任一环节失败都不留下"已分配未写入"的槽位。
    ID3D12Resource *sceneColorRes = m_windowResources ? m_windowResources->GetSceneColorResource() : nullptr;
    if (!sceneColorRes) {
        m_context->Logging->Error("[EditorViewport] AllocateOutputSRV: no sceneColor resource（本次不分配输出 SRV）");
        return;
    }

    ID3D12Resource *displayRes = m_ldrColor ? m_ldrColor.Get() : sceneColorRes;
    if (!m_ldrColor)
        m_context->Logging->Warn("[EditorViewport] LDR 输出靶未创建，暂时回退采样 sceneColor");

    auto &debugUI = DX12Engine::DebugUI::DebugUIManager::Get();
    debugUI.AllocateSrvDescriptor(&m_srvCpu, &m_srvGpu);
    if (m_srvCpu.ptr == 0 || m_srvGpu.ptr == 0) {
        m_context->Logging->Error("[EditorViewport] AllocateOutputSRV: AllocateSrvDescriptor failed");
        m_srvCpu = {};
        m_srvGpu = {};
        m_outputSRV = {};
        return;
    }

    auto *device = m_context->DeviceContext->GetDevice();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = DXGI_FORMAT_UNKNOWN; // 由资源描述推断（sceneColor 与 LDR 靶各自格式不同）
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;
    // 关键：必须对 displayRes 建 SRV —— HDR 开启时它指向 Tonemap 的 LDR 输出靶；
    // 若这里仍用 sceneColorRes，主视口会一直显示未色调映射的 HDR 图（Tonemap 结果无处可见）。
    device->CreateShaderResourceView(displayRes, &srvDesc, m_srvCpu);
    m_outputSRV = m_srvGpu;
}

void EditorViewport::FreeOutputSRV() {
    if (m_srvCpu.ptr != 0 && m_srvGpu.ptr != 0) {
        DX12Engine::DebugUI::DebugUIManager::Get().FreeSrvDescriptor(m_srvCpu, m_srvGpu);
    }
    m_srvCpu = {};
    m_srvGpu = {};
    m_outputSRV = {};
}

void EditorViewport::SyncGbufferRtvHandles() {
    for (int i = 0; i < DX12Engine::Renderer::WindowFrameResources::kGBufferCount; ++i) {
        m_gbufferRtvHandles[i] =
            m_windowResources ? m_windowResources->GetGBufferRTV(i) : D3D12_CPU_DESCRIPTOR_HANDLE{};
    }
}

// ========================================================================
// 渲染器资源
// ========================================================================

bool EditorViewport::CreateRenderResources() {
    // [网格已注释] 网格渲染存在输入上下文及控制流程问题，待参考大型引擎模式重构
    // m_gridRenderer = std::make_unique<Renderer::GridRenderer>();
    // m_gridRenderer->SetDeviceContext(m_context->DeviceContext);
    // m_gridRenderer->Initialize();

    // SkyRenderer
    m_skyRenderer = std::make_unique<Renderer::SkyRenderer>();
    m_skyRenderer->SetDeviceContext(m_context->DeviceContext);
    m_skyRenderer->SetGeometryResourceManager(m_context->GeometryResourceManager);
    m_skyRenderer->Initialize();

    m_context->Logging->Info("[EditorViewport] Render resources created");
    return true;
}

void EditorViewport::DestroyRenderResources() {
    m_skyRenderer.reset();
    // if (m_gridRenderer) {
    //     m_gridRenderer.reset();
    // }
}

// ========================================================================
// 注册渲染 System（Skybox + Grid 独立 System，共享视口资源）
// ========================================================================

void EditorViewport::RegisterRenderSystems() {
    // ── EditorViewportClearSystem：清除离屏 RT + depth，设置视口 ──
    SystemRegistry::Register(
        {.name = "EditorViewportClearSystem",
         .func =
             [this](const MessageContext &) {
                 if (!m_initialized)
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

                 // Barrier 回退: RENDER_TARGET → COMMON / DEPTH_WRITE → COMMON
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

    // ── SkyboxRenderSystem（仅渲染天空盒，不清除） ──
    SystemRegistry::Register(
        {.name = "EditorSkyboxRenderSystem",
         .func =
             [this](const MessageContext &) {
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
                 auto &skyMgr = Renderer::SkyboxManager::GetInstance();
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
                                           DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Fog().GetCBAddress());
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

    // ── GridRenderSystem（已注释） ──
    // 网格渲染存在输入上下文及控制流程问题，待参考大型引擎模式重构
    // SystemRegistry::Register(
    //     {.name = "EditorGridRenderSystem",
    //      .func =
    //          [this](const MessageContext &) {
    //              if (!m_appRTs || !m_appRTs->IsInitialized() || !m_gridRenderer || !m_context->CameraMgr ||
    //                  m_rtvHandle.ptr == 0)
    //                  return;
    //
    //              auto &rtPool = RenderTargetPool::GetInstance();
    //              auto &dsPool = DepthStencilPool::GetInstance();
    //              auto *heaps = m_context->DescriptorHeaps;
    //              ID3D12Resource *colorRes = rtPool.GetResource(m_appRTs->GetSceneColor());
    //              ID3D12Resource *depthRes = dsPool.GetResource(m_depthHandle);
    //              if (!colorRes || !depthRes)
    //                  return;
    //
    //              uint64_t completedFence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
    //              auto allocHandle = m_context->GetAllocatorHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(completedFence);
    //              auto *alloc = m_context->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocHandle);
    //              auto cmdHandle = m_context->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
    //              auto cmdList = m_context->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdHandle);
    //
    //              ID3D12DescriptorHeap *descHeaps[] = {
    //                  heaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, HeapTag::EditorViewport),
    //                  heaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, HeapTag::EditorViewport)};
    //              cmdList.Get()->SetDescriptorHeaps(2, descHeaps);
    //
    //              auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(colorRes, D3D12_RESOURCE_STATE_COMMON,
    //                                                                  D3D12_RESOURCE_STATE_RENDER_TARGET);
    //              cmdList.Get()->ResourceBarrier(1, &barrier);
    //
    //              auto depthBarrier = CD3DX12_RESOURCE_BARRIER::Transition(depthRes, D3D12_RESOURCE_STATE_COMMON,
    //                                                                       D3D12_RESOURCE_STATE_DEPTH_WRITE);
    //              cmdList.Get()->ResourceBarrier(1, &depthBarrier);
    //
    //              D3D12_VIEWPORT vp = {0, 0, (float)m_width, (float)m_height, 0, 1};
    //              D3D12_RECT sr = {0, 0, (LONG)m_width, (LONG)m_height};
    //              cmdList.Get()->RSSetViewports(1, &vp);
    //              cmdList.Get()->RSSetScissorRects(1, &sr);
    //              cmdList.Get()->OMSetRenderTargets(1, &m_rtvHandle, FALSE, &m_dsvHandle);
    //
    //              const auto &camera = m_context->CameraMgr->GetMainCamera();
    //              auto &gridMgr = Renderer::GridManager::GetInstance();
    //              gridMgr.SetCameraPosition(camera.Position.x, camera.Position.z);
    //              m_gridRenderer->Draw(cmdList.Get(), camera.ViewProjMatrix, camera.Position);
    //
    //              auto barrierBack = CD3DX12_RESOURCE_BARRIER::Transition(colorRes,
    //              D3D12_RESOURCE_STATE_RENDER_TARGET,
    //                                                                      D3D12_RESOURCE_STATE_COMMON);
    //              cmdList.Get()->ResourceBarrier(1, &barrierBack);
    //
    //              auto depthBarrierBack = CD3DX12_RESOURCE_BARRIER::Transition(
    //                  depthRes, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
    //              cmdList.Get()->ResourceBarrier(1, &depthBarrierBack);
    //
    //              cmdList.Close();
    //              m_context->FrameDriver->SubmitRenderCommand(RenderPhase::PostProcess, cmdHandle);
    //              uint64_t seq = m_context->GetNextSequence();
    //              m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocHandle, seq);
    //          },
    //      .phase = TaskPhase::Render,
    //      .threadType = ThreadType::Render,
    //      .priority = TaskPriority::Normal,
    //      .renderPhase = RenderPhase::PostProcess,
    //      .alwaysRun = true});
}

// ========================================================================
// 视口尺寸变化
// ========================================================================

void EditorViewport::OnResize(uint32_t width, uint32_t height) {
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
        m_context->Logging->Info("[EditorViewport] OnResize: {}x{} (current={}x{})", width, height, m_width, m_height);
        if (!CreateRenderTarget(width, height)) {
            m_context->Logging->Error("[EditorViewport] OnResize FAILED for {}x{}", width, height);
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

void EditorViewport::Shutdown() {
    if (!m_initialized)
        return;
    DestroyRenderResources();
    DestroyRenderTarget();
    m_initialized = false;
    m_context->Logging->Info("[EditorViewport] Shutdown");
}