# 主题归并 · 基础设施与跨阶段复盘

> **2026-12-05 文档整理**：41 份独立记录归并为 6 份（本文件是其中之一）。原文在 `archived/`。

| 原文 | 问题 | 结论 / 关键点 |
|:--|:--|:--|
| [archived/AllocatorAndEnttFixes.md](archived/AllocatorAndEnttFixes.md) | 重构期间的关键 bug 集合（分配器 / EnTT 相关） | 供后续排查参考的修复记录，逐条见原文 |
| [archived/Recap_PhysicsToAnimationDisplay_20261204.md](archived/Recap_PhysicsToAnimationDisplay_20261204.md) | 物理接入 → 剔除 → 编辑器文档化/容器化 → 渲染管线 → 资产管线 → 动画数据源的**跨阶段问题链**复盘 | 用于识别"同一类根因在不同子系统重复出现"的模式，逐条见原文 |
| [archived/BUGS.md](archived/BUGS.md) | 旧 Bug 目录索引（命名规范 `BugFix_<简述>.md`） | 索引职能已由本轮 6 份主题文档接管；命名规范仍有效 |

---

**现状**：Bug 记录的组织方式自 2026-12-05 起为 —— `Docs/bugs/BugFix_Themes_*.md`（6 份主题索引）
+ `Docs/bugs/archived/`（全部原始记录，只增不删）。新增 bug 时：先按主题落到对应
`BugFix_Themes_*` 表格，再写一份原始记录进 `archived/`。
