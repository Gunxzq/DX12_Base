#pragma once

#include "Boot/GameContext.h"
#include "Document/EditorDocumentManager.h" // 文档模型（容器化 P1：Tab=文档，2026-12-03）
#include "ECS/Core/Registry.h"
#include "Panels/AssetBrowser.h"
#include "Panels/ConsolePanel.h"
#include "Panels/EnvironmentPanel.h"
#include "Panels/FileBrowser.h"
#include "Panels/OutlinerPanel.h"
#include "Preview/PreviewCacheManager.h"
#include "Preview/ThumbnailArray.h"
#include "Renderer/World/Runtime/CullingLayer/CulledSet.h"
// #include "Renderer/World/Runtime/CullingLayer/CullingDataStore.h" // CullData（2026-08-15 FrameSyncAccumFlatten system 产出 →
// FrameSync 回调消费）
#include "Editors/CharacterEditor/CharacterEditor.h" // S2c：角色/资产预览的会话级构建落地
#include "Editors/SceneEditor/SceneEditor.h"
#include "Editors/TextEditor/TextEditor.h" // #4：IEditor 首个实现（文本会话两区内容）
#include "Renderer/FrameResources/FrameScratchAllocator.h"
#include "Renderer/Pipeline/BillboardRenderer.h" // 公告牌渲染器（VS 展开）
#include "Renderer/Pipeline/LightingRenderer.h"
#include "Renderer/Pipeline/OpaqueRenderer.h"
#include "Renderer/Pipeline/RainRenderer.h" // 雨丝（T1：实例化 + 程序化轮廓，RenderPhase::Transparent）
#include "Renderer/Pipeline/ShadowRenderer.h" // 阴影渲染器（间接绘制：Editor 走 ShadowPipeline::Indirect + ExecuteIndirect）
#include "Renderer/Pipeline/SkinnedRenderer.h" // 蒙皮 GBuffer 渲染器（标准管线，2026-12-03）
#include "Renderer/Pipeline/TonemapRenderer.h" // HDR → LDR 色调映射（RenderPhase::LdrProcess）
#include "Renderer/Pipeline/WaterRenderer.h"
#include "Renderer/PipelineLayer/RenderSlotCache.h"
#include "Renderer/RenderItemBuilder/BillboardRenderItemBuilder.h" // 公告牌（桶模式，shaderType=Billboard）
#include "Renderer/RenderItemBuilder/OpaqueRenderItemBuilder.h"
#include "Renderer/RenderItemBuilder/ShadowRenderItemBuilder.h"  // 阴影独立渲染项构建器（整几何命令 + 独立段）
#include "Renderer/RenderItemBuilder/SkinnedRenderItemBuilder.h" // 蒙皮渲染项构建器（标准管线接线，2026-12-03）
#include "Renderer/RenderItemBuilder/TRenderQueue.h"
#include "Renderer/RenderItemBuilder/WaterRenderItemBuilder.h"
// [2026-12-05 清理] `Scene/SceneTaskOrchestrator.h` 不再需要：文档侧 World Builder 成员已移除，
//   场景加载走 `SceneEditor` 自己持有的 `m_sceneOrchestrator`（见 FileOpenAndSessionRouting.md R9）。
#include <array>
#include <memory>
#include <wrl/client.h>

// 前向声明
namespace EditorUI {
class EditorLayout;
class EditorViewport;
} // namespace EditorUI
// class EditorViewportInput; // [已注释] 旧输入系统，已替换为 EditorCameraSystem
class EditorCameraSystem;
class EditorGizmoSystem;
class EditorViewportToolbar;

namespace DX12Engine::Renderer {
class D3D12DeviceContext;
class FrameScratchAllocator;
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
    void RegisterEditorCullingSystem();      // L2b 实例剔除 Dispatch（EditorRenderCullingSystem.cpp）
    void RegisterEditorPostProcessSystems(); // HZB/SSAO/SSR 后处理（EditorRenderPostProcessSystems.cpp）
    void RegisterEditorPipelineSystems();    // Opaque/Lighting/Water 主渲染管线（EditorRenderPipelineSystems.cpp）
    void RegisterEditorPhysicsSystem();      // 物理步进（Update 同步点；EditorPhysicsSystem.cpp，2026-12-03）
    void RegisterEditorAnimationSystem();    // AnimationAdvancer
                                             // 骨骼动画推进（LateUpdate；EditorAnimationSystem.cpp，2026-12-03）

    void RegisterEditorWireframeSystem(); // 调试线框叠加 System（PostProcess 阶段，Skybox
                                          // 之后，最上层；EditorWireframeSystem.cpp）
    void FinalizePreviewMesh();           // 轮询等待 GPU 就绪
    // [C5 停用 2026-12-04] void CachePreviewThumbnail(PreviewId id);
    //   缩略图生成依赖旧预览体系（PreviewManager 渲染进 ThumbnailArray slice），随其一并移除；
    //   重新规划见 Docs/architecture/editor/EditorAbstraction.md §四/§六。
    void DrawExitConfirmPopup(); // 退出确认弹窗（注册为 EditorLayout 绘制回调）
    void DrawOpenFailedPopup();  // 打开失败提示（注册为 EditorLayout 绘制回调；2026-12-05 延迟激活）

private:
    DX12Engine::Boot::GameContext *m_context;
    std::unique_ptr<EditorUI::EditorLayout> m_layout;
    std::unique_ptr<EditorUI::EditorViewport> m_viewport;
    // 视口输入已由 EditorCameraSystem 接管（旧 EditorViewportInput 已删除）
    std::unique_ptr<EditorCameraSystem> m_cameraSystem;
    std::unique_ptr<EditorGizmoSystem> m_gizmoSystem;
    std::unique_ptr<EditorViewportToolbar> m_toolbar;

    // ── 面板（Editor 直接持有，注册到 EditorLayout） ──
    EditorAssetManager m_assetManager;                     // 资产管理器（唯一资源浏览入口，2026-12-03 定案）
    EditorDocs::EditorDocumentManager m_documentManager;   // 文档模型（容器化 P1：打开什么就展示什么）
    // [2026-12-05 清理] `m_docWorldBuilder` 已移除：它只服务资产预览的装配判断，
    //   预览链路整体拆除后成为死代码（场景加载由 SceneEditor 的自有编排器承担）。
    EditorFileManager m_assetBrowser;    // 文件管理器：**暂不注册**（与 Asset Manager 同质化，代码保留待复用）
    ConsolePanel m_consolePanel;         // 控制台
    OutlinerPanel m_outlinerPanel;       // 场景大纲
    EnvironmentPanel m_environmentPanel; // 环境属性卡（光照/大气/天气/曝光/泛光；TAA/SSR 为引擎全局只读）

    // 缩略图系统（C5 后：只保留缓存与纹理数组；生成路径随旧预览体系移除，待重新规划）
    PreviewCacheManager m_previewCache;
    DX12Engine::Renderer::FrameScratchAllocator m_scratchAllocator;
    ThumbnailArray m_thumbnailArray;

    // ── 场景编辑器（组合包装 Bootstrap 的 SceneManager） ──
    SceneEditor m_sceneEditor;

    // ── 角色编辑器（S2c）：角色 / 资产预览的会话级构建落地（不与场景 Tab 绑定） ──
    CharacterEditor m_characterEditor;

    // ── W1：默认场景管理器（Bootstrap 实例；无活跃会话 / 场景 Tab 时使用） ──
    // 默认场景管理器：控制器是 CORE 单例（`World::WorldController::GetInstance()`），编辑器不再持有副本

    // ── #4：文本编辑器（左区文档结构 / 右区元信息；无 ECS 世界） ──
    TextEditor m_textEditor;

    // ── 场景渲染管线 ──
    std::unique_ptr<DX12Engine::Renderer::OpaqueRenderer> m_opaqueRenderer;
    std::unique_ptr<DX12Engine::Renderer::LightingRenderer> m_lightingRenderer;
    std::unique_ptr<DX12Engine::Renderer::OpaqueRenderItemBuilder> m_opaqueBuilder;
    // 蒙皮链路（2026-12-03，标准管线）：渲染项构建器 + GBuffer 渲染器（角色/蒙皮网格走这里）
    std::unique_ptr<DX12Engine::Renderer::SkinnedRenderItemBuilder> m_skinnedBuilder;
    std::unique_ptr<DX12Engine::Renderer::SkinnedRenderer> m_skinnedRenderer;
    std::unique_ptr<DX12Engine::Renderer::WaterRenderer> m_waterRenderer;
    // 雨丝渲染器（2026-12-03，T1）：实例化 + 程序化轮廓（无纹理资产）、GPU 回绕、soft particle、
    //   参与解析雾；相位 = RenderPhase::Transparent（**水之后**，避免雨被水面覆盖）
    std::unique_ptr<DX12Engine::Renderer::RainRenderer> m_rainRenderer;
    std::unique_ptr<DX12Engine::Renderer::WaterRenderItemBuilder> m_waterBuilder;
    // 公告牌（环境装饰：VS 展开实例四边形，直接绘制；RenderPhase::Billboard）
    std::unique_ptr<DX12Engine::Renderer::BillboardRenderer> m_billboardRenderer;
    std::unique_ptr<DX12Engine::Renderer::BillboardRenderItemBuilder> m_billboardBuilder;
    std::unique_ptr<DX12Engine::Renderer::TonemapRenderer> m_tonemapRenderer;
    std::unique_ptr<DX12Engine::Renderer::ShadowRenderer> m_shadowRenderer; // 阴影渲染（2026-08-13 GPU 驱动间接绘制）
    // 阴影独立渲染项构建器（2026-12-03 恢复）：每几何一条整索引区间命令 + 每实体一条实例，
    // 作为独立段追加进 CullData/命令缓冲（不再复吃不透明构建器的材质子网格切段）
    std::unique_ptr<DX12Engine::Renderer::ShadowRenderItemBuilder> m_shadowBuilder;

    DX12Engine::Renderer::TRenderQueue<DX12Engine::Renderer::OpaqueRenderItem> m_opaqueQueue;
    DX12Engine::Renderer::TRenderQueue<DX12Engine::Renderer::SkinnedRenderItem> m_skinnedQueue; // 蒙皮队列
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
    // 上下文化后处理（2026-12-03）：资产文档预览时临时关闭雾（非破坏性：保存/恢复原设置）
    bool m_fogDisabledForPreview = false;
    bool m_savedFogEnabled = true;
    bool m_pendingExit = false; // 退出确认（脏 Tab 时暂停关闭流程）
    // 打开失败提示（2026-12-05 延迟激活）：失败会话的数据已被销毁，只弹窗通知一次
    bool m_pendingOpenFailedPopup = false;
    std::string m_failedOpenName;
};