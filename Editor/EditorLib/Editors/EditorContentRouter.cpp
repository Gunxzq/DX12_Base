#include "Editors/EditorContentRouter.h"

namespace EditorUI {
namespace {
EditorResolver g_resolver; // 由 Editor::Initialize 注入一次（单进程单编辑器实例，生命周期同 Editor）
TabSource g_tabSource;     // T1：Tab 数据源（会话表的只读投影）
SessionActivator g_activator; // T3：会话激活分发器（视口 → 按 kind 选内容）
TabBarRenderer g_tabBarRenderer; // T4：Tab 栏渲染实现（当前 = Viewports/ViewportTabBar::Draw）
}

void SetEditorResolver(EditorResolver resolver) { g_resolver = std::move(resolver); }

IEditor *ResolveEditor(const EditorDocs::EditorSession *session) {
    if (!g_resolver || !session)
        return nullptr;
    return g_resolver(session);
}

void SetTabSource(TabSource source) { g_tabSource = std::move(source); }

std::vector<EditorTab> GetTabs() { return g_tabSource ? g_tabSource() : std::vector<EditorTab>{}; }

void SetSessionActivator(SessionActivator activator) { g_activator = std::move(activator); }

void ActivateSession(uint64_t sessionId) {
    if (sessionId == 0 || !g_activator)
        return;
    g_activator(sessionId);
}

void SetTabBarRenderer(TabBarRenderer renderer) { g_tabBarRenderer = std::move(renderer); }

void DrawTabBar(ImTextureID srv, ImVec2 *outMin, ImVec2 *outMax) {
    if (!g_tabBarRenderer)
        return;
    g_tabBarRenderer(srv, outMin, outMax);
}

} // namespace EditorUI
