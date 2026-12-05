#pragma once

#include "ThirdParty/imgui/imgui.h"
#include <cstdint>
#include <functional>

namespace EditorViewports {

/// Tab 栏与编辑器侧语义之间的分界
struct TabBarHost {
    /// 全局活跃会话 id（0 = 无）—— 选中同步、切换判断都以它为准
    std::function<uint64_t()> activeSessionId;
    /// 某场景会话是否"正在加载且尚无内容"（只有场景会话有这个概念；
    ///   内容就绪与否由宿主判断，视口只负责画 Loading 层）
    ///   [状态注记] 2026-12-05 的"按挂起意图画遮罩"已随延迟激活一并回退，恢复本口径。
    std::function<bool(uint64_t)> isSceneLoading;
    /// 请求关闭某会话。
    ///   @return true  = 已直接关闭（本帧应 return，Tab 列表已变）
    ///           false = 已转成"保存确认待决定"（本帧继续画其他 Tab）
    std::function<bool(uint64_t)> requestClose;
    /// 是否已有"关闭确认"弹窗待决定（未决定前不切 Tab，避免中途换场景）
    std::function<bool()> isClosePending;
};

class ViewportTabBar {
public:
    static ViewportTabBar &Get();

    void SetHost(TabBarHost host) { m_host = std::move(host); }

    /// 绘制 Tab 栏（在视口窗口内、内容区之前调用）
    /// @param viewportSRV 当前视口输出 SRV；`ImTextureID_Invalid` 表示暂无输出
    /// @param outImageMin / outImageMax 回填内容区图像位置（供工具栏 / ImGuizmo 定位）
    void Draw(ImTextureID viewportSRV, ImVec2 *outImageMin, ImVec2 *outImageMax);

private:
    ViewportTabBar() = default;
    TabBarHost m_host;
    /// 上次已同步给 ImGui 的活跃会话 id：活跃变化后只 `SetSelected` 一次，
    ///   否则每帧强制选中会让用户点不动其他 Tab。这是**Tab 栏自身的 UI 状态**，不属于宿主。
    uint64_t m_lastSyncedTabId = 0;
};

} // namespace EditorViewports
