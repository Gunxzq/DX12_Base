#pragma once

#include "Document/EditorSession.h" // SessionKind（Tab 视图需要携带"这份内容属于哪类会话"）
#include <cstdint>
#include <string>

// ========================================================================
// EditorTab — 视口层的 Tab 视图（T1，2026-12-04）
//
// 定位：Tab 是**视口**的坐标，不是某个编辑器的私有状态。三个视口（3D / 文本 / 音频）
//   共用同一份数据源 —— 会话表（`EditorSession`），`EditorTab` 就是它的只读投影，
//   "只叫 tab 而已"：谁渲染内容由 `kind` 决定，不由 Tab 自己决定。
//
// 与 `EditorSession` 的区别（刻意保持窄）：
//   - 只带视口画 Tab 所需字段（id / 标题 / 类别 / 脏标记）
//   - **不带**任何内容状态（实体、快照、文本、句柄）—— 视口不需要，也不该看见
//   - 不可由视口创建/销毁：Tab 的生死归会话宿主，视口只读枚举 + 发起"激活/关闭"请求
//
// 为什么现在只做只读投影（T1）：先让"数据源统一"成立且零行为变化，
//   再由 T2（归属上移）/T3（切换反转）逐步把 `m_openTabs` / `m_activeTabIndex`
//   从 `SceneEditor` 搬到视口层。
// ========================================================================
struct EditorTab {
    uint64_t sessionId = 0;                          ///< 会话 id（0 = 无对应会话，仅占位）
    std::string displayName;                         ///< Tab 标题
    EditorDocs::SessionKind kind = EditorDocs::SessionKind::Unknown; ///< 内容类别（决定用哪个视口内容）
    bool dirty = false;                              ///< 未保存修改（关闭前需要确认）
};
