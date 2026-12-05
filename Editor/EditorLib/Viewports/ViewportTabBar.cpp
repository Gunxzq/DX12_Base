#include "Viewports/ViewportTabBar.h"

#include "Core/EditorStrings.h"
#include "Editors/EditorContentRouter.h" // EditorUI::GetTabs / ActivateSession

namespace EditorViewports {

ViewportTabBar &ViewportTabBar::Get() {
    static ViewportTabBar s_instance;
    return s_instance;
}

void ViewportTabBar::Draw(ImTextureID viewportSRV, ImVec2 *outImageMin, ImVec2 *outImageMax) {
    // Tab 栏数据源 = 会话表的只读投影（3D / 文本 / 音频共用同一份）
    const auto tabs = EditorUI::GetTabs();
    const bool hasTabs = !tabs.empty();
    const bool hasImage = (viewportSRV != ImTextureID_Invalid);

    if (!hasTabs && !hasImage) {
        // 无任何内容 → 占位提示
        ImVec2 contentSize = ImGui::GetContentRegionAvail();
        ImDrawList *drawList = ImGui::GetWindowDrawList();
        ImVec2 posMin = ImGui::GetCursorScreenPos();
        ImVec2 posMax = ImVec2(posMin.x + contentSize.x, posMin.y + contentSize.y);
        drawList->AddRectFilled(posMin, posMax, IM_COL32(40, 40, 50, 255));
        ImGui::Dummy(contentSize);

        const char *hint = EditorStrings::Get("viewport_empty_hint", "Open a scene file to start editing");
        ImVec2 textSize = ImGui::CalcTextSize(hint);
        ImVec2 textPos =
            ImVec2(posMin.x + (contentSize.x - textSize.x) * 0.5f, posMin.y + (contentSize.y - textSize.y) * 0.5f);
        drawList->AddText(textPos, IM_COL32(120, 120, 140, 255), hint);
        return;
    }

    if (!hasTabs) {
        // 无任何会话 Tab，但主视口已有输出 → 图像直接铺满内容区（不出 Tab 栏）
        if (hasImage) {
            ImVec2 contentSize = ImGui::GetContentRegionAvail();
            if (contentSize.x > 1.0f && contentSize.y > 1.0f) {
                ImGui::Image(viewportSRV, contentSize);
                if (outImageMin)
                    *outImageMin = ImGui::GetItemRectMin();
                if (outImageMax)
                    *outImageMax = ImGui::GetItemRectMax();
            }
        }
        return;
    }

    // 视觉选中由**全局活跃会话**驱动：加载完成的文件应自动被选中
    const uint64_t activeSessionId = m_host.activeSessionId ? m_host.activeSessionId() : 0;
    // 只在"活跃会话发生变化"的那一帧强制选中一次，否则每帧 SetSelected 会让用户点不动其他 Tab
    const bool needSyncSelection = (activeSessionId != 0 && activeSessionId != m_lastSyncedTabId);
    // 有"关闭确认"待决定时不切 Tab，避免确认未定就提前换场景
    const bool closePending = (m_host.isClosePending && m_host.isClosePending());

    ImGuiTabBarFlags tabBarFlags = ImGuiTabBarFlags_FittingPolicyScroll | ImGuiTabBarFlags_NoTabListScrollingButtons |
                                   ImGuiTabBarFlags_NoCloseWithMiddleMouseButton;

    if (ImGui::BeginTabBar("ViewportTabs", tabBarFlags)) {
        for (size_t i = 0; i < tabs.size(); i++) {
            const EditorTab &tab = tabs[i];
            const bool isSceneTab = (tab.kind == EditorDocs::SessionKind::Scene);
            std::string label = tab.displayName;
            if (tab.dirty)
                label += " *";

            bool opened = true;
            ImGuiTabItemFlags itemFlags = ImGuiTabItemFlags_NoPushId;
            if (needSyncSelection && tab.sessionId == activeSessionId)
                itemFlags |= ImGuiTabItemFlags_SetSelected; // 活跃会话变化后强制选中一次
            const bool isVisible = ImGui::BeginTabItem(label.c_str(), &opened, itemFlags);

            if (!opened) {
                // 用户点了关闭：脏/干净由宿主决定（视口不碰保存语义）
                const bool closedNow = (m_host.requestClose && m_host.requestClose(tab.sessionId));
                if (closedNow) {
                    // 会话已销毁 → 本帧 Tab 列表已变，收尾后返回
                    ImGui::EndTabItem();
                    ImGui::EndTabBar();
                    return;
                }
                // 转成"保存确认待决定" → 本帧继续画其他 Tab（与原逻辑的 continue 等价）
                ImGui::EndTabItem();
                continue;
            }

            if (isVisible && tab.sessionId != activeSessionId && !closePending) {
                // 切换发起权归视口层：路由按会话类型分发（场景 → ActivateSceneSession；其它 → 宿主 Activate）
                EditorUI::ActivateSession(tab.sessionId);
            }

            // 在 Tab 内容区内渲染视口图像（只有当前活跃 Tab 的内容区可见）
            if (isVisible && hasImage) {
                ImVec2 contentSize = ImGui::GetContentRegionAvail();
                ImGui::Image(viewportSRV, contentSize);

                ImVec2 imageMin = ImGui::GetItemRectMin();
                ImVec2 imageMax = ImGui::GetItemRectMax();
                if (outImageMin)
                    *outImageMin = imageMin;
                if (outImageMax)
                    *outImageMax = imageMax;

                // 加载指示：只有场景 Tab 有"加载中且尚无内容"这个概念
                if (isSceneTab && tab.sessionId == activeSessionId && m_host.isSceneLoading &&
                    m_host.isSceneLoading(tab.sessionId)) {
                    ImDrawList *drawList = ImGui::GetWindowDrawList();
                    drawList->AddRectFilled(imageMin, imageMax, IM_COL32(0, 0, 0, 120));
                    const char *loadingText = EditorStrings::Get("viewport_loading", "Loading...");
                    ImVec2 textSize = ImGui::CalcTextSize(loadingText);
                    ImVec2 textPos = ImVec2(imageMin.x + (imageMax.x - imageMin.x - textSize.x) * 0.5f,
                                            imageMin.y + (imageMax.y - imageMin.y - textSize.y) * 0.5f);
                    drawList->AddText(textPos, IM_COL32(255, 255, 255, 255), loadingText);
                }
            }

            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
        // 本帧已把选中同步给 Tab 栏 → 记住它，避免后续每帧重复 SetSelected
        if (needSyncSelection)
            m_lastSyncedTabId = activeSessionId;
    }
}

} // namespace EditorViewports
