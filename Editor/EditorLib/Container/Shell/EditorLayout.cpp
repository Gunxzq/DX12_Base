#include "Container/Shell/EditorLayout.h"
#include "Document/EditorDocumentManager.h" // 容器化 P2：属性卡按"当前文档"填充资产卡
#include "Viewports/TextViewport.h"     // V2：中区文本内容（按内容介质分流）
#include "Widgets/PropertyGrid.h"            // O2：通用组件属性网格（含可编辑性过滤）
#include "Editors/EditorContentRouter.h" // #4：会话 → 编辑器（属性卡内容注入）
#include <typeindex>

#include "DebugUI/DebugUIManager.h"
#include "ECS/Core/Components.h"
#include "ECS/Core/Components/Animation.h" // SkinnedComponent（资产卡播放控制）
#include "ECS/Core/Registry.h"             // 预览实体组件读写
#include "Config/EditorStrings.h"
#include "Platform/Windows/Window.h"
#include "Properties/ComponentEditorRegistry.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/World/Scene/CameraManager.h"
#include "Renderer/World/Scene/GridManager.h"
#include "Resource/Manager/SkeletonManager.h" // 骨骼层级/名称（资产卡）
#include "Renderer/World/WorldController.h"
#include "ThirdParty/imgui/imgui.h"
#include "ThirdParty/imgui/imgui_internal.h"
#include <DirectXMath.h>
#include <algorithm>
#include <cstring>

using namespace DX12Engine;
using namespace DebugUI;

namespace EditorUI {

namespace {
// O2 前向声明：定义在文件下方的匿名命名空间里（此处先用、后定义）。
//   内容见 §"可编辑性由当前会话所属编辑器声明"。
CanEditFn MakeCanEditFilter(EditorDocs::EditorDocumentManager *docMgr);
} // namespace

EditorLayout::EditorLayout(Boot::GameContext *context) : m_context(context) {}

EditorLayout::~EditorLayout() { Shutdown(); }

bool EditorLayout::Initialize() {
    if (!m_context)
        return false;

    m_context->Logging->Info("[EditorLayout] Initializing editor layout...");

    // 关闭 DebugUIManager 的菜单栏（避免干扰编辑器布局）
    DebugUI::DebugUIManager::Get().SetShowMenuBar(false);

    // 视口尺寸默认跟随窗口
    m_viewportWidth = m_context->Window->GetWidth();
    m_viewportHeight = m_context->Window->GetHeight();

    // 初始化多语言字符串
    if (m_context->ProjectConfig) {
        std::string configDir = m_context->ProjectConfig->Root + "/" + m_context->ProjectConfig->ConfigRoot;
        EditorStrings::Initialize(configDir);
    }

    m_initialized = true;
    m_context->Logging->Info("[EditorLayout] Editor layout initialized");
    return true;
}

void EditorLayout::Shutdown() {
    if (!m_initialized)
        return;

    // 通知所有已注册面板清理
    for (auto *panel : m_panels) {
        panel->Shutdown();
    }
    m_panels.clear();

    m_initialized = false;
    m_dockLayoutInitialized = false;
}

void EditorLayout::Register() {
    DebugUIManager::Get().RegisterRootDrawCallback([this](float dt, uint32_t) { Draw(dt); });
}

void EditorLayout::Draw(float deltaTime) {
    // 关闭 ImGui 内部创建的 Debug##Default fallback 窗口，防止影响鼠标事件
    if (ImGui::FindWindowByName("Debug##Default")) {
        // 移到屏幕外并标记为不可见，避免拦截鼠标事件
        ImGui::SetWindowPos("Debug##Default", ImVec2(-9999, -9999), ImGuiCond_Always);
        ImGui::SetWindowSize("Debug##Default", ImVec2(0, 0), ImGuiCond_Always);
    }

    DrawMenuBar();
    DrawDockSpace();
    DrawStatusBar();

    // 尚未独立为 Panel 的内置面板（后续逐步迁移）
    if (m_showViewport)
        DrawViewport();
    if (m_showProperties)
        DrawProperties();

    // 执行额外绘制回调（在 ImGui 帧内、面板绘制之前）
    for (auto &cb : m_drawCallbacks) {
        cb();
    }

    // 遍历已注册的 IEditorPanel 面板
    for (auto *panel : m_panels) {
        if (panel->IsVisible()) {
            panel->Draw(deltaTime);
        }
    }
}

// ── 面板注册 ──

/// 构建翻译后的窗口名：EditorStrings::Get(labelKey, fallback) + DockWindowIdToStr(id)
static std::string MakeTranslatedWindowName(IEditorPanel *panel) {
    std::string label = EditorStrings::Get(panel->GetWindowLabelKey(), "");
    if (label.empty()) {
        // 语言包未加载或 key 不存在，取 GetWindowName() 中 ### 前的部分
        const char *winName = panel->GetWindowName();
        const char *hashId = std::strchr(winName, '#');
        label = hashId ? std::string(winName, hashId - winName) : winName;
    }
    return label + DockWindowIdToStr(panel->GetDockWindowId());
}

void EditorLayout::RegisterPanel(IEditorPanel *panel) {
    if (!panel)
        return;

    // 避免重复注册
    for (auto *p : m_panels) {
        if (p == panel)
            return;
    }

    m_panels.push_back(panel);

    // 如果 dock 布局已初始化，立即绑定窗口到 dock 节点
    if (m_dockLayoutInitialized) {
        ImGuiID dockId = GetDockId(panel->GetDockZone());
        if (dockId != 0) {
            std::string translatedName = MakeTranslatedWindowName(panel);
            ImGui::DockBuilderDockWindow(translatedName.c_str(), dockId);
        }
    }
}

void EditorLayout::RegisterDrawCallback(std::function<void()> callback) {
    if (callback) {
        m_drawCallbacks.push_back(std::move(callback));
    }
}

// [T4 2026-12-04] `SetViewportTabBarCallback` 已删除：Tab 栏由视口层路由
//   （`EditorUI::SetTabBarRenderer` / `DrawTabBar`）负责，容器不再持有编辑器回调。

void EditorLayout::SetViewportOverlayCallback(std::function<void(ImVec2, ImVec2)> callback) {
    m_viewportOverlayCallback = std::move(callback);
}

void EditorLayout::SetViewportToolbarCallback(std::function<void(ImVec2, ImVec2)> callback) {
    m_viewportToolbarCallback = std::move(callback);
}

void EditorLayout::UnregisterPanel(const char *windowName) {
    auto it = std::remove_if(m_panels.begin(), m_panels.end(), [windowName](IEditorPanel *panel) {
        return strcmp(panel->GetWindowName(), windowName) == 0;
    });
    if (it != m_panels.end()) {
        m_panels.erase(it, m_panels.end());
    }
}

IEditorPanel *EditorLayout::FindPanel(const char *windowName) {
    for (auto *panel : m_panels) {
        if (strcmp(panel->GetWindowName(), windowName) == 0)
            return panel;
    }
    return nullptr;
}

// ── Dock 布局 ──

ImGuiID EditorLayout::GetDockId(DockZone zone) const {
    switch (zone) {
    case DockZone::Left:
        return m_dockLeft;
    case DockZone::LeftBottom:
        return m_dockLeftBottom;
    case DockZone::Center:
        return m_dockCenter;
    case DockZone::CenterBottom:
        return m_dockCenterBottom;
    case DockZone::Right:
        return m_dockRight;
    default:
        return 0;
    }
}

void EditorLayout::InitializeDockLayout(ImGuiID dockspaceId) {
    ImGui::DockBuilderRemoveNode(dockspaceId);
    ImGui::DockBuilderAddNode(dockspaceId, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspaceId, ImGui::GetMainViewport()->Size);

    ImGuiID dockMain = dockspaceId;

    // 水平拆分主区域：左、中、右
    m_dockLeft = ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Left, 0.20f, nullptr, &dockMain);
    m_dockRight = ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Right, 0.22f, nullptr, &dockMain);
    m_dockCenter = dockMain;

    // 左列垂直拆分：上(Outliner) 下(Content Browser / 资源管理器)
    m_dockLeftBottom = ImGui::DockBuilderSplitNode(m_dockLeft, ImGuiDir_Down, 0.40f, nullptr, &m_dockLeft);

    // 中间区域垂直拆分：上(Viewport) 下(Console)
    m_dockCenterBottom = ImGui::DockBuilderSplitNode(m_dockCenter, ImGuiDir_Down, 0.30f, nullptr, &m_dockCenter);

    // ── 绑定内置面板（尚未独立为 Panel） ──
    ImGui::DockBuilderDockWindow(
        (std::string(EditorStrings::Get("viewport", "Viewport")) + DockWindowIdToStr(DockWindowId::Viewport)).c_str(),
        m_dockCenter);
    ImGui::DockBuilderDockWindow(
        (std::string(EditorStrings::Get("properties", "Properties")) + DockWindowIdToStr(DockWindowId::Properties))
            .c_str(),
        m_dockRight);

    // ── 绑定已注册的 IEditorPanel 面板（使用翻译后的窗口名） ──
    for (auto *panel : m_panels) {
        ImGuiID dockId = GetDockId(panel->GetDockZone());
        if (dockId != 0) {
            std::string translatedName = MakeTranslatedWindowName(panel);
            ImGui::DockBuilderDockWindow(translatedName.c_str(), dockId);
        }
    }

    ImGui::DockBuilderFinish(dockspaceId);
}

// ── 菜单栏 ──

void EditorLayout::DrawMenuBar() {
    if (ImGui::BeginMainMenuBar()) {
        if (ImGui::BeginMenu(EditorStrings::Get("menu_file", "File"))) {
            if (ImGui::MenuItem(EditorStrings::Get("menu_file_new", "New Scene"), "Ctrl+N")) {
            }
            if (ImGui::MenuItem(EditorStrings::Get("menu_file_open", "Open Scene"), "Ctrl+O")) {
            }
            if (ImGui::MenuItem(EditorStrings::Get("menu_file_save", "Save Scene"), "Ctrl+S")) {
            }
            if (ImGui::MenuItem(EditorStrings::Get("menu_file_save_as", "Save As..."), "Ctrl+Shift+S")) {
            }
            ImGui::Separator();
            if (ImGui::MenuItem(EditorStrings::Get("menu_file_exit", "Exit"), "Alt+F4")) {
                m_context->Window->SetFullscreen(false);
                PostMessage(m_context->Window->GetHandle(), WM_CLOSE, 0, 0);
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(EditorStrings::Get("menu_edit", "Edit"))) {
            if (ImGui::MenuItem(EditorStrings::Get("menu_edit_undo", "Undo"), "Ctrl+Z")) {
            }
            if (ImGui::MenuItem(EditorStrings::Get("menu_edit_redo", "Redo"), "Ctrl+Y")) {
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Duplicate", "Ctrl+D")) {
            }
            if (ImGui::MenuItem("Delete", "Del")) {
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(EditorStrings::Get("menu_view", "View"))) {
            // 内置面板的显隐
            // [2026-12-04] 视口不再可关闭 → 菜单里不再提供显隐开关
            //   （原先：ImGui::MenuItem(Viewport, nullptr, &m_showViewport)）
            ImGui::MenuItem(EditorStrings::Get("properties", "Properties"), nullptr, &m_showProperties);
            ImGui::MenuItem(EditorStrings::Get("status_bar", "Status Bar"), nullptr, &m_showStatusBar);

            // 已注册的 IEditorPanel 面板的显隐
            ImGui::Separator();
            for (auto *panel : m_panels) {
                bool visible = panel->IsVisible();
                if (ImGui::MenuItem(EditorStrings::Get(panel->GetWindowLabelKey(), panel->GetWindowName()), nullptr,
                                    &visible)) {
                    panel->SetVisible(visible);
                }
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(EditorStrings::Get("help", "Help"))) {
            if (ImGui::MenuItem("ImGui Demo")) {
                DebugUI::DebugUIManager::Get().SetShowDemoWindow(true);
            }
            ImGui::EndMenu();
        }

        // ── 右侧：语言切换 ──
        const auto &locales = EditorStrings::GetAvailableLocales();
        if (!locales.empty()) {
            const std::string &current = EditorStrings::GetLocale();
            int currentIdx = 0;
            std::vector<const char *> localeNames;
            for (const auto &l : locales) {
                if (l == current)
                    currentIdx = (int)localeNames.size();
                localeNames.push_back(l.c_str());
            }
            float menuBarWidth = ImGui::GetWindowWidth();
            float langWidth = 80.0f;
            ImGui::SetCursorPosX(menuBarWidth - langWidth - 8);
            ImGui::SetNextItemWidth(langWidth);
            if (ImGui::Combo("##Lang", &currentIdx, localeNames.data(), (int)localeNames.size())) {
                EditorStrings::SetLocale(locales[currentIdx]);
            }
        }

        ImGui::EndMainMenuBar();
    }
}

// ── Dockspace ──

void EditorLayout::DrawDockSpace() {
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    float statusBarHeight = m_showStatusBar ? 24.0f : 0.0f;
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(ImVec2(viewport->WorkSize.x, viewport->WorkSize.y - statusBarHeight));
    ImGui::SetNextWindowViewport(viewport->ID);

    ImGuiWindowFlags dockFlags = ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoTitleBar |
                                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                 ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    ImGui::Begin("DockSpace", nullptr, dockFlags);
    ImGui::PopStyleVar(2);

    ImGuiID dockspaceId = ImGui::GetID("EditorDockSpace");
    ImGui::DockSpace(dockspaceId);

    // 首次运行时初始化拆分布局
    if (!m_dockLayoutInitialized) {
        InitializeDockLayout(dockspaceId);
        m_dockLayoutInitialized = true;
    }

    ImGui::End();
}

// ── 视口 ──

void EditorLayout::DrawViewport() {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    // 视口是**容器位置**，不是可关闭的窗口：p_open 传 nullptr → 没有关闭 X、也无法被关掉
    //   （2026-12-04 定案：避免"没有内容打开时还能关掉视口"）。
    ImGui::Begin(
        (std::string(EditorStrings::Get("viewport", "Viewport")) + DockWindowIdToStr(DockWindowId::Viewport)).c_str(),
        nullptr, ImGuiWindowFlags_NoScrollbar);

    m_viewportHovered = ImGui::IsWindowHovered();

    // 从实际窗口内容区更新视口尺寸（供 Editor 的 resize 检测使用）
    ImVec2 contentSize = ImGui::GetContentRegionAvail();
    if (contentSize.x > 0 && contentSize.y > 0) {
        uint32_t newW = (uint32_t)contentSize.x;
        uint32_t newH = (uint32_t)contentSize.y;
        if (newW != m_viewportWidth || newH != m_viewportHeight) {
            m_viewportWidth = newW;
            m_viewportHeight = newH;
        }
    }

    // Tab 栏交给**视口层路由**渲染（实现方由编辑器注册），容器不再持有任何编辑器回调
    // 同时获取图像位置（供工具栏/叠加回调定位使用）
    ImVec2 imageMin = {}, imageMax = {};
    EditorUI::DrawTabBar((ImTextureID)m_viewportSRV.ptr, &imageMin, &imageMax);

    // 保存视口位置（供工具栏和叠加回调使用）
    // 使用 DrawTabBar 中显式记录的图像位置，避免 EndTabBar 后 GetItemRectMin 获取 TabBar 位置
    {
        ImVec2 windowPos = ImGui::GetWindowPos();
        ImVec2 contentMin = ImGui::GetWindowContentRegionMin();
        // 图像位置有效时使用图像 rect，否则回退到内容区
        bool hasImage = (imageMax.x > imageMin.x && imageMax.y > imageMin.y);
        float yBase = hasImage ? imageMin.y : (windowPos.y + contentMin.y);
        float xBase = windowPos.x + contentMin.x;
        m_viewportMin = ImVec2(xBase, yBase);
        m_viewportMax =
            hasImage ? imageMax
                     : ImVec2(xBase + ImGui::GetContentRegionAvail().x, yBase + ImGui::GetContentRegionAvail().y);
    }

    // ── V2：文本会话的中区内容由 TextViewport 提供 ──
    //   原先把文本内容画在属性卡里（位置错位：内容是中区职责）；现在中区按"内容介质"呈现，
    //   属性卡只留文件名/路径/截断提示。3D 会话不走这里（继续用 TabBar 内的视口图像）。
    // ── 中区内容介质由编辑器决定（IEditor::Viewport）：容器不再判断会话类型 ──
    if (m_docMgr) {
        const EditorDocs::EditorSession *activeSession = m_docMgr->GetActive();
        if (IEditor *editor = EditorUI::ResolveEditor(activeSession)) {
            if (editor->Viewport() == ViewportKind::Text) {
                TextViewport::Draw(activeSession->text.textContent, activeSession->text.textTruncated);
                ImGui::End();
                ImGui::PopStyleVar();
                return;
            }
        }
    }

    // ── 视口叠加回调（Gizmo 等叠加绘制，在视口图像之上） ──
    if (m_viewportOverlayCallback) {
        m_viewportOverlayCallback(m_viewportMin, m_viewportMax);
    }

    // 网格比例尺滑条（已注释，窗口变化导致视口渲染丢失异常）
    // if (m_viewportSRV.ptr != 0) {
    //    ImVec2 contentTopLeft = ImGui::GetCursorScreenPos();
    //    ImGui::SetCursorScreenPos(ImVec2(contentTopLeft.x + 8, contentTopLeft.y + 8));
    //    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.1f, 0.1f, 0.15f, 0.7f));
    //    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.15f, 0.15f, 0.2f, 0.8f));
    //    ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.4f, 0.6f, 1.0f, 1.0f));
    //    float spacing = World::GridManager::GetInstance().GetMinorSpacing();
    //    ImGui::SetNextItemWidth(120.0f);
    //    if (ImGui::SliderFloat("##GridSpacing", &spacing, 1.0f, 500.0f, "Grid: %.0f")) {
    //        World::GridManager::GetInstance().SetMinorSpacing(spacing);
    //        World::GridManager::GetInstance().SetMajorSpacing(spacing * 10.0f);
    //    }
    //    ImGui::PopStyleColor(3);
    //    if (ImGui::IsItemHovered())
    //        ImGui::SetTooltip("Grid spacing in world units");
    //}

    // 视口工具栏叠加（在选项卡内容区左上角，随图像位置移动）
    if (m_viewportToolbarCallback) {
        m_viewportToolbarCallback(m_viewportMin,
                                  ImVec2(m_viewportMax.x - m_viewportMin.x, m_viewportMax.y - m_viewportMin.y));
    }

    ImGui::End();
    ImGui::PopStyleVar();
}

// ── 属性面板（含预览 + 组件属性） ──

void EditorLayout::DrawProperties() {
    ImGui::Begin(
        (std::string(EditorStrings::Get("properties", "Properties")) + DockWindowIdToStr(DockWindowId::Properties))
            .c_str(),
        &m_showProperties);

    // ── 容器化 P2（2026-12-03）：属性卡是容器 —— Character 文档 → **资产卡**（替代 ECS 组件卡） ──
    if (m_docMgr) {
        const EditorDocs::EditorSession *doc = m_docMgr->GetActive();

        // ── 容器化 P4（2026-12-03）：Text 文档 → 属性卡展示只读内容（脚本/JSON 状态机等不产实体） ──
        // ── 编辑器注入（IEditor）：内容来源交给当前会话的编辑器，容器不再 switch 类型 ──
        if (IEditor *editor = EditorUI::ResolveEditor(doc)) {
            PropertiesModel model;
            model.session = doc;
            model.context = m_context;
            model.registry = (m_context && m_context->SceneMgr) ? m_context->SceneMgr->GetRegistry() : nullptr;
            editor->FillProperties(model);
            if (model.handled) {
                ImGui::End();
                return;
            }
        }
    } else {
        m_context->Logging->Warn("Preview entity not found");
    }

    // ── 下方：组件属性 ──
    // 获取当前选中的实体和 Registry
    DX12Engine::ECS::Registry *registry = nullptr;
    if (m_context && m_context->SceneMgr) {
        registry = m_context->SceneMgr->GetRegistry();
    }

    if (m_selectedEntity == DX12Engine::ECS::INVALID_ENTITY || !registry || !registry->IsValid(m_selectedEntity)) {
        // 无选中实体，显示提示
        ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.8f, 1.0f), "%s",
                           EditorStrings::Get("properties_no_selection", "No entity selected"));
        ImGui::Separator();
    } else {
        // ── 实体名称（如果存在 NameComponent） ──
        auto *nameComp = registry->TryGetComponent<DX12Engine::ECS::NameComponent>(m_selectedEntity);
        if (nameComp) {
            ImGui::TextColored(ImVec4(0.8f, 0.8f, 0.8f, 1.0f), "%s", nameComp->name.c_str());
        } else {
            ImGui::TextColored(ImVec4(0.8f, 0.8f, 0.8f, 1.0f), "Entity");
        }
        ImGui::Separator();

        // ── 遍历注册的组件编辑器（只绘制实体上已存在的组件） ──
        DrawEntityComponents(registry, m_selectedEntity);

        // ── "添加组件" 按钮（O2：弹窗已抽到 EditorUI::PropertyGrid，同样受可编辑性过滤） ──
        ImGui::Separator();
        EditorUI::PropertyGrid::DrawAddComponent(registry, m_selectedEntity, MakeCanEditFilter(m_docMgr));
    }

    ImGui::End();
}

namespace {
// O2：可编辑性由"当前会话所属编辑器"声明（过渡期按会话类型判定；最终形态是 `IEditor::CanEdit`）。
//   规则：**场景会话**不提供角色的动画/蒙皮编辑 —— 场景编辑器管不到动画时间轴，那属于角色编辑器；
//        角色预览会话允许全部组件。
EditorUI::CanEditFn MakeCanEditFilter(EditorDocs::EditorDocumentManager *docMgr) {
    return [docMgr](const std::type_index &ti) -> bool {
        const EditorDocs::EditorSession *active = docMgr ? docMgr->GetActive() : nullptr;
        const bool sceneEditor = (!active || active->kind == EditorDocs::SessionKind::Scene);
        if (sceneEditor && ti == std::type_index(typeid(DX12Engine::ECS::SkinnedComponent)))
            return false; // 动画/蒙皮编辑属于角色编辑器
        return true;
    };
}
} // namespace

/**
 * @brief 绘制实体组件卡（Properties 面板）
 *   O2：绘制逻辑已抽到 `EditorUI::PropertyGrid`，这里只注入"可编辑性谓词"。
 * @param registry ECS组件表
 * @param entity 实体
 * @date 2026-12-04
 */
void EditorLayout::DrawEntityComponents(DX12Engine::ECS::Registry *registry, DX12Engine::ECS::Entity entity) {
    EditorUI::PropertyGrid::DrawComponents(registry, entity, MakeCanEditFilter(m_docMgr));
}

// ── 状态栏 ──

void EditorLayout::DrawStatusBar() {
    if (!m_showStatusBar)
        return;

    ImGuiViewport *viewport = ImGui::GetMainViewport();
    float statusBarHeight = 24.0f;

    ImGui::SetNextWindowPos(ImVec2(viewport->Pos.x, viewport->Pos.y + viewport->Size.y - statusBarHeight));
    ImGui::SetNextWindowSize(ImVec2(viewport->Size.x, statusBarHeight));
    ImGui::SetNextWindowViewport(viewport->ID);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoFocusOnAppearing;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin("StatusBar", nullptr, flags);
    ImGui::PopStyleVar();

    ImGui::Text("DX12 Editor");

    if (m_context && m_context->MainTimer) {
        float deltaTime = m_context->MainTimer->GetDeltaTime();
        float fps = 1.0f / std::max(deltaTime, 0.0001f);
        ImGui::SameLine(ImGui::GetWindowWidth() - 160);
        ImGui::Text("FPS: %.1f  (%.1f ms)", fps, deltaTime * 1000.0f);
    }

    ImGui::End();
}

} // namespace EditorUI