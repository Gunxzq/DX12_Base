#include "EditorViewportToolbar.h"
#include "Config/EditorStrings.h"
#include "EditorViewportInputActions.h"
#include "Platform/Input/InputManager.h"
#include "Platform/Input/InputSystem.h"
#include "Renderer/World/Runtime/Physics/PhysicsWorld.h" // 物理仿真开关（视口工具栏暂停/继续）
#include "ThirdParty/imgui/imgui.h"
#include "ThirdParty/imguizmo/ImGuizmo.h"

using namespace DX12Engine::Input; // 引擎输入系统类型
using namespace EditorUI;

// ========================================================================
// 初始化/销毁
// ========================================================================

void EditorViewportToolbar::Initialize(DX12Engine::Boot::GameContext *context) {
    if (m_initialized || !context)
        return;

    m_context = context;
    m_context->Logging->Info("[EditorViewportToolbar] Initializing...");

    RegisterInputCallbacks();

    m_initialized = true;
    m_context->Logging->Info("[EditorViewportToolbar] Initialized");
}

void EditorViewportToolbar::Shutdown() {
    if (!m_initialized)
        return;
    UnregisterInputCallbacks();
    m_initialized = false;
}

// ========================================================================
// 输入回调注册（快捷键切换工具）
// ========================================================================

void EditorViewportToolbar::RegisterInputCallbacks() {
    auto *inputSys = m_context->InputMgr ? m_context->InputMgr->GetInputSystem() : nullptr;
    if (!inputSys) {
        m_context->Logging->Warn("[EditorViewportToolbar] No InputSystem available");
        return;
    }

    // ToolCursor: Q 键切换到 Cursor 工具，并在 View/Select 子模式之间切换
    m_callbackIds[0] = inputSys->BindCallback(
        ActionId_ToolCursor,
        [this](const InputActionState &) {
            // RMB 按住时不切换工具（处于自由视角模式）
            if (ImGui::IsMouseDown(1))
                return;
            SetCurrentTool(ViewportTool::Cursor);
            // 切换 View/Select 子模式（与工具栏按钮点击行为一致）
            m_cursorMode = (m_cursorMode == CursorMode::View) ? CursorMode::Select : CursorMode::View;
        },
        TriggerBehavior::OnPressed);

    // ToolTranslate: W 键切换到 Translate 工具
    m_callbackIds[1] = inputSys->BindCallback(
        ActionId_ToolTranslate,
        [this](const InputActionState &) {
            if (ImGui::IsMouseDown(1))
                return;
            SetCurrentTool(ViewportTool::Translate);
        },
        TriggerBehavior::OnPressed);

    // ToolRotate: E 键切换到 Rotate 工具
    m_callbackIds[2] = inputSys->BindCallback(
        ActionId_ToolRotate,
        [this](const InputActionState &) {
            if (ImGui::IsMouseDown(1))
                return;
            SetCurrentTool(ViewportTool::Rotate);
        },
        TriggerBehavior::OnPressed);
}

void EditorViewportToolbar::UnregisterInputCallbacks() {
    auto *inputSys = m_context->InputMgr ? m_context->InputMgr->GetInputSystem() : nullptr;
    if (!inputSys)
        return;

    for (auto id : m_callbackIds) {
        if (id != 0)
            inputSys->UnbindCallback(id);
    }
    std::memset(m_callbackIds, 0, sizeof(m_callbackIds));
}

// ========================================================================
// 工具模式切换
// ========================================================================

void EditorViewportToolbar::SetCurrentTool(ViewportTool tool) {
    if (m_currentTool == tool)
        return;
    m_currentTool = tool;
    m_context->Logging->Info("[EditorViewportToolbar] Tool switched to {}", static_cast<int>(tool));
}

void EditorViewportToolbar::SetCursorMode(CursorMode mode) { m_cursorMode = mode; }

int EditorViewportToolbar::GetCurrentGizmoOp() const {
    switch (m_currentTool) {
    case ViewportTool::Translate:
        return ImGuizmo::TRANSLATE;
    case ViewportTool::Rotate:
        return ImGuizmo::ROTATE;
    default:
        return 0; // Cursor 模式下不显示 Gizmo
    }
}

// ========================================================================
// 工具栏 UI 绘制
// ========================================================================

void EditorViewportToolbar::DrawToolbar(const ImVec2 &viewportPos, const ImVec2 &viewportSize) {
    if (!m_initialized)
        return;

    ImGui::SetNextWindowPos(ImVec2(viewportPos.x + 12.0f, viewportPos.y + 12.0f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 6.0f));
    ImGui::Begin("ViewportToolbar", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_AlwaysAutoResize);

    // ── 工具按钮组 ──
    // Q: Cursor 工具 — 点击切换 View/Select 子模式，图标随模式变化
    {
        const char *cursorIcon = (m_cursorMode == CursorMode::View) ? "\xee\xa3\x9a"  // \ue8da 手形（View 模式）
                                                                    : "\xee\x9d\xb3"; // \ue773 光标（Select 模式）
        const char *cursorLabelKey =
            (m_cursorMode == CursorMode::View) ? "toolbar_cursor_view" : "toolbar_cursor_select";
        const char *cursorLabelFallback = (m_cursorMode == CursorMode::View) ? "View" : "Select";
        std::string tooltip = EditorStrings::Get(cursorLabelKey, cursorLabelFallback);
        bool isActive = (m_currentTool == ViewportTool::Cursor);
        DrawToolButton(cursorIcon, tooltip.c_str(), ViewportTool::Cursor, isActive);
        // 点击 Cursor 按钮时，在 View/Select 之间切换
        if (isActive && ImGui::IsItemClicked()) {
            m_cursorMode = (m_cursorMode == CursorMode::View) ? CursorMode::Select : CursorMode::View;
        }
    }
    ImGui::SameLine();
    {
        std::string tooltip = EditorStrings::Get("toolbar_translate", "Translate");
        DrawToolButton("\xee\x98\x96", tooltip.c_str(), ViewportTool::Translate,
                       m_currentTool == ViewportTool::Translate);
    }
    ImGui::SameLine();
    {
        std::string tooltip = EditorStrings::Get("toolbar_rotate", "Rotate");
        DrawToolButton("\xee\x9e\x9a", tooltip.c_str(), ViewportTool::Rotate, m_currentTool == ViewportTool::Rotate);
    }

    // ── 物理仿真开关（2026-12-03）──
    //   语义（对齐大型引擎的 Simulate 开关）：
    //     · 运行中：图标 = 暂停，点击 → 暂停（物理不推进、不回写 Transform，可自由手拖摆位）；
    //     · 已暂停（**默认**）：图标 = 播放（橙色），点击 → 继续（从当前 ECS 位置开始，不回补积压步）。
    //   图标**自绘**（不依赖图标字体）：`Content/Fonts/iconfont.ttf` 只加载了 U+E600–U+EC17，
    //   Material 的 pause(U+E034)/play(U+E037) 在范围外 → 用字形会显示成方块/空白。
    ImGui::SameLine();
    {
        auto &physicsWorld = DX12Engine::Physics::PhysicsWorld::Get();
        const bool simEnabled = physicsWorld.IsSimulationEnabled();
        const std::string tooltip = EditorStrings::Get(simEnabled ? "toolbar_physics_pause" : "toolbar_physics_resume",
                                                       simEnabled ? "Pause physics simulation"
                                                                  : "Resume physics simulation");

        ImGui::PushStyleColor(ImGuiCol_Button,
                              simEnabled ? ImVec4(0.22f, 0.5f, 0.28f, 0.9f) : ImVec4(0.78f, 0.45f, 0.12f, 0.95f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.35f, 0.68f, 0.4f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.18f, 0.38f, 0.22f, 1.0f));
        // 控件 ID 用硬编码 `##`（规则 22：不能取语言包文本，否则切语言会换 ID）
        if (ImGui::Button("##physicsSimToggle", ImVec2(28, 28)))
            physicsWorld.SetSimulationEnabled(!simEnabled);

        // 在按钮矩形内自绘符号：运行中画"暂停"双竖条，已暂停画"播放"三角
        {
            const ImVec2 bmin = ImGui::GetItemRectMin();
            const ImVec2 bmax = ImGui::GetItemRectMax();
            const ImVec2 c = ImVec2((bmin.x + bmax.x) * 0.5f, (bmin.y + bmax.y) * 0.5f);
            ImDrawList *dl = ImGui::GetWindowDrawList();
            const ImU32 col = IM_COL32(245, 245, 245, 240);
            if (simEnabled) {
                const float h = 8.0f, w = 3.0f, gap = 2.5f;
                dl->AddRectFilled(ImVec2(c.x - gap - w, c.y - h), ImVec2(c.x - gap, c.y + h), col);
                dl->AddRectFilled(ImVec2(c.x + gap, c.y - h), ImVec2(c.x + gap + w, c.y + h), col);
            } else {
                const float s = 8.0f;
                dl->AddTriangleFilled(ImVec2(c.x - s * 0.65f, c.y - s), ImVec2(c.x - s * 0.65f, c.y + s),
                                      ImVec2(c.x + s * 0.85f, c.y), col);
            }
        }

        ImGui::PopStyleColor(3);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", tooltip.c_str());
    }

    ImGui::End();
    ImGui::PopStyleVar();
}

void EditorViewportToolbar::DrawToolButton(const char *label, const char *tooltip, ViewportTool tool, bool isActive) {
    ImVec4 bgColor = isActive ? ImVec4(0.3f, 0.5f, 0.8f, 1.0f) : ImVec4(0.2f, 0.2f, 0.2f, 0.8f);
    ImGui::PushStyleColor(ImGuiCol_Button, bgColor);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.4f, 0.6f, 0.9f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.2f, 0.4f, 0.7f, 1.0f));

    if (ImGui::Button(label, ImVec2(28, 28))) {
        SetCurrentTool(tool);
    }

    ImGui::PopStyleColor(3);

    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", tooltip);
    }
}