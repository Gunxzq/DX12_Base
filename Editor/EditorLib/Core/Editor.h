#pragma once

#include "Boot/GameContext.h"
#include "ECS/Core/Registry.h"
#include "Panels/AnimationViewportPanel.h"
#include "Panels/AssetBrowser.h"
#include "Panels/ConsolePanel.h"
#include "Panels/FileBrowser.h"
#include "Panels/OutlinerPanel.h"
#include "Panels/RenderSettingsPanel.h"
#include "Preview/PreviewCacheManager.h"
#include "Preview/PreviewManager.h"
#include "Preview/PreviewPBRRenderer.h"
#include "Preview/ThumbnailArray.h"
#include "Renderer/CullingLayer/CulledSet.h"
// #include "Renderer/CullingLayer/CullingDataStore.h" // CullData（2026-08-15 FrameSyncAccumFlatten system 产出 →
// FrameSync 回调消费）
#include "Renderer/FrameResources/FrameScratchAllocator.h"
#include "Renderer/Pipeline/LightingRenderer.h"
#include "Renderer/Pipeline/OpaqueRenderer.h"
#include "Renderer/Pipeline/ShadowRenderer.h" // 阴影渲染器（2026-08-13 GPU 驱动间接绘制——EditorShadowRenderSystem 复用实体桶数据）
#include "Renderer/Pipeline/WaterRenderer.h"
#include "Renderer/Pipeline/RainRenderer.h" // 雨丝（T1：实例化 + 程序化轮廓，RenderPhase::Transparent）
#include "Renderer/PipelineLayer/RenderSlotCache.h"
#include "Renderer/RenderItemBuilder/OpaqueRenderItemBuilder.h"
// 2026-08-18 阴影渲染暂时不做（用户指示）：ShadowRenderItemBuilder.h 已不存在（无桶迁移），
// 相关 include/成员/调用全部注释——EditorShadowRenderSystem 停用，阴影图不生成（gHasShadow=0）。
#include "Renderer/RenderItemBuilder/ShadowRenderItemBuilder.h" // 阴影独立渲染项构建器（2026-12-03 恢复：整几何命令 + 独立段）
#include "Renderer/Pipeline/BillboardRenderer.h"                   // 公告牌渲染器（VS 展开）
#include "Renderer/Pipeline/TonemapRenderer.h"                     // HDR → LDR 色调映射（RenderPhase::LdrProcess）
#include "Renderer/RenderItemBuilder/BillboardRenderItemBuilder.h" // 公告牌（桶模式，shaderType=Billboard）
#include "Renderer/RenderItemBuilder/TRenderQueue.h"
#include "Renderer/RenderItemBuilder/WaterRenderItemBuilder.h"
#include "Scene/EditorSceneManager.h"
#include <array>
#include <memory>
#include <wrl/client.h>

// 前向声明
class EditorLayout;
class EditorViewport;
// class EditorViewportInput; // [已注释] 旧输入系统，已替换为 EditorCameraSystem
class EditorCameraSystem;
class EditorGizmoSystem;
class EditorViewportToolbar;

namespace DX12Engine::Renderer {
class D3D12DeviceContext;
class FrameScratchAllocator;
class PreviewManager;
} // namespace DX12Engine::Renderer

// ========================================================================
// Editor - 编辑器主逻辑层，负责运行主循环和组合编辑器模块
//
// 面板持有关系：
//   - Editor 直接持有所有面板（值成员）
//   - 在 Initialize() 中通过 m_layout->RegisterPanel() 注册
//   - 不再通过 EditorLayout 转发依赖
// ========================================================================

class Editor {
public:
    explicit Editor(DX12Engine::Boot::GameContext *context);
    ~Editor();

    Editor(const Editor &) = delete;
    Editor &operator=(const Editor &) = delete;
    Editor(Editor &&) = delete;
    Editor &operator=(Editor &&) = delete;

    bool Initialize();
    int Run();
    void Shutdown();

    bool IsRunning() const { return m_isRunning; }

private:
    // ── System 注册（2026-08-19 拆分：实现从 Editor.cpp 迁出到 Core/Systems/ 各独立文件）──
    void RegisterEditorCoreSystems();         // 窗口/全屏/清理/相机更新/预览/动画视口（EditorEngineSystems.cpp）
    void RegisterEditorOctreeCullingSystem(); // 八叉树粗筛（EditorOctreeCullingSystem.cpp）
    void
    RegisterEditorBuilderSystems(); // 构建器：BuilderUpload/BuildOpaque/BuildWater（EditorRenderBuilderSystems.cpp）
    void RegisterEditorFrameSync(); // FrameAccumFlatten + FrameSync 上传回调（EditorRenderBuilderSystems.cpp）
    void RegisterEditorCullingSystem();       // L2b 实例剔除 Dispatch（EditorRenderCullingSystem.cpp）
    void RegisterEditorPostProcessSystems();  // HZB/SSAO/SSR 后处理（EditorRenderPostProcessSystems.cpp）
    void RegisterEditorPipelineSystems();     // Opaque/Lighting/Water 主渲染管线（EditorRenderPipelineSystems.cpp）
    void RegisterEditorWireframeSystem();     // 调试线框叠加 System（PostProcess 阶段，Skybox
                                              // 之后，最上层；EditorWireframeSystem.cpp）
    void FinalizePreviewMesh();               // 轮询等待 GPU 就绪
    void CachePreviewThumbnail(PreviewId id); // 缓存预览结果到缩略图
    void DrawExitConfirmPopup();              // 退出确认弹窗（注册为 EditorLayout 绘制回调）

private:
    DX12Engine::Boot::GameContext *m_context;
    std::unique_ptr<EditorLayout> m_layout;
    std::unique_ptr<EditorViewport> m_viewport;
    // 视口输入已由 EditorCameraSystem 接管（旧 EditorViewportInput 已删除）
    std::unique_ptr<EditorCameraSystem> m_cameraSystem;
    std::unique_ptr<EditorGizmoSystem> m_gizmoSystem;
    std::unique_ptr<EditorViewportToolbar> m_toolbar;

    // ── 面板（Editor 直接持有，注册到 EditorLayout） ──
    EditorAssetManager m_assetManager;          // 资产管理器
    EditorFileManager m_assetBrowser;           // 文件浏览器
    ConsolePanel m_consolePanel;                // 控制台
    OutlinerPanel m_outlinerPanel;              // 场景大纲
    AnimationViewportPanel m_animViewportPanel; // 动画视口（资产级预览）
    RenderSettingsPanel m_renderSettingsPanel;  // 渲染参数面板（HDR/曝光/Bloom/TAA/SSR 实时调）

    // 资产预览系统
    PreviewManager m_previewManager;
    PreviewCacheManager m_previewCache;
    DX12Engine::Renderer::FrameScratchAllocator m_scratchAllocator;
    ThumbnailArray m_thumbnailArray;

    // 预览 PBR 渲染器
    PreviewPBRRenderer m_previewRenderer;

    // ── 场景管理器（组合包装 Bootstrap 的 SceneManager） ──
    EditorSceneManager m_editorSceneMgr;

    // ── 场景渲染管线 ──
    std::unique_ptr<DX12Engine::Renderer::OpaqueRenderer> m_opaqueRenderer;
    std::unique_ptr<DX12Engine::Renderer::LightingRenderer> m_lightingRenderer;
    std::unique_ptr<DX12Engine::Renderer::OpaqueRenderItemBuilder> m_opaqueBuilder;
    std::unique_ptr<DX12Engine::Renderer::WaterRenderer> m_waterRenderer;
    // 雨丝渲染器（2026-12-03，T1）：实例化 + 程序化轮廓（无纹理资产）、GPU 回绕、soft particle、
    //   参与解析雾；相位 = RenderPhase::Transparent（**水之后**，避免雨被水面覆盖）
    std::unique_ptr<DX12Engine::Renderer::RainRenderer> m_rainRenderer;
    std::unique_ptr<DX12Engine::Renderer::WaterRenderItemBuilder> m_waterBuilder;
    // 公告牌（环境装饰：VS 展开实例四边形，直接绘制；RenderPhase::Billboard）
    std::unique_ptr<DX12Engine::Renderer::BillboardRenderer> m_billboardRenderer;
    std::unique_ptr<DX12Engine::Renderer::BillboardRenderItemBuilder> m_billboardBuilder;
    std::unique_ptr<DX12Engine::Renderer::TonemapRenderer> m_tonemapRenderer;
    std::unique_ptr<DX12Engine::Renderer::ShadowRenderer>
        m_shadowRenderer; // 阴影渲染（2026-08-13 GPU 驱动间接绘制）
    // 阴影独立渲染项构建器（2026-12-03 恢复）：每几何一条整索引区间命令 + 每实体一条实例，
    // 作为独立段追加进 CullData/命令缓冲（不再复吃不透明构建器的材质子网格切段）
    std::unique_ptr<DX12Engine::Renderer::ShadowRenderItemBuilder> m_shadowBuilder;

    DX12Engine::Renderer::TRenderQueue<DX12Engine::Renderer::OpaqueRenderItem> m_opaqueQueue;
    DX12Engine::Renderer::TRenderQueue<DX12Engine::Renderer::WaterRenderItem> m_waterQueue;
    DX12Engine::Renderer::TRenderQueue<DX12Engine::Renderer::BillboardRenderItem> m_billboardQueue;

    std::vector<DX12Engine::CullingLayer::CullData> m_frameCullData; // 合并后剔除输入（CS gCullData）

    std::vector<DX12Engine::Renderer::OpaqueIndirectCommand> m_frameDrawCommands;

    // 2026-08-18 段区定位：culldata 段表 / 批次段表前缀和（每段起始偏移；单段退化 [0]=本段长度）
    std::vector<uint32_t> m_frameCullSegTable;
    std::vector<uint32_t> m_frameBatchSegTable;
    uint32_t m_segmentCount = 0; // 段数（>1 时 CS 经段表定位；<=1 单段退化）
    // 阴影构建器段在段表中的序号（0xFFFFFFFF = 本帧无阴影段）——阴影 pass 据此取
    // [m_frameBatchSegTable[idx-1], m_frameBatchSegTable[idx]) 的命令区间做 ExecuteIndirect
    uint32_t m_shadowSegmentIndex = 0xFFFFFFFFu;

    DX12Engine::Renderer::CulledSet m_octreeCandidates; // 精确剔除后的可见集（Raycaster/拾取用）
    DX12Engine::Renderer::CulledSet m_octreeCoarse;     // 八叉树粗筛候选集（§4.1d：分发到桶，Builder 再精筛）

    bool m_cameraMoved = false; // 相机是否移动（OctreeCulling 检测，并行 system 读——静止跳过查询）

    bool m_isRunning = false;
    bool m_isInitialized = false;
    bool m_pendingExit = false; // 退出确认（脏 Tab 时暂停关闭流程）
};