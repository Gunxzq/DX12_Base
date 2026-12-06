# 主题归并 · 编辑器与输入

> **2026-12-05 文档整理**：41 份独立记录归并为 6 份（本文件是其中之一）。原文在 `archived/`。
> 现行文档：`architecture/editor/`（EditorDocumentModel / EditorPanelSystem / EditorAbstraction 等）。

| 原文 | 问题 | 结论 / 关键点 |
|:--|:--|:--|
| [archived/BugFix_Editor_CommandListDoubleRelease.md](archived/BugFix_Editor_CommandListDoubleRelease.md) | `COMMAND_LIST_SYNC` 报错 | CommandList 被**双重释放**（Acquire→Release 必须恰好一次，→ 规则 26） |
| [archived/BugFix_Editor_DoubleProcessMessages.md](archived/BugFix_Editor_DoubleProcessMessages.md) | 右键旋转失效（鼠标 Delta 丢失） | 主循环里 `ProcessMessages` 被调用两次，第二个消费者拿不到增量 |
| [archived/BugFix_Editor_StaticDirtyState_And_OutlinerIssues.md](archived/BugFix_Editor_StaticDirtyState_And_OutlinerIssues.md) | 静态脏状态 + 大纲异常清单 | 2026-08-04 会话归档的问题清单；逐条结论见原文（部分条目后续已随架构演进失效） |
| [archived/BugFix_Raycast_ViewportCoord.md](archived/BugFix_Raycast_ViewportCoord.md) | 拾取位置偏移 | 射线检测要用**视口相对坐标**，不是窗口绝对坐标 |
| [archived/BugFix_ImGuizmo_ImGuiAPIVersionMismatch.md](archived/BugFix_ImGuizmo_ImGuiAPIVersionMismatch.md) | Gizmo 崩溃 / 行为异常 | ImGuizmo 与 ImGui 版本 ABI 不匹配（两者必须同源编译） |
| [archived/BugFix_InputConfig_ModifierMouseButton.md](archived/BugFix_InputConfig_ModifierMouseButton.md) | 鼠标键的组合键不生效 | `modifier` / `requires` 只处理键盘键，鼠标键需一并纳入判定 |
| [archived/BugFix_PreviewRenderEvent_MessageDedup.md](archived/BugFix_PreviewRenderEvent_MessageDedup.md) | 预览不渲染 | 多条同类型消息被去重丢失；**⚠️ 现状注记（2026-12-05）**：资产预览链路已整体拆除（编排器/handler/sink 全删），本记录转为历史 |
| [archived/BugFix_TabSwitch_ProgrammaticFlicker.md](archived/BugFix_TabSwitch_ProgrammaticFlicker.md) | 程序化 Tab 切换频闪 | 切换路径上的状态重建与绘制时序问题，结论见原文 |

---

**延伸阅读**：`architecture/editor/documents/EditorDocumentModel.md`（会话/文档模型）、
`architecture/editor/panels/EditorPanelSystem.md`（面板体系）、`architecture/core/CallbackTokenPattern.md`（回调生命周期）。
