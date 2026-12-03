#include "Editor.h"
#include "Asset/IO/Loader/SceneDescription.h" // SceneDescription（LoadSceneDescription 参数）
#include "DebugUI/DebugUIManager.h"
#include "ECS/Core/Components/Name.h"
#include "EditorLayout.h"
#include "EditorStrings.h"
#include "EditorViewport.h"
#include "Framework/SystemRegistry.h" // SystemRegistry::Clear()（Shutdown 清理）
#include "Platform/Input/InputContextStack.h"
#include "Platform/Input/InputManager.h"
#include "Platform/Input/InputSystem.h"
#include "Platform/Windows/Window.h"
#include "Properties/ComponentEditorRegistrations.h"
#include "Renderer/Core/BlankTextureProvider.h" // 空白纹理提供者（AO/Skybox/Water fallback，引擎 CORE 共用）
#include "Renderer/CullingLayer/CullingLayer.h" // 剔除层门面（迁移后 Editor 调用点入口）
#include "Renderer/Debug/WireframeManager.h"
#include "Renderer/Effects/AO/AmbientOcclusionManager.h"
#include "Renderer/Effects/AutoExposure/AutoExposureManager.h" // 自动曝光（全 GPU 三段式，Tonemap 之前）
#include "Renderer/Effects/Bloom/BloomManager.h"               // Bloom（HDR 泛光，Tonemap 之前）
#include "Renderer/Effects/Hzb/HzbManager.h" // HZB 管理器（L3 深度遮挡，屏幕空间基础数据，对齐 AO 目录）
#include "Renderer/Effects/SSR/SsrManager.h" // SSR 管理器（屏幕空间反射：半分辨率反射图，Lighting 后独立 PASS）
#include "Renderer/Environment/Fog/FogManager.h" // 解析雾参数（降级档）+ 剔除截断距离来源
#include "Renderer/Environment/EnvironmentLayer.h" // 大气环境层（层负责初始化其内部模块：雾/天气/水）
#include "Renderer/Effects/Taa/TaaManager.h" // TAA（时域抗锯齿，Tonemap 之前）
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Renderer/Material/MaterialManager.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Scene/CameraManager.h"
#include "Renderer/Scene/GridManager.h"
#include "Renderer/Scene/LightManager/LightManager.h"
#include "Renderer/Scene/SkyboxManager.h"
#include "Renderer/Environment/Water/WaterManager.h"
#include "Resource/AssetManager/AssetManager.h"
#include "Resource/GpuResourceManager.h"
#include "Resource/Manager/SkeletonManager.h"
#include "Resource/Pool/DepthStencilPool.h"
#include "Resource/Pool/RenderTargetPool.h"
#include "Resource/Texture/TextureManager.h"
#include "Scene/EditorSceneManager.h"
#include "Scheduler/FrameDriver.h"
#include "ThirdParty/imgui/imgui.h"
#include "Viewport/EditorViewportToolbar.h"
#include "Viewport/Systems/EditorCameraSystem.h"
#include "Viewport/Systems/EditorGizmoSystem.h"
#include <algorithm> // std::clamp（相机联动 HZB 模式三档判定 2026-08-12）
#include <cmath>     // std::isfinite（EntBounds 诊断 2026-08-10）
#include <cstring>   // Step3：静态 batch memcpy 上传

#include <DirectXMath.h>
#include <filesystem>
#include <fstream>
#include <vector>

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;
using namespace DX12Engine::Scheduler;
using namespace DX12Engine::ECS;

// ========================================================================
// 注（2026-08-19 拆分重构）：Editor 的 System 注册实现已迁出 Editor.cpp 到
// Core/Systems/ 目录各独立文件（见 Editor.h 私有方法声明注释）：
//   EditorEngineSystems.cpp          — RegisterEditorCoreSystems（窗口/全屏/清理/相机更新/预览/动画视口）
//   EditorOctreeCullingSystem.cpp    — RegisterEditorOctreeCullingSystem（八叉树粗筛）
//   EditorRenderBuilderSystems.cpp   — RegisterEditorBuilderSystems / RegisterEditorFrameSync
//   EditorRenderCullingSystem.cpp    — RegisterEditorCullingSystem（L2b 实例剔除）
//   EditorRenderPostProcessSystems.cpp — RegisterEditorPostProcessSystems（HZB/SSAO/SSR）
//   EditorRenderPipelineSystems.cpp  — RegisterEditorPipelineSystems（Opaque/Lighting/Water）
//   EditorWireframeSystem.cpp        — RegisterEditorWireframeSystem
// 本文件仅保留：Initialize / Run / Shutdown / 面板组合 / 缩略图缓存 / 退出确认弹窗。
// ========================================================================

Editor::Editor(Boot::GameContext *context) : m_context(context) {}

Editor::~Editor() { Shutdown(); }

bool Editor::Initialize() {
    if (!m_context || !m_context->IsValid()) {
        return false;
    }

    m_context->Logging->Info("[Editor] Initializing editor...");

    // 注册组件编辑器（属性卡系统）
    RegisterTransformEditor();
    RegisterLightEditor();
    RegisterCameraEditor();
    RegisterNameEditor();
    RegisterMeshEditor(&m_editorSceneMgr, m_context);
    m_context->Logging->Info("[Editor] Component editors registered");

    // 初始化相机配置（裁剪面、远平面），不设位置，后续由场景加载时恢复
    m_editorSceneMgr.InitCameraConfig(m_context);

    // 在 aoMgr/EditorViewport 使用 RTV/DSV 分区之前先添加分区
    m_context->DescriptorHeaps->AddPartition(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, PartitionType::Rtv, 0, 64,
                                             HeapTag::EditorViewport);
    m_context->DescriptorHeaps->AddPartition(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, PartitionType::Dsv, 0, 8,
                                             HeapTag::EditorViewport);

    // ── 空白纹理提供者（引擎 CORE，Game/Editor 共用）：管理器初始化前同步阻塞创建 ──
    // 背景：多个管理器（AO/Skybox/Water）在资源未加载时，shader 仍可能访问纹理根参数
    //   （lighting.hlsl gSsaoMap/gEnvMap、water.hlsl gEnvMap）。空句柄 → 根参数未绑定 →
    //   GBV #935（不开 GBV 时可能 #646 无效描述符句柄）。此处同步创建白色 2D + 黑色
    //   Cubemap 并注入各管理器，保证其 Initialize 后 GetXXXSRV() 恒有效。
    // 注意：EditorViewport 的 CBV_SRV_UAV/Texture 分区已在 Bootstrap（Multi 模式）注册，
    //   此处在 RTV/DSV 分区之后、aoMgr/SkyboxManager 初始化之前调用。
    {
        auto &blankTex = DX12Engine::Renderer::BlankTextureProvider::GetInstance();
        blankTex.Initialize(m_context->DeviceContext->GetDevice(), m_context->DescriptorHeaps,
                            &m_context->DeviceContext->GetCommandManager(),
                            DX12Engine::Resource::HeapTag::EditorViewport);
        if (blankTex.IsInitialized()) {
            // SSAO fallback（白色 1x1，采样 .r=1.0 无遮蔽）
            DX12Engine::Renderer::AmbientOcclusionManager::GetInstance().SetFallbackWhiteSRV(blankTex.GetWhite2DSRV());
            // 环境贴图 fallback（黑色 Cubemap，无天空盒时反射为黑）
            DX12Engine::Renderer::SkyboxManager::GetInstance().SetFallbackCubeSRV(blankTex.GetBlackCubeSRV());
            // 水环境贴图 fallback（黑色 Cubemap，无环境贴图时水面反射为黑）
            DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Water().SetEnvironmentMap(blankTex.GetBlackCubeSRV());
            m_context->Logging->Info("[Editor] BlankTextureProvider initialized (white2D + blackCube)");
        } else {
            m_context->Logging->Warn("[Editor] BlankTextureProvider initialization failed");
        }
    }

    // 初始化环境光遮蔽管理器（SSAO，各端自行管理，尺寸随视口调整）
    {
        auto &aoMgr = DX12Engine::Renderer::AmbientOcclusionManager::GetInstance();
        aoMgr.SetDeviceContext(m_context->DeviceContext);
        aoMgr.Initialize(m_context->DeviceContext->GetDevice(), m_context->DescriptorHeaps,
                         m_viewport ? m_viewport->GetWidth() : 1280, m_viewport ? m_viewport->GetHeight() : 720,
                         DX12Engine::Resource::HeapTag::EditorViewport);
        // 更新 RenderScene 中的 AO 引用（Bootstrap 已设置单例指针，但 Initialize 延迟至此）
        if (auto *rs = m_context->SceneMgr->GetRenderScene())
            rs->SetAmbientOcclusionManager(&aoMgr);
        // 启用 SSAO（Game 端 Game.cpp L91 同款——GetAmbientMapSRV 在 m_enabled=false 时返回
        // fallback 白色，不启用则 Lighting 无遮蔽效果，2026-08-12）
        aoMgr.SetEnabled(true);
        // 构建 SSAO 随机向量纹理（Game 端 Game.cpp L121 同款——ComputeAO 绑定 m_randomVectorMapSRV，
        // 缺失则空句柄 → #646 INVALID_DESCRIPTOR_HANDLE / ComputeAO 崩溃，2026-08-12）
        aoMgr.BuildRandomVectorTexture();
        m_context->Logging->Info("[Editor] AmbientOcclusionManager initialized");
    }

    // 初始化 HZB 管理器（L3 深度遮挡：深度图 → mip 链，窗口尺寸派生基础数据，默认生成无开关）
    // 对齐 AO 管理器模式：各端自行管理，尺寸随视口调整；HZB 是基础数据，不依赖渲染结果即可生成
    // 2026-08-13：传入 CommandManager——创建后同步初始化 HZB 内容为远值 1.0（无效默认值纹理，
    // 对齐 BlankTextureProvider 回退模式：首帧/场景切换时 HZB 未被构建 → 内容=1.0（远）→ 不误剔）
    {
        auto &hzbMgr = DX12Engine::Renderer::HzbManager::GetInstance();
        hzbMgr.Initialize(m_context->DeviceContext->GetDevice(), m_context->DescriptorHeaps,
                          m_viewport ? m_viewport->GetWidth() : 1280, m_viewport ? m_viewport->GetHeight() : 720,
                          DX12Engine::Resource::HeapTag::EditorViewport,
                          &m_context->DeviceContext->GetCommandManager());
        m_context->Logging->Info("[Editor] HzbManager initialized");
    }

    // 初始化 SSR 管理器（屏幕空间反射：半分辨率反射图，Lighting 后独立 PASS，2026-08-12）
    // 对齐 AO/HZB 管理器模式：尺寸随视口调整（反射图 = viewport/2）；消费 G-buffer/HZB/sceneColor
    {
        auto &ssrMgr = DX12Engine::Renderer::SsrManager::GetInstance();
        ssrMgr.Initialize(m_context->DeviceContext->GetDevice(), m_context->DescriptorHeaps,
                          m_viewport ? m_viewport->GetWidth() : 1280, m_viewport ? m_viewport->GetHeight() : 720,
                          DX12Engine::Resource::HeapTag::EditorViewport,
                          m_context->DeviceContext->GetSceneColorFormat());
        // 如实反映状态：Initialize 在 SsrRenderer 失败时会提前 return 而不置 m_initialized，
        // 无条件打 "initialized" 会把编译失败伪装成成功（2026-12-01 排查时踩过）。
        if (ssrMgr.IsInitialized())
            m_context->Logging->Info("[Editor] SsrManager initialized");
        else
            m_context->Logging->Error(
                "[Editor] SsrManager 初始化失败（SsrRenderer 未就绪）→ RenderPhase::SSR 将被整体跳过");
    }

    // 初始化雾管理器（2026-12-03）：解析雾（降级档）+ 未来 Froxel 体积雾共用一套参数。
    // 常量走自带 UPLOAD 环缓冲；lighting/sky/water 的根签名 b3 直接绑它的地址。
    {
        auto &fogMgr = DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Fog();
        if (fogMgr.Initialize(m_context->DeviceContext->GetDevice()))
            m_context->Logging->Info("[Editor] FogManager initialized（解析雾 = 降级档，最大可见距离接入剔除）");
        else
            m_context->Logging->Error("[Editor] FogManager 初始化失败 → 雾效整体跳过（剔除截断同时禁用）");
    }

    // 初始化 LightManager（测试光源）
    LightManager::GetInstance().Initialize(m_context->DeviceContext->GetDevice(), m_context->DescriptorHeaps,
                                           DX12Engine::Resource::HeapTag::EditorViewport);
    LightManager::GetInstance().CreateTestLights();

    // 初始化 SkyboxManager
    SkyboxManager::GetInstance().Initialize(m_context->DeviceContext->GetDevice(), m_context->DescriptorHeaps,
                                            Resource::HeapTag::EditorViewport);
    m_context->Logging->Info("[Editor] SkyboxManager initialized");

    // 初始化 L2a 实例剔除缓冲（CullingBlueprint.md 阶段 3：块内实例矩阵 + 包围球半径 → StructuredBuffer）
    CullingLayer::CullingLayer::GetInstance().Initialize(m_context->DeviceContext->GetDevice(),
                                                         m_context->DescriptorHeaps, Resource::HeapTag::EditorViewport,
                                                         m_context->FrameResourceManager);
    m_context->Logging->Info("[Editor] InstanceCullingBuffer initialized");

    // 初始化编辑器场景管理器（组合包装 Bootstrap 的 SceneManager）
    m_editorSceneMgr.Initialize(m_context->SceneMgr, m_context);

    // 注册场景构造完成回调 System
    m_editorSceneMgr.RegisterSceneConstructSystem();

    // 初始化 OutlinerPanel 上下文（用于模板 JSON 路径解析等）
    m_outlinerPanel.InitializeContext(m_context);

    // 传场景管理器引用给 OutlinerPanel
    m_outlinerPanel.SetEditorSceneManager(&m_editorSceneMgr);

    // 注册 OutlinerPanel 选中回调（统一走 EditorLayout）
    m_outlinerPanel.SetSelectEntityCallback([this](DX12Engine::ECS::Entity entity) {
        if (m_layout)
            m_layout->SetSelectedEntity(entity);
    });
    m_outlinerPanel.SetGetSelectedEntityCallback([this]() -> DX12Engine::ECS::Entity {
        return m_layout ? m_layout->GetSelectedEntity() : DX12Engine::ECS::INVALID_ENTITY;
    });

    // 注册选中状态回调（Tab 切换时 EditorSceneManager 写入快照用）
    m_editorSceneMgr.SetGetSelectionCallback([this]() -> uint64_t {
        auto selected = m_layout ? m_layout->GetSelectedEntity() : DX12Engine::ECS::INVALID_ENTITY;
        if (selected == DX12Engine::ECS::INVALID_ENTITY)
            return 0;
        auto *registry = m_editorSceneMgr.GetRegistry();
        if (!registry)
            return 0;
        auto *nameComp = registry->TryGetComponent<DX12Engine::ECS::NameComponent>(selected);
        return nameComp ? nameComp->persistentId : 0;
    });

    // 注册恢复选中回调（Tab 切换时同步调用，不走事件驱动避免 1 帧延迟）
    m_editorSceneMgr.SetRestoreSelectionCallback(
        [this](uint64_t persistentId) { m_outlinerPanel.RestoreSelection(persistentId); });

    // 初始化大气环境层（2026-12-03：层负责其内部模块的初始化 —— 雾/天气/水）
    DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Initialize(m_context->DeviceContext->GetDevice());
    // 岸线渐隐距离（深度空间，>0 时 water.hlsl 采样场景深度做岸线渐隐）
    DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Water().SetFadeRange(2.0f);
    // 世界 UV 平铺（worldPos.xz * UVTiling——纹理跨块连续；0.01 ≈ 每 100 世界单位一个纹理周期）
    DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Water().SetUVTiling(0.01f);
    m_context->Logging->Info("[Editor] WaterManager initialized");

    // 初始化 GridManager（全局网格单例）
    GridManager::GetInstance().Initialize(m_context->DeviceContext->GetDevice());
    m_context->Logging->Info("[Editor] GridManager initialized");

    // 初始化 WireframeManager（引擎级调试线框渲染，Game/Editor 共用）
    // 深度格式取自主交换链（规则 16），PSO 具备深度测试（不写深度，调试叠加层）
    WireframeManager::GetInstance().Initialize(m_context->DeviceContext->GetDevice(),
                                               m_context->DeviceContext->GetDepthStencilFormat(),
                                               m_context->DeviceContext->GetSceneColorFormat());
    m_context->Logging->Info("[Editor] WireframeManager initialized");

    // 初始化帧临时上传分配器（64KB 单块，共 2 块）
    m_scratchAllocator.Initialize(m_context->DeviceContext->GetDevice(), 64 * 1024, L"EditorScratchAlloc");
    m_context->Logging->Info("[Editor] FrameScratchAllocator initialized");

    // 初始化资产预览管理器
    m_previewManager.Initialize(m_context->DeviceContext->GetDevice(), m_context->DeviceContext,
                                &RenderTargetPool::GetInstance());
    m_context->Logging->Info("[Editor] PreviewManager initialized");

    // 初始化缩略图纹理数组
    if (m_thumbnailArray.Initialize(m_context->DeviceContext->GetDevice(), m_context->DescriptorHeaps)) {
        m_context->Logging->Info("[Editor] ThumbnailArray initialized (capacity=%u)", m_thumbnailArray.GetCapacity());
    } else {
        m_context->Logging->Warn("[Editor] ThumbnailArray initialization failed, thumbnails disabled");
    }

    // 初始化预览缓存管理器（缩略图 DDS 磁盘缓存）
    {
        std::string cacheDir =
            (std::filesystem::path(m_context->GetProjectConfig().Root) / "Content/Cache/Thumbnails/").string();
        m_previewCache.SetCacheDirectory(cacheDir);
        m_context->Logging->Info("[Editor] PreviewCache initialized: {}", cacheDir);
    }

    // 创建预览 PBR 渲染器
    m_previewRenderer.SetDeviceContext(m_context->DeviceContext);
    m_previewRenderer.Initialize();
    m_context->Logging->Info("[Editor] PreviewPBRRenderer initialized");

    // ── 初始化场景渲染管线（Opaque + Lighting） ──
    m_opaqueRenderer = std::make_unique<Renderer::OpaqueRenderer>();
    m_opaqueRenderer->SetDeviceContext(m_context->DeviceContext);
    // PSO 描述文件解析基准：项目根（运行时工作目录非项目根，Content 未复制到 exe 目录）
    m_opaqueRenderer->SetContentRoot(m_context->GetProjectConfig().Root);
    m_opaqueRenderer->SetGeometryResourceManager(m_context->GeometryResourceManager);
    m_opaqueRenderer->SetMaterialManager(m_context->MaterialMgr);
    m_opaqueRenderer->Initialize();
    // 线框诊断模式已关闭（2026-08-09）：此前为错乱捕获临时开启（线框可见=材质问题；
    // 不可见=实体未绘制），现改用 Nsight Graphics 持续抓帧验证。需要时 SetWireframeMode(true) 重开。
    m_opaqueRenderer->SetWireframeMode(false);
    m_context->Logging->Info("[Editor] OpaqueRenderer initialized (wireframe diagnostic mode OFF)");

    // ── 水渲染器（WaterManager 数据驱动——Sea 实体走水管理器 + 透明路线）──
    m_waterRenderer = std::make_unique<Renderer::WaterRenderer>();
    m_waterRenderer->SetDeviceContext(m_context->DeviceContext);
    m_waterRenderer->SetGeometryResourceManager(m_context->GeometryResourceManager);
    m_waterRenderer->SetMaterialManager(m_context->MaterialMgr);
    m_waterRenderer->Initialize();
    // 环境层已初始化（幂等）：此处只需确认（原 WaterManager::Initialize 已并入层）
    DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Initialize(m_context->DeviceContext->GetDevice());
    m_context->Logging->Info("[Editor] WaterRenderer initialized");

    // ── 雨丝渲染器（2026-12-03，T1）──
    // 形态：实例化 + 程序化轮廓（**不需要任何纹理资产**）、GPU 回绕（零 CPU 模拟）、
    //       soft-particle 深度渐隐、参与解析雾；相位 RenderPhase::Transparent（水之后）。
    m_rainRenderer = std::make_unique<Renderer::RainRenderer>();
    m_rainRenderer->SetDeviceContext(m_context->DeviceContext);
    m_rainRenderer->Initialize();
    m_context->Logging->Info("[Editor] RainRenderer initialized");

    m_lightingRenderer = std::make_unique<Renderer::LightingRenderer>();
    m_lightingRenderer->SetDeviceContext(m_context->DeviceContext);
    m_lightingRenderer->Initialize();
    m_context->Logging->Info("[Editor] LightingRenderer initialized");

    // ── 阴影渲染器（Editor 走 ShadowPipeline::Indirect + ExecuteIndirect；直绘 PSO 保留给 Game 端）──
    m_shadowRenderer = std::make_unique<Renderer::ShadowRenderer>();
    m_shadowRenderer->SetDeviceContext(m_context->DeviceContext);
    m_shadowRenderer->SetGeometryResourceManager(m_context->GeometryResourceManager);
    m_shadowRenderer->Initialize();
    m_context->Logging->Info("[Editor] ShadowRenderer initialized");

    m_opaqueBuilder = std::make_unique<Renderer::OpaqueRenderItemBuilder>(
        m_context->FrameResourceManager, m_context->MaterialMgr, m_context->TextureMgr);
    // SubMesh 展开需要 GeometryResourceManager（获取 GetSubMeshInfo）
    m_opaqueBuilder->SetGeometryManager(m_context->GeometryResourceManager);
    // 2026-08-21 ECS→实例池同步（缺失补全）：构建器每帧组装时写入实例池槽位（权威源——
    // Transform 变动/Gizmo/属性卡修改经此自动覆盖 m_instanceData[instanceDataIndex]）
    m_opaqueBuilder->SetSceneManager(m_context->SceneMgr);
    m_context->Logging->Info("[Editor] OpaqueRenderItemBuilder initialized");

    // ── 阴影独立渲染项构建器（2026-12-03 恢复：消费 "opaque" 桶 + castsShadow 过滤）──
    // 产物 = 每几何一条**整索引区间**命令（阴影无材质语义，不按子网格切段）
    //      + 每实体一条实例数据 + 每实例一条 CullData；由 EditorBuildShadow 每帧构建，
    //      EditorFrameAccumFlatten 作为**独立段**追加（段表追加 → 阴影 pass 只消费本段命令）。
    m_shadowBuilder = std::make_unique<Renderer::ShadowRenderItemBuilder>(
        m_context->FrameResourceManager, m_context->GeometryResourceManager);
    m_shadowBuilder->SetLODSystem(m_context->LODSystem);
    m_context->Logging->Info("[Editor] ShadowRenderItemBuilder initialized");

    // ── 水构建器（桶模式，消费 "water" 桶）──
    m_waterBuilder = std::make_unique<Renderer::WaterRenderItemBuilder>(m_context->FrameResourceManager,
                                                                        m_context->MaterialMgr, m_context->CameraMgr);
    m_waterBuilder->SetGeometryManager(m_context->GeometryResourceManager);
    m_context->Logging->Info("[Editor] WaterRenderItemBuilder initialized");

    // ── 公告牌（P0：恢复可渲染；桶模式消费 "billboard" 桶；直接绘制，不走间接）──
    m_billboardRenderer = std::make_unique<Renderer::BillboardRenderer>();
    m_billboardRenderer->SetDeviceContext(m_context->DeviceContext);
    m_billboardRenderer->Initialize();
    m_billboardBuilder = std::make_unique<Renderer::BillboardRenderItemBuilder>(
        m_context->FrameResourceManager, m_context->TextureMgr, m_context->MaterialMgr);
    // dummy 几何（命令签名里的 VBV/IBV 字段；公告牌 VS 由 SV_VertexID 展开，不读顶点数据）
    m_billboardBuilder->SetDummyGeometry(m_billboardRenderer->GetDummyVBView(), m_billboardRenderer->GetDummyIBView());
    m_context->Logging->Info("[Editor] BillboardRenderer + BillboardRenderItemBuilder initialized");

    // ── HDR → LDR 色调映射（2026-12-02，引擎级开关）：关闭时系统早退，不产生任何绘制 ──
    m_tonemapRenderer = std::make_unique<Renderer::TonemapRenderer>();
    m_tonemapRenderer->SetDeviceContext(m_context->DeviceContext);
    // 描述符堆：t0 是描述符表，必须先绑堆（规则 17：与视口 sceneColor SRV 同堆域）
    m_tonemapRenderer->SetDescriptorHeaps(m_context->DescriptorHeaps);
    m_tonemapRenderer->SetHeapTag(DX12Engine::Resource::HeapTag::EditorViewport);
    m_tonemapRenderer->Initialize();

    // ── 自动曝光（2026-12-02）：资源/PSO 初始化；关闭时系统不注册、pass 不执行 ──
    {
        auto &ae = Renderer::AutoExposureManager::GetInstance();
        Renderer::AutoExposureManager::Params aeParams;
        aeParams.key = m_context->DeviceContext->GetHdrAutoKey();
        aeParams.minScale = m_context->DeviceContext->GetHdrAutoMinScale();
        aeParams.maxScale = m_context->DeviceContext->GetHdrAutoMaxScale();
        aeParams.speedBrighten = m_context->DeviceContext->GetHdrAutoSpeedBrighten();
        aeParams.speedDarken = m_context->DeviceContext->GetHdrAutoSpeedDarken();
        aeParams.deadbandEV = m_context->DeviceContext->GetHdrAutoDeadbandEV();
        aeParams.maxStepEV = m_context->DeviceContext->GetHdrAutoMaxStepEV();
        ae.SetParams(aeParams);
        if (!ae.Initialize(m_context->DeviceContext, m_context->DescriptorHeaps,
                           DX12Engine::Resource::HeapTag::EditorViewport, nullptr)) {
            m_context->Logging->Warn("[Editor] AutoExposureManager 初始化失败（自动曝光不可用，回退纯手动曝光）");
        } else {
            m_context->Logging->Info("[Editor] AutoExposureManager initialized (autoExposure={})",
                                     m_context->DeviceContext->IsHdrAutoExposureEnabled());
        }
    }

    // ── Bloom（2026-12-02）：HDR 泛光；关闭时系统不注册、链不生成 ──
    {
        auto &bloom = Renderer::BloomManager::GetInstance();
        Renderer::BloomManager::Params bloomParams;
        bloomParams.threshold = m_context->DeviceContext->GetHdrBloomThreshold();
        bloomParams.softKnee = m_context->DeviceContext->GetHdrBloomSoftKnee();
        bloomParams.intensity = m_context->DeviceContext->GetHdrBloomIntensity();
        bloomParams.upsampleWeight = m_context->DeviceContext->GetHdrBloomUpsampleWeight();
        bloom.SetParams(bloomParams);
        if (!bloom.Initialize(m_context->DeviceContext, m_context->DescriptorHeaps,
                              DX12Engine::Resource::HeapTag::EditorViewport)) {
            m_context->Logging->Warn("[Editor] BloomManager 初始化失败（Bloom 不可用）");
        } else {
            m_context->Logging->Info("[Editor] BloomManager initialized (bloom={})",
                                     m_context->DeviceContext->IsHdrBloomEnabled());
        }
    }

    // ── TAA（2026-12-02）：历史 ping-pong + resolve；关闭时不抖动投影、系统不注册 ──
    {
        auto &taa = Renderer::TaaManager::GetInstance();
        Renderer::TaaManager::Params taaParams;
        taaParams.blendWeight = m_context->DeviceContext->GetTaaBlendWeight();
        taaParams.sharpen = m_context->DeviceContext->GetTaaSharpen();
        taaParams.varianceGamma = m_context->DeviceContext->GetTaaVarianceGamma();
        taaParams.normalTol = m_context->DeviceContext->GetTaaNormalTol();
        taa.SetParams(taaParams);
        if (!taa.Initialize(m_context->DeviceContext, m_context->DescriptorHeaps,
                            DX12Engine::Resource::HeapTag::EditorViewport)) {
            m_context->Logging->Warn("[Editor] TaaManager 初始化失败（TAA 不可用）");
        } else {
            m_context->Logging->Info("[Editor] TaaManager initialized (taa=locked)");
        }
    }
    if (!m_tonemapRenderer->IsInitialized()) {
        m_context->Logging->Warn("[Editor] TonemapRenderer initialize failed（HDR 开启时将无色调映射输出）");
        m_tonemapRenderer.reset();
    } else {
        m_context->Logging->Info("[Editor] TonemapRenderer initialized (hdr=locked)");
    }

    // 注册编辑器渲染系统（2026-08-19 拆分：构建器/FrameSync/剔除/后处理/主渲染管线各独立文件）
    RegisterEditorBuilderSystems();
    RegisterEditorFrameSync();
    RegisterEditorCullingSystem();
    RegisterEditorPostProcessSystems();
    RegisterEditorPipelineSystems();

    // 创建内置球体 mesh（纹理/材质预览用）
    {
        auto sphere = m_previewRenderer.CreatePreviewSphere(Resource::GpuResourceManager::GetInstance(),
                                                            m_context->GeometryResourceManager);
        if (sphere) {
            m_context->Logging->Info("[Editor] Preview sphere created: {} verts, {} indices", sphere->vertexCount,
                                     sphere->indexCount);
        } else {
            m_context->Logging->Warn("[Editor] Failed to create preview sphere (will fall back to loaded meshes)");
        }
    }

    // 注册引擎级系统（2026-08-19 拆分：核心系统 + 八叉树粗筛各独立文件）
    RegisterEditorCoreSystems();
    RegisterEditorOctreeCullingSystem();

    // 初始化编辑器布局
    m_layout = std::make_unique<EditorLayout>(m_context);
    if (!m_layout->Initialize()) {
        m_context->Logging->Error("[Editor] Failed to initialize editor layout");
        return false;
    }

    // ── 初始化并注册面板 ──

    // 初始化控制台面板（创建 spdlog sink 并注册）
    m_consolePanel.Initialize();

    // 初始化动画视口面板（注入上下文，创建预览 RT）
    m_animViewportPanel.InitializeContext(m_context);
    m_animViewportPanel.SetPreviewRenderer(&m_previewRenderer);
    m_animViewportPanel.SetScratchAllocator(&m_scratchAllocator);
    m_animViewportPanel.Initialize();

    // 初始化文件浏览器（设置 Content 根目录）
    if (m_context->ProjectConfig) {
        m_assetBrowser.SetContentRoot(m_context->ProjectConfig->ContentRoot);
        m_assetManager.SetContentRoot(m_context->ProjectConfig->ContentRoot);
        if (m_context->DeviceContext) {
            m_assetManager.SetDevice(m_context->DeviceContext->GetDevice());
            m_assetManager.SetCommandManager(&m_context->DeviceContext->GetCommandManager());
        }
    }

    // 设置预览渲染上下文（AssetBrowser 直接持有，不再通过 Layout 转发）
    m_assetManager.SetPreviewContext(&m_previewManager, &m_previewRenderer, &m_thumbnailArray, &m_scratchAllocator,
                                     m_context);

    // 设置缩略图数组引用
    m_assetManager.SetThumbnailArray(&m_thumbnailArray);

    // 加载默认场景（标准天空盒 + 空世界，此时 m_gameCtx 已就绪）
    m_assetManager.LoadSceneDescription(m_editorSceneMgr.GetDefaultSceneDescription());

    // 加载磁盘缓存的缩略图
    m_assetManager.LoadThumbnailPack(m_context->DeviceContext);

    // 设置资产浏览器布局代理（预览 ID 同步、面板显示等）
    // 这些回调通过 Layout 的预览状态和 Properties 面板交互
    m_assetManager.SetLayoutProxy(
        [this](PreviewId id) {
            // 通过 Layout 设置预览 ID（Properties 面板读取）
            // 当前 Layout 的 DrawProperties 直接读取 m_previewManager 和 m_previewId
            // 后期当 Properties 独立为 Panel 后，改为直接通知 PropertiesPanel
            m_layout->SetPreviewId(id);
            m_layout->SetPreviewManager(&m_previewManager);
        },
        [this]() { m_layout->ShowPreviewPanel(); });

    // 设置场景切换回调（AssetBrowser 加载新场景前释放旧场景资源）
    m_assetManager.SetSceneSwitcher(
        [this](const std::string &sceneName, const std::filesystem::path &sceneFilePath) -> bool {
            return m_editorSceneMgr.SwitchScene(sceneName.empty() ? sceneFilePath.stem().string() : sceneName,
                                                sceneFilePath);
        });

    // 注册面板到 Layout
    m_layout->RegisterPanel(&m_assetManager);
    m_layout->RegisterPanel(&m_assetBrowser);
    m_layout->RegisterPanel(&m_consolePanel);
    m_layout->RegisterPanel(&m_outlinerPanel);
    m_layout->RegisterPanel(&m_animViewportPanel);
    // 渲染参数面板（2026-12-02）：注入 DeviceContext 后注册；参数改动即时生效
    m_environmentPanel.SetDeviceContext(m_context->DeviceContext);
    m_layout->RegisterPanel(&m_environmentPanel);

    // 初始化编辑器视口预览
    m_viewport = std::make_unique<EditorViewport>(m_context);
    if (!m_viewport->Initialize()) {
        m_context->Logging->Error("[Editor] Failed to initialize editor viewport");
        return false;
    }

    // 注册 EditorWireframeRenderSystem（调试线框叠加）
    // 注册时机必须在 m_viewport->Initialize() 之后——EditorSkyboxRenderSystem 在 viewport 初始化时注册，
    // 而 Wireframe 需在 Skybox 之后绘制（Skybox 会把 sceneColor 转 RENDER_TARGET 覆盖整屏，规则：线框画最上层）
    RegisterEditorWireframeSystem();

    // 初始化空间划分（世界中心/范围基于场景 worldConfig，S1_SpatialCulling.md §7.5）：
    // 场景 JSON 显式配置优先；缺失 → 默认 {0,0,0}/3000 兜底 + SpatialHashGrid::Build 阶段 1 按实体
    // 包围盒自动推导覆盖（永不越界）。此前硬编码 {0,0,0},3000 小于 City 场景范围 → 逐实体
    // AddEntity 触发动态扩容 O(N²) 卡死（2026-08-09 阻塞根因）。
    // 2026-08-10 迁移：调用点改走剔除层门面 CullingLayer::CullingLayer::GetInstance().SpatialIndex()
    // （旧系统 OctreeSystem 已于同日删除）
    {
        auto &spatialIndex = CullingLayer::CullingLayer::GetInstance().SpatialIndex();
        if (!spatialIndex.IsInitialized()) {
            DirectX::XMFLOAT3 worldCenter = {0.0f, 0.0f, 0.0f};
            float worldSize = 3000.0f; // 默认兜底（Build 阶段 1 会按实体范围覆盖）
            bool fromConfig = false;
            if (auto wc = m_editorSceneMgr.GetWorldConfig(); wc && wc->worldSize > 0.0f) {
                worldCenter = {wc->center[0], wc->center[1], wc->center[2]};
                worldSize = wc->worldSize;
                fromConfig = true;
            }
            spatialIndex.Initialize(worldCenter, worldSize);
            // [Diag] worldConfig 消费诊断（2026-08-10 阻塞排查）：确认空间索引初始化来源——
            // fromConfig=true = 场景 JSON worldConfig 显式/推导；false = 默认兜底 3000
            // （Build 阶段 1 随后按实体包围盒覆盖，见 [SpatialHashGrid][Diag] Build 日志）
            m_context->Logging->Info(
                "[Editor] SpatialHashGrid initialized (worldSize={:.0f} center=({:.1f},{:.1f},{:.1f}) "
                "fromConfig={})",
                worldSize, worldCenter.x, worldCenter.y, worldCenter.z, fromConfig ? 1 : 0);
        }
    }

    // 将视口 SRV 传递给布局
    m_layout->SetViewportSRV(m_viewport->GetOutputSRV());
    m_layout->SetViewportSize(m_viewport->GetWidth(), m_viewport->GetHeight());

    // 初始化声明式输入驱动的相机系统
    m_cameraSystem = std::make_unique<EditorCameraSystem>();
    m_cameraSystem->Initialize(m_context);
    m_cameraSystem->SetEditorSceneManager(m_editorSceneMgr.GetSceneManager());
    m_cameraSystem->SetViewportSize(m_viewport->GetWidth(), m_viewport->GetHeight());
    m_cameraSystem->SetGetCurrentToolCallback(
        [this]() -> ViewportTool { return m_toolbar ? m_toolbar->GetCurrentTool() : ViewportTool::Cursor; });
    m_cameraSystem->SetGetCursorModeCallback(
        [this]() -> CursorMode { return m_toolbar ? m_toolbar->GetCursorMode() : CursorMode::View; });
    m_cameraSystem->SetGetCandidatesCallback(
        [this]() -> const DX12Engine::Renderer::CulledSet * { return &m_octreeCandidates; });
    m_cameraSystem->SetSelectEntityCallback([this](uint64_t persistentId) {
        // 通过 persistentId 查找实体并设置选中
        if (!m_layout || !m_context->SceneMgr)
            return;
        auto *registry = m_context->SceneMgr->GetRegistry();
        if (!registry)
            return;
        // 遍历所有 NameComponent 查找匹配 persistentId 的实体
        auto nameView = registry->view<NameComponent>();
        for (auto entity : nameView) {
            auto &nc = nameView.get<NameComponent>(entity);
            if (nc.persistentId == persistentId) {
                m_layout->SetSelectedEntity(entity);
                return;
            }
        }
    });

    // 设置获取选中实体回调（F 聚焦用）
    m_cameraSystem->SetGetSelectedEntityCallback(
        [this]() -> ECS::Entity { return m_layout ? m_layout->GetSelectedEntity() : ECS::INVALID_ENTITY; });

    // 初始化视口工具栏
    m_toolbar = std::make_unique<EditorViewportToolbar>();
    m_toolbar->Initialize(m_context);

    // 注册视口工具栏回调（在 EditorLayout::DrawViewport 中叠加）
    if (m_layout) {
        m_layout->SetViewportToolbarCallback([this](ImVec2 viewportPos, ImVec2 viewportSize) {
            // 无 Tab 时不显示工具栏
            if (m_toolbar && !m_editorSceneMgr.GetOpenTabs().empty()) {
                m_toolbar->DrawToolbar(viewportPos, viewportSize);
            }
        });
    }

    // 创建并初始化 Gizmo 系统
    m_gizmoSystem = std::make_unique<EditorGizmoSystem>();
    m_gizmoSystem->Initialize(m_context);
    m_gizmoSystem->SetGetGizmoOpCallback(
        [this]() -> int { return m_toolbar ? m_toolbar->GetCurrentGizmoOp() : 0; }); // 0 = ImGuizmo::TRANSLATE
    m_gizmoSystem->SetGetSelectedEntityCallback(
        [this]() -> DX12Engine::ECS::Entity { return m_layout->GetSelectedEntity(); });

    // 注册视口叠加回调（Gizmo + ViewCube 在视口图像上叠加绘制）
    if (m_layout) {
        m_layout->SetViewportOverlayCallback([this](ImVec2 viewportMin, ImVec2 viewportMax) {
            if (m_gizmoSystem && !m_editorSceneMgr.GetOpenTabs().empty()) {
                m_gizmoSystem->DrawGizmo(viewportMin, viewportMax);
                m_gizmoSystem->DrawViewCube(viewportMin, viewportMax);
            }
        });
    }

    // 注册相机更新回调（Immediate 路径）
    if (m_context->FrameDriver) {
        m_context->FrameDriver->RegisterImmediateCallback(
            [this]() {
                // 新系统：更新相机悬停状态
                if (m_cameraSystem) {
                    m_cameraSystem->SetViewportHovered(m_layout->IsViewportHovered());
                }

                // 更新 PassConstants（由 EditorCameraSystem 统一处理）
                if (m_cameraSystem) {
                    m_cameraSystem->UpdatePassConstants();
                } else {
                    // 回退：旧路径
                    m_context->CameraMgr->UpdateMainCamera();

                    const auto &camera = m_context->CameraMgr->GetMainCamera();
                    auto &passConstants = m_context->FrameResourceManager->GetPassConstants();

                    XMStoreFloat4x4(&passConstants.View, camera.ViewMatrix);
                    XMStoreFloat4x4(&passConstants.Proj, camera.ProjMatrix);
                    XMStoreFloat4x4(&passConstants.ViewProj, camera.ViewProjMatrix);
                    XMStoreFloat4x4(&passConstants.InvView, camera.InverseView);
                    XMStoreFloat4x4(&passConstants.InvProj, camera.InverseProj);
                    XMStoreFloat4x4(&passConstants.InvViewProj, camera.InverseViewProj);
                    XMStoreFloat4x4(&passConstants.PrevViewProj, camera.PrevViewProjMatrix);

                    passConstants.CameraPos = camera.Position;
                    passConstants.TotalTime = static_cast<float>(m_context->MainTimer->GetGameTime());
                    passConstants.DeltaTime = m_context->MainTimer->GetDeltaTime();
                    passConstants.NearPlane = camera.NearPlane;
                    passConstants.FarPlane = camera.FarPlane;
                    passConstants.AspectRatio = camera.AspectRatio;
                    passConstants.FrameCount = m_context->FrameDriver->GetFrameStats().frameNumber;
                    // 抖动相位源：与（将来的）随机采样 SSR 共享同一个样本索引
                    if (m_context->CameraMgr)
                        m_context->CameraMgr->SetSampleIndex(passConstants.FrameCount);
                }

                // 获取当前相机引用（用于后续 LightManager/WaterManager/GridManager 更新）
                const auto &camera = m_context->CameraMgr->GetMainCamera();

                auto *renderScene = m_context->SceneMgr->GetRenderScene();

                // 从 ECS 收集光源数据并填充到 LightManager（按 sceneId 过滤）
                auto *registry = m_context->SceneMgr->GetRegistry();
                if (registry && renderScene) {
                    auto *lightMgr = renderScene->GetLightManager();
                    if (lightMgr) {
                        lightMgr->ResetLightData();

                        uint64_t activeSceneId = m_editorSceneMgr.GetActiveSceneId();
                        auto view = registry->view<ECS::LightComponent, ECS::TransformComponent>();
                        for (auto entity : view) {
                            auto *tag = registry->TryGetComponent<SceneTagComponent>(entity);
                            if (tag && tag->sceneId != activeSceneId)
                                continue;

                            const auto &lc = view.get<ECS::LightComponent>(entity);
                            const auto &tc = view.get<ECS::TransformComponent>(entity);

                            DX12Engine::Renderer::Light light = {};
                            // 着色器使用 light.Strength.xyz 作为辐射度，忽略 .w
                            // 所以这里把 color * intensity 合并到 xyz，用户属性卡编辑时 color∈[0,1], intensity∈[0,10]
                            DirectX::XMFLOAT3 radiance;
                            radiance.x = lc.strength.x * lc.strength.w;
                            radiance.y = lc.strength.y * lc.strength.w;
                            radiance.z = lc.strength.z * lc.strength.w;
                            light.Strength = DirectX::XMFLOAT4(radiance.x, radiance.y, radiance.z, 1.0f);
                            light.FalloffStart = lc.falloffStart;
                            light.FalloffEnd = lc.falloffEnd;
                            light.SpotPower = lc.spotPower;
                            light.Range = lc.range;
                            light.CastShadow = lc.castShadow;
                            light.ShadowBias = lc.shadowBias;

                            if (lc.type < 0.5f) { // Directional
                                DirectX::XMVECTOR forward = DirectX::XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f);
                                DirectX::XMVECTOR quat = DirectX::XMLoadFloat4(&tc.rotation);
                                DirectX::XMVECTOR dir = DirectX::XMVector3Rotate(forward, quat);
                                DirectX::XMStoreFloat4(&light.Direction, dir);
                                light.Type = 0.0f;
                                lightMgr->SetDirectionalLight(light, 0);
                            } else if (lc.type < 1.5f) { // Point
                                light.Position = DirectX::XMFLOAT4(tc.position.x, tc.position.y, tc.position.z, 0.0f);
                                light.Type = 1.0f;
                                lightMgr->AddPointLight(light);
                            } else { // Spot
                                light.Position = DirectX::XMFLOAT4(tc.position.x, tc.position.y, tc.position.z, 0.0f);
                                DirectX::XMVECTOR forward = DirectX::XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f);
                                DirectX::XMVECTOR quat = DirectX::XMLoadFloat4(&tc.rotation);
                                DirectX::XMVECTOR dir = DirectX::XMVector3Rotate(forward, quat);
                                DirectX::XMStoreFloat4(&light.Direction, dir);
                                light.Type = 2.0f;
                                lightMgr->AddSpotLight(light);
                            }
                        }

                        // 环境光（2026-12-03 单向数据流）：**不再**从场景描述回灌。
                        //   运行期唯一来源是 LightManager 自己的 m_ambientLight（ResetLightData 会自恢复）；
                        //   场景描述只在场景加载时由 SceneConstructor 注入一次。
                        //   （此前这里每帧回灌 → 面板/运行时改的环境光会被立即覆盖。）

                        uint64_t completedFence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                        lightMgr->UpdateAndUpload(m_context->GetNextFence(), completedFence, camera);
                    }
                }

                DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Water().CollectFromECS(registry);
                DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Water().UpdateAndUpload(m_context->GetNextFence(),
                                                            m_context->GetCompletedFence());
                GridManager::GetInstance().UpdateAndUpload(m_context->GetNextFence(), camera.ViewProjMatrix,
                                                           camera.Position);

                // WireframeManager：上传上一帧收集的调试线列表（声明式收集在 UI 阶段 → 录制在渲染阶段，延迟一帧）
                if (m_viewport) {
                    WireframeManager::GetInstance().SetViewportSize((float)m_viewport->GetWidth(),
                                                                    (float)m_viewport->GetHeight());
                }
                WireframeManager::GetInstance().UpdateAndUpload(m_context->GetNextFence(), camera);

                m_context->FrameResourceManager->UpdatePassConstants();

                // ── 视口悬停检测与输入上下文切换 ──
                {
                    auto *inputMgr = m_context->InputMgr;
                    bool viewportHovered = m_layout->IsViewportHovered();
                    static bool wasViewportHovered = false;

                    if (viewportHovered && !wasViewportHovered) {
                        inputMgr->PushContext("Viewport");
                    } else if (!viewportHovered && wasViewportHovered) {
                        inputMgr->PopContext();
                    }
                    wasViewportHovered = viewportHovered;
                }

                // ── Outliner 焦点检测与输入上下文切换 ──
                {
                    auto *inputMgr = m_context->InputMgr;
                    bool outlinerFocused = m_outlinerPanel.IsOutlinerFocused();
                    static bool wasOutlinerFocused = false;

                    if (outlinerFocused && !wasOutlinerFocused) {
                        inputMgr->PushContext("Outliner");
                    } else if (!outlinerFocused && wasOutlinerFocused) {
                        inputMgr->PopContext();
                    }
                    wasOutlinerFocused = outlinerFocused;
                }

                // 渲染编辑器视口 — 尺寸检查
                if (m_viewport) {
                    uint32_t vpW = m_layout->GetViewportWidth();
                    uint32_t vpH = m_layout->GetViewportHeight();
                    if (vpW > 0 && vpH > 0) {
                        // TAA 抖动 NDC 换算必须跟随 **viewport** 尺寸（窗口尺寸 ≠ 面板尺寸时否则抖幅错）。
                        // 只更新换算基准、不重算矩阵/不推进 Halton 相位，因此每帧调用是安全的。
                        if (m_context->CameraMgr)
                            m_context->CameraMgr->SetJitterViewportSize(vpW, vpH);
                    }
                    if (vpW > 0 && vpH > 0 && (vpW != m_viewport->GetWidth() || vpH != m_viewport->GetHeight())) {
                        m_viewport->OnResize(vpW, vpH);
                        m_layout->SetViewportSRV(m_viewport->GetOutputSRV());
                        m_layout->SetViewportSize(vpW, vpH);
                        if (m_cameraSystem)
                            m_cameraSystem->SetViewportSize(vpW, vpH);
                        // HZB mip 链尺寸必须跟随 viewport（= 深度图尺寸，规则 9 尺寸比对防重复重建）。
                        // 注意：不能用 WindowResizeSystem 的窗口尺寸——viewport（ImGui 面板）尺寸与
                        // 窗口尺寸可能不一致，错位会导致 HZB 与深度图尺寸不匹配、遮挡测试采样错乱
                        auto &hzbMgr = DX12Engine::Renderer::HzbManager::GetInstance();
                        if (hzbMgr.IsInitialized())
                            hzbMgr.OnResize(vpW, vpH);
                        // SSR 反射图尺寸跟随 viewport（= viewport/2，内部比对防重复重建，规则 9）
                        auto &ssrMgr = DX12Engine::Renderer::SsrManager::GetInstance();
                        if (ssrMgr.IsInitialized())
                            ssrMgr.OnResize(vpW, vpH);
                        // SSAO RT 尺寸跟随 viewport（2026-08-12 修复：原在窗口缩放回调用窗口尺寸 →
                        // SSAO 图与 viewport 错位 → Lighting 采样错乱 → 反射图垃圾值/颜色颠倒；
                        // 对齐 HZB/SSR 用 viewport 尺寸，内部比对防重复重建，规则 9）
                        auto &aoMgr = DX12Engine::Renderer::AmbientOcclusionManager::GetInstance();
                        if (aoMgr.IsInitialized())
                            aoMgr.OnResize(vpW, vpH);
                        // 雨丝（T1）：视口尺寸用于 soft-particle 的屏幕 UV 换算（1/width、1/height）
                        if (m_rainRenderer)
                            m_rainRenderer->OnResize(vpW, vpH);
                    }
                    // 每帧更新视口屏幕坐标（用于射线检测）
                    if (m_cameraSystem && m_layout) {
                        m_cameraSystem->SetViewportRect(m_layout->GetViewportMin(), m_layout->GetViewportMax());
                    }
                }
            },
            "EditorCameraUpdate");
    }

    // 所有模块初始化完成后再注册绘制回调，确保第一帧时所有资源已就绪
    m_layout->Register();

    // 注册场景 Tab 栏绘制回调（在视口窗口顶部，内容区域之前渲染，传入 SRV）
    m_layout->SetViewportTabBarCallback([this](ImTextureID srv, ImVec2 *outImageMin, ImVec2 *outImageMax) {
        m_editorSceneMgr.DrawTabBar(srv, outImageMin, outImageMax);
    });

    // 注册场景加载回调（Tab 切换时触发，通过 SceneConstructor 异步加载场景）
    m_editorSceneMgr.SetOnLoadSceneCallback(
        [this](const std::string &sceneName, const std::filesystem::path &sceneFilePath) {
            m_context->Logging->Info("[Editor] Tab switch triggered loading: '{}' (path: {})", sceneName,
                                     sceneFilePath.string());
            // 直接通过 AssetManager 加载场景文件，不触发 SwitchScene 回调
            // （SwitchScene 已在 ProcessPendingTabSwitch 中完成）
            m_assetManager.LoadSceneFromFile(sceneFilePath);
        });

    // 注册退出确认弹窗绘制回调
    m_layout->RegisterDrawCallback([this]() { DrawExitConfirmPopup(); });

    // 注册 Tab 保存确认弹窗绘制回调（独立于 TabBar 上下文，避免弹窗不渲染）
    m_layout->RegisterDrawCallback([this]() { m_editorSceneMgr.DrawSaveConfirmPopup(); });

    // 引擎监控（Engine Monitor）不在这里注册：按引擎 CORE 惯例由 Bootstrap 初始化并挂在 GameContext 上
    // （见 Docs/architecture/core/EngineMonitor.md）——Editor/Game 都自动获得，无需各自接线。
    m_isInitialized = true;
    m_context->Logging->Info("[Editor] Editor initialized successfully");
    return true;
}

void Editor::FinalizePreviewMesh() {
    // 轮询等待 GeometryResourceManager 中的待处理加载完成
    // 用于预览 mesh 的异步加载完成后的最终确认
    // 当前实现：检查 AssetBrowser 的预览状态，如果正在加载则等待
    // 具体逻辑在 AssetBrowser 的 OnFileDoubleClick 回调中处理
}

void Editor::CachePreviewThumbnail(PreviewId id) {
    if (!m_thumbnailArray.IsInitialized() || !m_previewCache.IsInitialized())
        return;

    auto *ctx = m_previewManager.GetContext(id);
    if (!ctx || ctx->arraySlice == UINT32_MAX)
        return;

    // 回读预览渲染结果
    auto result = m_thumbnailArray.ReadbackSlice(ctx->arraySlice, m_context->DeviceContext);
    if (!result.pixels)
        return;

    // 生成缓存键
    std::string cacheKey = m_previewCache.MakeCacheKey(m_assetManager.GetPreviewFilePath());

    // 写入 DDS 磁盘缓存
    m_previewCache.WriteDDS(cacheKey, result.width, result.height, result.pixels);

    // 更新缩略图映射
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = {};
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = {};
    // 在 ImGui 堆中分配 SRV 描述符
    auto &debugUI = DebugUI::DebugUIManager::Get();
    debugUI.AllocateSrvDescriptor(&srvCpu, &srvGpu);
    m_thumbnailArray.CreateSliceSRV(ctx->arraySlice, srvCpu);
    m_assetManager.RegisterThumbnail(m_assetManager.GetPreviewFilePath(), srvGpu, ctx->arraySlice);

    PreviewCacheManager::FreeDDSData(result.pixels);
}

int Editor::Run() {
    if (!m_isInitialized) {
        m_context->Logging->Error("[Editor] Run() called before Initialize()");
        return 1;
    }

    m_isRunning = true;
    m_context->Logging->Info("[Editor] Editor main loop started");

    while (m_isRunning && !m_context->Window->ShouldClose()) {
        // 1. 更新计时器
        m_context->MainTimer->Tick();

        // 2. 推进异步加载
        m_context->BackgroundExecutor->Tick();

        // 3. 驱动帧循环
        m_context->FrameDriver->Tick();

        // 处理待处理的 Tab 切换（ImGui 渲染完成后执行，避免在渲染中切换场景）
        m_editorSceneMgr.ProcessPendingTabSwitch();

        // 4. 同步选中实体到 Layout（通过 Layout 的统一选中入口）
        if (m_layout) {
            auto sel = m_layout->GetSelectedEntity();
            (void)sel; // 确保选中状态已从快照恢复，此处只需保留引用
        }

        // 4. 检查是否需要缓存缩略图
        if (m_assetManager.NeedsThumbnailCache()) {
            CachePreviewThumbnail(m_assetManager.GetDetailPreviewId());
            m_assetManager.ClearThumbnailCacheFlag();
        }

        // ── 统一回收所有延迟释放的 GPU 资源（主线程，每帧） ──
        {
            auto &cmdMgr = m_context->DeviceContext->GetCommandManager();
            auto &fenceMgr = cmdMgr.GetFenceManager();
            auto *directFence = fenceMgr.GetFence(D3D12_COMMAND_LIST_TYPE_DIRECT);
            uint64_t completedFence = directFence ? directFence->Get()->GetCompletedValue() : 0;

            if (completedFence > 0) {
                Resource::GpuResourceManager::GetInstance().Update(completedFence);
                Resource::DepthStencilPool::GetInstance().Reclaim(completedFence);
                Resource::RenderTargetPool::GetInstance().Reclaim(completedFence);

                if (m_context->TextureMgr)
                    m_context->TextureMgr->Reclaim(completedFence);
                if (m_context->GeometryResourceManager)
                    m_context->GeometryResourceManager->Reclaim(completedFence);
                if (m_context->SkeletonMgr)
                    m_context->SkeletonMgr->Reclaim(completedFence);

                // 每 60 帧清理池中长时间未使用的 GPU 资源
                if (m_context->FrameDriver && m_context->FrameDriver->GetFrameStats().frameNumber % 60 == 0) {
                    Resource::RenderTargetPool::GetInstance().PurgeUnused(
                        m_context->FrameDriver->GetFrameStats().frameNumber, 120);
                    Resource::DepthStencilPool::GetInstance().PurgeUnused(
                        m_context->FrameDriver->GetFrameStats().frameNumber, 120);
                }
            }
        }

        // 5. 检查窗口关闭标志
        if (m_context->Window->ShouldClose() && !m_pendingExit) {
            // 用 hash 对比检查是否有未保存修改
            bool hasUnsaved = (m_editorSceneMgr.ComputeSceneHash() != m_editorSceneMgr.GetSceneHash());
            if (hasUnsaved) {
                m_pendingExit = true; // 暂停退出，弹确认对话框
            } else {
                m_isRunning = false; // 无修改，直接退出
            }
        }
    }

    m_context->Logging->Info("[Editor] Editor main loop ended");
    return 0;
}

void Editor::DrawExitConfirmPopup() {
    if (!m_pendingExit)
        return;

    ImGui::OpenPopup("ExitConfirmPopup");
    if (ImGui::BeginPopupModal("ExitConfirmPopup", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("The current scene has unsaved changes.");
        ImGui::Separator();
        ImGui::Text("Do you want to save before exiting?");

        if (ImGui::Button("Save", ImVec2(120, 0))) {
            auto &tabs = m_editorSceneMgr.GetOpenTabs();
            if (!tabs.empty()) {
                const auto &tab = tabs[m_editorSceneMgr.GetActiveTabIndex()];
                std::filesystem::path savePath = tab.filePath;
                if (savePath.empty()) {
                    savePath = std::filesystem::path(m_context->GetProjectConfig().Root) / "Content" /
                               (tab.name + ".scene.json");
                }
                m_editorSceneMgr.SaveSceneAs(savePath);
            }
            m_pendingExit = false;
            m_isRunning = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Don't Save", ImVec2(120, 0))) {
            m_pendingExit = false;
            m_isRunning = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(120, 0))) {
            m_pendingExit = false; // 取消退出，恢复运行
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void Editor::Shutdown() {
    if (!m_isInitialized && !m_isRunning)
        return;

    m_isRunning = false;

    if (m_context) {
        m_context->FlushAllQueues();
    }

    // 关闭视口预览
    if (m_viewport) {
        m_viewport->Shutdown();
        m_viewport.reset();
    }

    // ── 将缩略图打包写入磁盘缓存（正常退出时保存，需在 layout 销毁前） ──
    if (m_thumbnailArray.IsInitialized() && m_previewCache.IsInitialized()) {
        const auto &thumbMap = m_assetManager.GetThumbnailMap();
        m_context->Logging->Info("[Editor] Saving {} thumbnails to disk cache...", thumbMap.size());

        // 收集所有有效缩略图数据
        struct PackedEntry {
            std::string filePath;
            std::vector<uint8_t> ddsData;
        };
        std::vector<PackedEntry> entries;
        for (const auto &[filePath, entry] : thumbMap) {
            if (entry.slice == UINT32_MAX || entry.gpuHandle.ptr == 0)
                continue;
            auto result = m_thumbnailArray.ReadbackSlice(entry.slice, m_context->DeviceContext);
            if (!result.pixels)
                continue;
            PackedEntry pe;
            pe.filePath = filePath;
            auto writeU32 = [](std::vector<uint8_t> &v, uint32_t val) {
                v.push_back(val & 0xFF);
                v.push_back((val >> 8) & 0xFF);
                v.push_back((val >> 16) & 0xFF);
                v.push_back((val >> 24) & 0xFF);
            };
            writeU32(pe.ddsData, 0x20534444); // "DDS "
            struct DDSHeader {
                uint32_t size = 124;
                uint32_t flags = 0x100F;
                uint32_t height;
                uint32_t width;
                uint32_t pitchOrLinearSize;
                uint32_t depth = 0;
                uint32_t mipMapCount = 1;
                uint8_t reserved1[44] = {};
                uint32_t caps = 0x1000;
                uint8_t reserved2[16] = {};
            };
            DDSHeader hdr;
            hdr.width = result.width;
            hdr.height = result.height;
            hdr.pitchOrLinearSize = result.width * 4;
            auto hdrBytes = reinterpret_cast<const uint8_t *>(&hdr);
            pe.ddsData.insert(pe.ddsData.end(), hdrBytes, hdrBytes + sizeof(hdr));
            auto pixelBytes = static_cast<const uint8_t *>(result.pixels);
            pe.ddsData.insert(pe.ddsData.end(), pixelBytes, pixelBytes + result.width * result.height * 4);
            PreviewCacheManager::FreeDDSData(result.pixels);
            entries.push_back(std::move(pe));
        }

        if (!entries.empty()) {
            std::string packPath = (std::filesystem::path(m_context->GetProjectConfig().Root) /
                                    "Content/Cache/Thumbnails/thumbnails.thumb")
                                       .string();
            std::filesystem::create_directories(std::filesystem::path(packPath).parent_path());
            std::ofstream file(packPath, std::ios::binary);
            if (file.is_open()) {
                uint32_t count = static_cast<uint32_t>(entries.size());
                file.write(reinterpret_cast<const char *>(&count), sizeof(count));
                for (auto &pe : entries) {
                    uint32_t keyLen = static_cast<uint32_t>(pe.filePath.size());
                    uint32_t ddsLen = static_cast<uint32_t>(pe.ddsData.size());
                    file.write(reinterpret_cast<const char *>(&keyLen), sizeof(keyLen));
                    file.write(pe.filePath.data(), keyLen);
                    file.write(reinterpret_cast<const char *>(pe.ddsData.data()), ddsLen);
                }
                file.close();
                m_context->Logging->Info("[Editor] Thumbnail pack saved: {} ({} thumbnails)", packPath, count);
            }
        }
    }

    // 关闭面板（在 Layout 销毁前，确保 sink 等资源被清理）
    m_consolePanel.Shutdown();

    // 关闭编辑器布局
    if (m_layout) {
        m_layout->Shutdown();
        m_layout.reset();
    }

    SystemRegistry::Clear();

    // 关闭资产预览系统
    m_thumbnailArray.Shutdown();
    m_previewManager.Shutdown();
    m_scratchAllocator.Shutdown();

    // 关闭全局单例
    GridManager::GetInstance().Shutdown();

    // 保存当前场景的快照到磁盘
    m_editorSceneMgr.SaveCurrentSnapshotToDisk();

    m_isInitialized = false;
    m_context->Logging->Info("[Editor] Editor shutdown complete");
}
