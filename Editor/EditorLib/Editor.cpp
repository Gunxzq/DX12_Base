#include "Editor.h"
#include "Asset/Definitions/SceneDescription.h" // SceneDescription（场景描述类型：打开/导出链路共用）
#include "DebugUI/DebugUIManager.h"
#include "ECS/Core/Components/Name.h"
#include "Container/Shell/EditorLayout.h"
#include "Config/EditorStrings.h"
#include "Container/ViewportHost/EditorViewport.h"
#include "Framework/SystemRegistry.h" // SystemRegistry::Clear()（Shutdown 清理）
#include "Platform/Input/InputContextStack.h"
#include "Platform/Input/InputManager.h"
#include "Platform/Input/InputSystem.h"
#include "Platform/Windows/Window.h"
// 物理步进已移到 EditorPhysicsSystem.cpp（Update 同步点），Editor.cpp 不再直接调用 PhysicsWorld
#include "Editors/EditorContentRouter.h" // EditorUI::SetEditorResolver（会话 → 编辑器）
#include "Container/TabBar/ViewportTabBar.h"    // T4：Tab 栏已搬到视口层（TabBarHost 注入 + Draw）
#include "Editors/SceneEditor/SceneEditor.h"
#include "Properties/ComponentEditorRegistrations.h"
#include "Renderer/Core/BlankTextureProvider.h" // 空白纹理提供者（AO/Skybox/Water fallback，引擎 CORE 共用）
#include "Renderer/World/Runtime/CullingLayer/CullingLayer.h" // 剔除层门面（迁移后 Editor 调用点入口）
#include "Renderer/Debug/WireframeManager.h"
#include "Renderer/Effects/AO/AmbientOcclusionManager.h"
#include "Renderer/Effects/AutoExposure/AutoExposureManager.h" // 自动曝光（全 GPU 三段式，Tonemap 之前）
#include "Renderer/Effects/Bloom/BloomManager.h"               // Bloom（HDR 泛光，Tonemap 之前）
#include "Renderer/Effects/Hzb/HzbManager.h"       // HZB 管理器（L3 深度遮挡，屏幕空间基础数据，对齐 AO 目录）
#include "Renderer/Effects/SSR/SsrManager.h"       // SSR 管理器（屏幕空间反射：半分辨率反射图，Lighting 后独立 PASS）
#include "Renderer/Effects/Taa/TaaManager.h"       // TAA（时域抗锯齿，Tonemap 之前）
#include "Renderer/World/Environment/Fog/FogManager.h"
#include "Renderer/World/Environment/Weather/WeatherManager.h"
#include "Renderer/World/Environment/Hdr/HdrManager.h"
#include "Renderer/World/Scene/Water/WaterManager.h" // 大气环境层（层负责初始化其内部模块：雾/天气/水）
#include "Renderer/World/Environment/Fog/FogManager.h"   // 解析雾参数（降级档）+ 剔除截断距离来源
#include "Renderer/World/Scene/Water/WaterManager.h"
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Resource/Material/MaterialManager.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/World/Scene/CameraManager.h"
#include "Renderer/World/Scene/GridManager.h"
#include "Renderer/World/Scene/LightManager/LightManager.h"
#include "Renderer/World/Environment/Sky/SkyboxManager.h"
#include "Resource/AssetManager/AssetManager.h"
#include "Resource/GpuResourceManager.h"
#include "Resource/Manager/SkeletonManager.h"
#include "Resource/Pool/DepthStencilPool.h"
#include "Resource/Pool/RenderTargetPool.h"
#include "Resource/Texture/TextureManager.h"
#include "Scheduler/FrameDriver.h"
#include "ThirdParty/imgui/imgui.h"
#include "Editors/SceneEditor/EditorViewportToolbar.h"
#include "Editors/SceneEditor/EditorCameraSystem.h"
#include "Editors/SceneEditor/EditorGizmoSystem.h"
#include <algorithm> // std::clamp（相机联动 HZB 模式三档判定 2026-08-12）
#include <cmath>     // std::isfinite（EntBounds 诊断 2026-08-10）
#include <cstring>   // Step3：静态 batch memcpy 上传

#include <DirectXMath.h>
#include <filesystem>
#include <fstream>
#include <vector>

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::World; // 环境/场景管理器已迁入 World
using namespace DX12Engine::Resource;
using namespace DX12Engine::Scheduler;
using namespace EditorUI;
using namespace DX12Engine::ECS;
using namespace EditorUI;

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
    RegisterMeshEditor(&m_sceneEditor, m_context);
    // 渲染链路组件卡（2026-12-04）：角色的预览实体是普通 ECS 实体，属性卡要能摊开 skinned + 材质槽
    RegisterSkinnedEditor();
    RegisterRenderSlotEditor();
    // 物理组件卡（2026-12-03）：碰撞体/刚体可调，改动置 dirty → PhysicsWorld 重建该实体刚体
    RegisterColliderEditor();
    RegisterRigidBodyEditor();
    m_context->Logging->Info("[Editor] Component editors registered");

    // 初始化相机配置（裁剪面、远平面），不设位置，后续由场景加载时恢复
    m_sceneEditor.InitCameraConfig(m_context);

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
            DX12Engine::World::SkyboxManager::GetInstance().SetFallbackCubeSRV(blankTex.GetBlackCubeSRV());
            // 水环境贴图 fallback（黑色 Cubemap，无环境贴图时水面反射为黑）
            DX12Engine::World::WaterManager::GetInstance().SetEnvironmentMap(
                blankTex.GetBlackCubeSRV());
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
        // 2026-12-05 Step 3：此处原有一段 `GetRenderScene()->SetAmbientOcclusionManager()` 回注 ——
        //   RenderScene 已移除，且 AO 管理器本身就是单例（下面 `aoMgr` 即 `GetInstance()`），无需转发。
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
        auto &fogMgr = DX12Engine::World::FogManager::GetInstance();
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
    m_sceneEditor.Initialize(m_context->SceneMgr, m_context);

    // 注册场景构造完成回调 System
    m_sceneEditor.RegisterSceneConstructSystem();

    // 初始化 OutlinerPanel 上下文（用于模板 JSON 路径解析等）
    m_outlinerPanel.InitializeContext(m_context);

    // 传场景管理器引用给 OutlinerPanel
    m_outlinerPanel.SetSceneEditor(&m_sceneEditor);
    // 容器化 P2（2026-12-03）：大纲是容器——Character 文档激活时展示骨骼层级（而非场景实体树）
    m_outlinerPanel.SetDocumentManager(&m_documentManager);

    // 注册 OutlinerPanel 选中回调（统一走 EditorLayout）
    m_outlinerPanel.SetSelectEntityCallback([this](DX12Engine::ECS::Entity entity) {
        if (m_layout)
            m_layout->SetSelectedEntity(entity);
    });
    m_outlinerPanel.SetGetSelectedEntityCallback([this]() -> DX12Engine::ECS::Entity {
        return m_layout ? m_layout->GetSelectedEntity() : DX12Engine::ECS::INVALID_ENTITY;
    });

    // 注册选中状态回调（Tab 切换时 SceneEditor 写入快照用）
    m_sceneEditor.SetGetSelectionCallback([this]() -> uint64_t {
        auto selected = m_layout ? m_layout->GetSelectedEntity() : DX12Engine::ECS::INVALID_ENTITY;
        if (selected == DX12Engine::ECS::INVALID_ENTITY)
            return 0;
        auto *registry = m_sceneEditor.GetRegistry();
        if (!registry)
            return 0;
        auto *nameComp = registry->TryGetComponent<DX12Engine::ECS::NameComponent>(selected);
        return nameComp ? nameComp->persistentId : 0;
    });

    // 注册恢复选中回调（Tab 切换时同步调用，不走事件驱动避免 1 帧延迟）
    m_sceneEditor.SetRestoreSelectionCallback(
        [this](uint64_t persistentId) { m_outlinerPanel.RestoreSelection(persistentId); });

    // 初始化大气环境层（2026-12-03：层负责其内部模块的初始化 —— 雾/天气/水）
    DX12Engine::World::WaterManager::GetInstance().Initialize(m_context->DeviceContext->GetDevice());
    // 岸线渐隐距离（深度空间，>0 时 water.hlsl 采样场景深度做岸线渐隐）
    DX12Engine::World::WaterManager::GetInstance().SetFadeRange(2.0f);
    // 世界 UV 平铺（worldPos.xz * UVTiling——纹理跨块连续；0.01 ≈ 每 100 世界单位一个纹理周期）
    DX12Engine::World::WaterManager::GetInstance().SetUVTiling(0.01f);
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

    // [C5 停用 2026-12-04] 旧离屏预览管理器（PreviewManager）已移除；
    //   缩略图与资产预览的呈现方式按"视口位置化"重新规划（EditorAbstraction.md §四）。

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

    // [C5 停用 2026-12-04] 预览 PBR 渲染器（PreviewPBRRenderer）已移除。

    // ── 初始化场景渲染管线（Opaque + Lighting） ──
    m_opaqueRenderer = std::make_unique<Renderer::OpaqueRenderer>();
    m_opaqueRenderer->SetDeviceContext(m_context->DeviceContext);

    m_opaqueRenderer->SetGeometryResourceManager(m_context->GeometryResourceManager);
    m_opaqueRenderer->SetMaterialManager(m_context->MaterialMgr);
    m_opaqueRenderer->Initialize();
    // 线框诊断模式已关闭（2026-08-09）：此前为错乱捕获临时开启（线框可见=材质问题；
    // 不可见=实体未绘制），现改用 Nsight Graphics 持续抓帧验证。需要时 SetWireframeMode(true) 重开。
    m_opaqueRenderer->SetWireframeMode(false);

    // ── 蒙皮渲染链路（2026-12-03，标准管线接线）──
    //   角色/蒙皮网格与不透明内容在**同一 Opaque 阶段**绘制，不再有专用预览渲染器：
    //   AnimationAdvancer 采样 → Skinning 段 → 本构建器产出 SkinnedRenderItem → SkinnedRenderer 画进 G-buffer。
    m_skinnedRenderer = std::make_unique<Renderer::SkinnedRenderer>();
    m_skinnedRenderer->SetDeviceContext(m_context->DeviceContext);
    m_skinnedRenderer->SetGeometryResourceManager(m_context->GeometryResourceManager);
    m_skinnedRenderer->SetMaterialManager(m_context->MaterialMgr);
    m_skinnedRenderer->Initialize();

    m_skinnedBuilder = std::make_unique<Renderer::SkinnedRenderItemBuilder>(
        m_context->FrameResourceManager, m_context->MaterialMgr, m_context->SkeletonMgr);
    m_skinnedBuilder->SetGeometryManager(m_context->GeometryResourceManager);
    m_context->Logging->Info("[Editor] Skinned renderer + builder initialized (standard pipeline)");
    m_context->Logging->Info("[Editor] OpaqueRenderer initialized (wireframe diagnostic mode OFF)");

    // ── 水渲染器（WaterManager 数据驱动——Sea 实体走水管理器 + 透明路线）──
    m_waterRenderer = std::make_unique<Renderer::WaterRenderer>();
    m_waterRenderer->SetDeviceContext(m_context->DeviceContext);
    m_waterRenderer->SetGeometryResourceManager(m_context->GeometryResourceManager);
    m_waterRenderer->SetMaterialManager(m_context->MaterialMgr);
    m_waterRenderer->Initialize();
    // 环境层已初始化（幂等）：此处只需确认（原 WaterManager::Initialize 已并入层）
    DX12Engine::World::WaterManager::GetInstance().Initialize(m_context->DeviceContext->GetDevice());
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
    m_opaqueBuilder->SetWorldController(m_context->SceneMgr);
    m_context->Logging->Info("[Editor] OpaqueRenderItemBuilder initialized");

    // ── 阴影独立渲染项构建器（2026-12-03 恢复：消费 "opaque" 桶 + castsShadow 过滤）──
    // 产物 = 每几何一条**整索引区间**命令（阴影无材质语义，不按子网格切段）
    //      + 每实体一条实例数据 + 每实例一条 CullData；由 EditorBuildShadow 每帧构建，
    //      EditorFrameAccumFlatten 作为**独立段**追加（段表追加 → 阴影 pass 只消费本段命令）。
    m_shadowBuilder = std::make_unique<Renderer::ShadowRenderItemBuilder>(m_context->FrameResourceManager,
                                                                          m_context->GeometryResourceManager);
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

    // ── 自动曝光（2026-12-02）：参数已由 Bootstrap 从 renderer.json 灌入 AutoExposureManager
    //    （2026-12-05：HDR 相关参数不再经由设备上下文），这里只做资源/PSO 初始化；
    //    关闭时系统不注册、pass 不执行 ──
    {
        auto &ae = DX12Engine::World::AutoExposureManager::GetInstance();
        if (!ae.Initialize(m_context->DeviceContext, m_context->DescriptorHeaps,
                           DX12Engine::Resource::HeapTag::EditorViewport, nullptr)) {
            m_context->Logging->Warn("[Editor] AutoExposureManager 初始化失败（自动曝光不可用，回退纯手动曝光）");
        } else {
            m_context->Logging->Info("[Editor] AutoExposureManager initialized (autoExposure={})",
                                     ae.GetParams().enabled);
        }
    }

    // ── Bloom（2026-12-02）：参数已由 Bootstrap 灌入 BloomManager（泛光是独立效果），
    //    这里只做初始化；关闭时系统不注册、链不生成 ──
    {
        auto &bloom = DX12Engine::World::BloomManager::GetInstance();
        if (!bloom.Initialize(m_context->DeviceContext, m_context->DescriptorHeaps,
                              DX12Engine::Resource::HeapTag::EditorViewport)) {
            m_context->Logging->Warn("[Editor] BloomManager 初始化失败（Bloom 不可用）");
        } else {
            m_context->Logging->Info("[Editor] BloomManager initialized (bloom={})", bloom.GetParams().enabled);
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
    RegisterEditorPhysicsSystem();   // 物理步进（2026-12-03：从 Immediate 回调移到 Update 同步点，修 1 帧有 1 帧无）
    RegisterEditorAnimationSystem(); // AnimationAdvancer（2026-12-03：推进 timePos + 采样 + 上传 Skinning 段）

    // [C5 停用 2026-12-04] 预览球体随 PreviewPBRRenderer 移除；
    //   材质/纹理预览原走 AssetPreview 链路 —— 该链路已于 2026-12-05 整体拆除，待重新规划。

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

    // 初始化文件浏览器（设置 Content 根目录）
    if (m_context->ProjectConfig) {
        m_assetBrowser.SetContentRoot(m_context->ProjectConfig->ContentRoot);
        m_assetManager.SetContentRoot(m_context->ProjectConfig->ContentRoot);
        if (m_context->DeviceContext) {
            m_assetManager.SetDevice(m_context->DeviceContext->GetDevice());
            m_assetManager.SetCommandManager(&m_context->DeviceContext->GetCommandManager());
        }
    }

    // 运行时上下文（C5：预览参数已移除，只留缩略图数组 / Scratch / GameContext）
    m_assetManager.SetRuntimeContext(&m_thumbnailArray, &m_scratchAllocator, m_context);

    // 设置缩略图数组引用
    m_assetManager.SetThumbnailArray(&m_thumbnailArray);

    // 文档模型（容器化 P1，2026-12-03）：Tab = 文档；双击 `.character` → DocumentManager.Open →
    //   后续由 大纲/属性卡 容器按"当前文档"填充内容（P2）。场景文档仍走既有 SceneTab 流程。
    m_documentManager.Initialize(m_context);
    // ── W1（2026-12-04）：默认场景管理器 = Bootstrap 的那个实例 ──
    //   控制器是 CORE 单例，会话/编辑器都直接取它 → 编辑器侧不再单独注入。
    //   （`m_context->SceneMgr` 仍指向该实例，33 处消费者每帧读它）

    // ── #4（2026-12-04）：会话 → 编辑器映射 ──
    //   这是**唯一**按 `SessionKind` 分支的地方（原先散在大纲/属性卡两个容器里共 6 处）。
    //   容器只问 `EditorUI::ResolveEditor(session)`：拿到编辑器就由它注入左右两区内容，
    //   拿不到（返回 nullptr）就画自己的默认内容（实体树 / ECS 组件卡）。
    EditorUI::SetEditorResolver([this](const EditorDocs::EditorSession *session) -> IEditor * {
        if (!session)
            return nullptr;
        if (session->kind == EditorDocs::SessionKind::Text)
            return &m_textEditor;
        // 角色 / 资产预览：骨骼层级（左区）+ 资产卡（右区）已在 #5 迁入 CharacterEditor
        if (session->kind == EditorDocs::SessionKind::CharacterPreview ||
            session->kind == EditorDocs::SessionKind::AssetPreview)
            return &m_characterEditor;
        return nullptr;
    });

    // ── T1（2026-12-04）：Tab 数据源 = 会话表（视口层只读投影）──
    //   三个视口共用这一份，"只叫 tab 而已"；顺序按会话 id 稳定（unordered_map 迭代序不稳定）。
    //   本阶段零行为变化：暂无消费方，T2/T3 才把"活跃 Tab + 切换流程"搬上来。
    EditorUI::SetTabSource([this]() {
        std::vector<EditorTab> tabs;
        tabs.reserve(m_documentManager.GetAll().size());
        for (const auto &entry : m_documentManager.GetAll()) {
            EditorTab tab;
            tab.sessionId = entry.first;
            tab.displayName = entry.second.displayName;
            tab.kind = entry.second.kind;
            tab.dirty = entry.second.dirty;
            tabs.push_back(std::move(tab));
        }
        std::sort(tabs.begin(), tabs.end(),
                  [](const EditorTab &a, const EditorTab &b) { return a.sessionId < b.sessionId; });
        return tabs;
    });

    // ── T3（2026-12-04）：切换发起权归视口层 ──
    //   视口只发"要激活哪个会话"的请求，由这里按会话类型分发：
    //     场景 → `SceneEditor::ActivateSceneSession`（换 World 绑定 + 恢复环境/相机）
    //     其它 → 会话宿主 `Activate`（角色/资产预览/文本）
    EditorUI::SetSessionActivator([this](uint64_t sessionId) {
        const EditorDocs::EditorSession *session = m_documentManager.Find(sessionId);
        if (!session)
            return;
        if (session->kind == EditorDocs::SessionKind::Scene)
            m_sceneEditor.ActivateSceneSession(sessionId);
        else
            m_documentManager.Activate(sessionId);
    });
    // 注：实体级场景标签已退役（2026-12-05）—— 每会话一个 World，
    //     不再向会话层注入"活跃场景 ID"供实体过滤使用。
    // 注：`SetWorldBuilder` 注入已随资产预览链路拆除（2026-12-05）—— 该成员仅预览装配判断使用。
    // 相机聚焦（world 最低处理要求）：打开文档生成预览实体后，把主相机 Frame 到内容
    m_documentManager.SetOnPreviewSpawned([this](uint64_t handle) {
        // [2026-12-06 频闪修复] **只有预览类会话**才把相机 Frame 到内容。
        //   场景会话复用了同一条回报（`SessionRegistry::OnEntitiesBuilt`），若也聚焦 →
        //   相机被逐个实体拽走（实测 8 实体场景连发 3 次 FocusOnEntity，target/dist 完全不同），
        //   视口表现为频闪。场景相机的权威来源是会话快照（`RestoreSnapshotCamera`），不是单个实体。
        const auto *active = m_documentManager.GetActive();
        const bool previewDoc = active && (active->kind == EditorDocs::SessionKind::CharacterPreview ||
                                          active->kind == EditorDocs::SessionKind::AssetPreview);
        if (!previewDoc) {
            if (m_context && m_context->Logging)
                m_context->Logging->Info("[Document] 非预览会话 → 跳过自动聚焦（避免逐实体拉扯相机）: handle={}",
                                         handle);
            return;
        }
        if (m_cameraSystem)
            m_cameraSystem->FocusOnEntity(static_cast<DX12Engine::ECS::Entity>(handle));
    });
    // 默认环境隔离（2026-12-03）：打开资产文档时补默认 ambient，避免"没有天空盒和基本环境"导致黑屏/不稳定
    //   同时做**上下文化后处理**：资产预览临时关雾（水已在 Transparent 相位，Preview/Idle 掩码天然排除）；
    //   回到场景文档时恢复原来的雾设置（非破坏性）。
    m_documentManager.SetOnDocumentActivated([this](const EditorDocs::EditorSession *doc) {
        // ── W1（2026-12-04 用户方案）：会话激活 = 切换 SceneManager 引用 ──
        //   每个会话拥有自己的 World + SceneManager（会话创建时实例化）；
        //   这里把"全局 SceneMgr 指针"与"场景编辑器持有的引用"一起换到活跃会话的那个，
        //   于是所有 `m_context->SceneMgr->GetRegistry()` 消费者自动跟随，无需逐点改动。
        //   `SetSceneManager` 内部会重置跨 World 的 entity 键派生缓存并置脏。
        // ── 2026-12-06 会话结构定案：控制器是 CORE 单例，"切会话"= 把该会话的 World + 环境压给单例 ──
        auto &ctl = DX12Engine::World::WorldController::GetInstance();
        if (doc && doc->world) {
            ctl.SetWorld(doc->world.get(), doc->environment); // 数据驱动：环境跟着会话走
        } else {
            ctl.SetWorld(nullptr, DX12Engine::World::MakeDefaultEnvironment());
        }
        m_context->SceneMgr = &ctl;
        m_sceneEditor.SetSceneManager(&ctl);
        // 场景侧记账同步（2026-12-06）：宿主可能**不经过** `ActivateSceneSession` 直接激活
        //   （"当前无活跃会话 → 自动激活"），而 `ActiveSceneIndex()` 只认 `m_activeSessionId`；
        //   不同步 → `ApplyTabState(ActiveSceneIndex())` 早退 → 会话环境/天空盒不下发。
        m_sceneEditor.SyncActiveSessionFromHost(doc ? doc->id : 0);

        const bool assetDoc = (doc && doc->kind == EditorDocs::SessionKind::CharacterPreview);
        auto &fog = DX12Engine::World::FogManager::GetInstance();
        if (assetDoc) {
            if (!m_fogDisabledForPreview) {
                m_savedFogEnabled = fog.GetParams().enabled;
                m_fogDisabledForPreview = true;
            }
            fog.GetMutableParams().enabled = false;
        } else if (m_fogDisabledForPreview) {
            fog.GetMutableParams().enabled = m_savedFogEnabled;
            m_fogDisabledForPreview = false;
        }
    });
    m_assetManager.SetOnOpenDocument([this](const std::string &path) { m_documentManager.Open(path); });
    // 容器化（2026-12-03）：Viewport 是容器 —— 有资产文档时即使没有场景 Tab 也要出画面
    m_sceneEditor.SetDocumentManager(&m_documentManager);
    // [2026-12-05 统一入口] 场景会话 id / desc 记账不再经 AssetBrowser 注入：
    //   场景文件的 parse/build 已注册在 `SceneEditor`，会话归属由 `SessionRegistry` 路径索引给出。
    // 会话级构建回报（S2c）：角色 / 资产预览的实体由 **CharacterEditor** 落地后交回会话层
    //   （此前这段挂在 SceneEditor 的 ownerDocumentId 分支上，属概念偏离）。
    m_characterEditor.Initialize(m_context);
    m_characterEditor.SetDocumentManager(&m_documentManager); // #5：资产卡切换剪辑
    m_characterEditor.SetOnEntitiesBuilt(
        [this](uint64_t ownerSessionId, const std::vector<DX12Engine::ECS::Entity> &entities) {
            // 会话层不依赖 ECS 类型：转成 uint64 句柄再回报
            std::vector<uint64_t> handles;
            handles.reserve(entities.size());
            for (auto e : entities)
                handles.push_back(static_cast<uint64_t>(e));
            m_documentManager.OnEntitiesBuilt(ownerSessionId, handles);
        });
    // 2026-12-05（用户定案「谁请求谁处理」）：角色的三段全部归 CharacterEditor 自己 ——
    //   ① `.character` 的 parse/build handler 注册进打开服务（不再经会话门面）
    //   ② 构造完成事件由 `EditorCharacterConstructSystem` 自己订阅（不再经 SceneEditor 的 sink）
    //   ③ 装配实现直接写在 `CharacterEditor::Construct`（消费者处），回报仍走上面的 `SetOnEntitiesBuilt`
    m_characterEditor.RegisterDocumentHandlers(m_documentManager.OpenService());
    m_characterEditor.RegisterConstructSystem();
    // 场景文件同样走统一入口（R9）：`.scene` / `.json` 的 parse/build 注册在 SceneEditor。
    m_sceneEditor.RegisterDocumentHandlers(m_documentManager.OpenService());

    // 资产预览（genType=2）：链路已整体拆除（2026-12-05）—— 编排器 / handler / sink / 装配入口一并删除。
    //   预览涉及原子资产描述与专用装配器，待重新规划后再接入。

    // W1：会话 → 自己的 SceneManager（异步构建期间切会话也不会把实体建到别人的 World 里）
    m_characterEditor.SetSceneManagerResolver([this](uint64_t ownerSessionId) -> DX12Engine::World::WorldController * {
        const EditorDocs::EditorSession *session = m_documentManager.Find(ownerSessionId);
        if (!session || !session->world)
            return nullptr;
        // 异步构建可能跨会话完成：把单例临时绑到**归属会话**的 World + 环境，再交给装配
        auto &ctl = DX12Engine::World::WorldController::GetInstance();
        ctl.SetWorld(session->world.get(), session->environment);
        if (m_context)
            m_context->SceneMgr = &ctl;
        return &ctl;
    });

    // [2026-12-06 定案] **不再创建默认场景**：加载什么文件就是什么内容。
    //   此前这里无条件 `LoadDefaultSceneDescription(GetDefaultSceneDescription())`，
    //   会造一个 `EditorDefault` 空场景（产物 ownerSession=0）+ 一次无效事件
    //   （`环境产物无归属会话 → 丢弃` / `No matching tab for scene='EditorDefault'`）。
    //   现在启动后无会话 → `FrameDriver` 全局管线开关为 false → 各渲染系统在 Acquire 前早退，
    //   视口显示"打开文件"占位；打开任意文件即该文件内容（会话 + 自动激活见 DocumentOpenService）。

    // 加载磁盘缓存的缩略图
    m_assetManager.LoadThumbnailPack(m_context->DeviceContext);

    // 设置资产浏览器布局代理（预览 ID 同步、面板显示等）
    // 容器化 P2（2026-12-03）：属性卡是容器 —— Character 文档激活时展示资产卡（骨骼/剪辑/播放/材质槽）
    //   [C5 2026-12-04] 原 SetLayoutProxy 的预览 ID / 预览面板回调随旧预览体系移除，只剩这两项注入。
    m_layout->SetDocumentManager(&m_documentManager);
    m_layout->SetBoneSelectionProvider([this]() { return m_characterEditor.GetSelectedBoneIndex(); });

    // [2026-12-05 统一入口] 原 `SetSceneSwitcher` 注入已删除：场景打开不再经 AssetBrowser，
    //   改为 `.scene`/`.json` 的 handler → `SceneEditor::BuildSceneDocument`（本编辑器内部处理 Tab/快照）。

    // 注册面板到 Layout
    m_layout->RegisterPanel(&m_assetManager);
    // 文件管理器（Content Browser）暂不注册（2026-12-03 用户定案）：与 Asset Manager 职责同质化，
    //   只保留 Asset Manager 作为唯一资源浏览入口。代码与 Dock 枚举保留，需要时把下面这行放开即可。
    // m_layout->RegisterPanel(&m_assetBrowser);
    m_layout->RegisterPanel(&m_consolePanel);
    m_layout->RegisterPanel(&m_outlinerPanel);
    // 渲染参数面板（2026-12-02）：注入 DeviceContext 后注册；参数改动即时生效
    m_environmentPanel.SetDeviceContext(m_context->DeviceContext);
    m_environmentPanel.SetGameContext(m_context); // 2026-12-05 Step 1：面板编辑同步回 SceneEnvironment 数据块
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
            if (auto wc = m_sceneEditor.GetWorldConfig(); wc && wc->worldSize > 0.0f) {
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
    m_cameraSystem->SetSceneEditor(m_sceneEditor.GetSceneManager());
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
            if (m_toolbar && m_sceneEditor.HasSceneTabs()) {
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
            if (m_gizmoSystem && m_sceneEditor.HasSceneTabs()) {
                m_gizmoSystem->DrawGizmo(viewportMin, viewportMax);
                m_gizmoSystem->DrawViewCube(viewportMin, viewportMax);
            }
        });
    }

    // 注册相机更新回调（Immediate 路径）
    if (m_context->FrameDriver) {
        m_context->FrameDriver->RegisterImmediateCallback(
            [this]() {
                // 全局管线开关（2026-12-03 定案，替代"逐相位门控"）：
                //   有文档 → 整条渲染管线照常运行；没有文档 → 整条不运行（各系统按开关提前 return）。
                //   禁止按相位逐段关闸：只跑部分 PASS 会让资源状态与命令分配器生命周期不一致
                //   （实测 #541 → #921 → 设备移除 → #907 噪声）。
                // 文档打开在帧首同步点消费（2026-12-03 修设备移除）：
                //   双击来自 ImGui（UI 相位），当场解析/建材质/建实体/建 GPU 资源会与在飞命令列表冲突
                //   → 实测同一帧 HZB/Bloom/TAA 建链 + RegisterMaterial + 创建实体 → SkinnedDraw → 设备移除。
                m_documentManager.ProcessPendingOpens();

                if (m_context->FrameDriver) {
                    const EditorDocs::EditorSession *activeDoc = m_documentManager.GetActive();
                    const bool hasContent = m_sceneEditor.HasSceneTabs() || activeDoc != nullptr;
                    m_context->FrameDriver->SetRenderPipelineActive(hasContent);
                    // 上下文仍用于"剔除/阴影能力"画像：资产文档预览 = 无剔除无阴影，其余全开
                    m_context->FrameDriver->SetRenderContext(activeDoc && activeDoc->kind ==
                                                                              EditorDocs::SessionKind::CharacterPreview
                                                                 ? DX12Engine::Scheduler::RenderContext::Preview
                                                                 : DX12Engine::Scheduler::RenderContext::EditorScene);
                    // 相机标准切换（2026-12-04）：预览 = 轨道相机（围绕目标点 distance+yaw/pitch），
                    //   场景 = 自由视角（WASD+Look）。输入仍走现有 InputSystem action。
                    if (m_cameraSystem)
                        m_cameraSystem->SetOrbitMode(activeDoc &&
                                                     activeDoc->kind == EditorDocs::SessionKind::CharacterPreview);
                    // 实体级场景标签已退役（2026-12-05）：每会话一个 World，无需再对齐 sceneId
                }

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

                // 2026-12-05 Step 3：RenderScene 移除 → 光源管理器改直取单例（见下方 lightMgr）

                // 物理已移到 `EditorPhysicsStep`（TaskPhase::Update，见 EditorPhysicsSystem.cpp，2026-12-03）。
                //   原因：在 Immediate 回调里写 ECS 会比其它动态系统早一个阶段，
                //   渲染/剔除数据与 Transform 的"年龄"出现奇偶差异 → RenderDoc 表现为 1 帧有 1 帧无。

                // 从 ECS 收集光源数据并填充到 LightManager（按 sceneId 过滤）
                auto *registry = m_context->SceneMgr->GetRegistry();
                if (registry) {
                    auto *lightMgr = &DX12Engine::World::LightManager::GetInstance();
                    if (lightMgr) {
                        lightMgr->ResetLightData();

                        auto view = registry->view<ECS::LightComponent, ECS::TransformComponent>();
                        for (auto entity : view) {
                            // 每会话一个 World：本 Registry 的灯都属于当前会话，无需再按场景标签过滤
                            const auto &lc = view.get<ECS::LightComponent>(entity);
                            const auto &tc = view.get<ECS::TransformComponent>(entity);

                            DX12Engine::World::Light light = {};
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
                        //   场景描述只在场景加载时由 SceneTaskOrchestrator 注入一次。
                        //   （此前这里每帧回灌 → 面板/运行时改的环境光会被立即覆盖。）

                        uint64_t completedFence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                        lightMgr->UpdateAndUpload(m_context->GetNextFence(), completedFence, camera);
                    }
                }

                DX12Engine::World::WaterManager::GetInstance().CollectFromECS(registry);
                DX12Engine::World::WaterManager::GetInstance().UpdateAndUpload(
                    m_context->GetNextFence(), m_context->GetCompletedFence());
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

    // 注册 Tab 栏渲染实现（在视口窗口顶部、内容区域之前渲染）
    // [T4] 实现已搬到**视口层**（`Viewports/ViewportTabBar`）：容器只负责调 `EditorUI::DrawTabBar`；
    //   这里把"视口不该知道的场景语义"以回调注入（脏/关闭/是否加载），视口只发请求。
    EditorUI::ViewportTabBar::Get().SetHost({
        /*activeSessionId*/ [this]() -> uint64_t {
            const EditorDocs::EditorSession *doc = m_documentManager.GetActive();
            return doc ? doc->id : 0;
        },
        /*isSceneLoading*/ [this](uint64_t sessionId) { return m_sceneEditor.IsSceneLoadingEmpty(sessionId); },
        /*requestClose*/ [this](uint64_t sessionId) { return m_sceneEditor.RequestTabClose(sessionId); },
        /*isClosePending*/ [this]() { return m_sceneEditor.IsClosePending(); },
    });
    EditorUI::SetTabBarRenderer(
        [](ImTextureID srv, ImVec2 *outImageMin, ImVec2 *outImageMax) {
            EditorUI::ViewportTabBar::Get().Draw(srv, outImageMin, outImageMax);
        });

    // [2026-12-05 统一入口] 原 `SetOnLoadSceneCallback` → `AssetBrowser::LoadSceneFromFile` 的接线已删除：
    //   Tab 切换只重绑会话自己的 World（`ApplyTabState`），不再重新解析/装载场景文件。

    // 注册退出确认弹窗绘制回调
    m_layout->RegisterDrawCallback([this]() { DrawExitConfirmPopup(); });
    // 打开失败提示（延迟激活：加载失败 → 会话已销毁，只通知一次）
    m_layout->RegisterDrawCallback([this]() { DrawOpenFailedPopup(); });

    // 注册 Tab 保存确认弹窗绘制回调（独立于 TabBar 上下文，避免弹窗不渲染）
    m_layout->RegisterDrawCallback([this]() { m_sceneEditor.DrawSaveConfirmPopup(); });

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

// [C5 停用 2026-12-04] 缩略图**生成**曾依赖旧预览体系（PreviewManager 把预览渲染进
//   ThumbnailArray 的 slice，再回读写 DDS 缓存），随 PreviewManager / PreviewPBRRenderer
//   一并移除，旧实现已删除。当前缩略图只剩"读已缓存 DDS + 图标兜底"；
//   重新规划的落点见 Docs/architecture/editor/EditorAbstraction.md §四（用 Scene3DViewport 单例渲染到 slice）。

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
        // [T3 清理] 原来这里每帧调 `SceneEditor::ProcessPendingTabSwitch()` 排空"待切换会话"；
        //   切换已改为视口层直接调 `EditorUI::ActivateSession`，该排队层已无写入者，调用一并删除。

        // 4. 同步选中实体到 Layout（通过 Layout 的统一选中入口）
        if (m_layout) {
            auto sel = m_layout->GetSelectedEntity();
            (void)sel; // 确保选中状态已从快照恢复，此处只需保留引用
        }

        // 4. [C5 停用 2026-12-04] 缩略图缓存随旧预览体系移除，待按视口位置化重新规划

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
            bool hasUnsaved = (m_sceneEditor.ComputeSceneHash() != m_sceneEditor.GetSceneHash());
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
            // [T2c] Tab 就是会话：路径与名字直接读活跃场景会话，不再投影 SceneTab 列表。
            std::filesystem::path savePath = m_sceneEditor.GetActiveScenePath();
            if (savePath.empty()) {
                savePath = std::filesystem::path(m_context->GetProjectConfig().Root) / "Content" /
                           (m_sceneEditor.GetActiveSceneName() + ".scene.json");
            }
            m_sceneEditor.SaveSceneAs(savePath);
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

// ========================================================================
// 打开失败提示（2026-12-05 延迟激活）
//   会话加载失败时 `SessionRegistry::NotifySessionFailed` 记一条提示，这里取走并弹窗一次：
//   失败会话的数据已被销毁（Tab 一并消失），视口仍停留在原来的会话上。
// ========================================================================
void Editor::DrawOpenFailedPopup() {
    // 轮询失败提示（取一次即清）：只有新的失败才重新开弹窗，避免每帧 OpenPopup 覆盖
    uint64_t failedId = 0;
    std::string failedName;
    if (m_documentManager.ConsumeFailedOpenNotice(failedId, failedName)) {
        m_failedOpenName = failedName;
        m_pendingOpenFailedPopup = true;
    }
    if (!m_pendingOpenFailedPopup)
        return;

    ImGui::OpenPopup("OpenFailedPopup");
    if (ImGui::BeginPopupModal("OpenFailedPopup", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(EditorStrings::Get("open_failed_title", "Open failed"));
        ImGui::Separator();
        ImGui::TextUnformatted(m_failedOpenName.c_str());
        ImGui::TextUnformatted(
            EditorStrings::Get("open_failed_hint", "Loading failed — its tab has been closed."));
        ImGui::Spacing();
        if (ImGui::Button(EditorStrings::Get("ok", "OK"), ImVec2(120, 0))) {
            m_pendingOpenFailedPopup = false;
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

    // 关闭缩略图与 Scratch（[C5] 预览管理器已移除）
    m_thumbnailArray.Shutdown();
    m_scratchAllocator.Shutdown();

    // 关闭全局单例
    GridManager::GetInstance().Shutdown();

    // 保存当前场景的快照到磁盘
    m_sceneEditor.CaptureCurrentViewState();

    m_isInitialized = false;
    m_context->Logging->Info("[Editor] Editor shutdown complete");
}
