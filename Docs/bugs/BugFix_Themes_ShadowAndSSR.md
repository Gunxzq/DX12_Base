# 主题归并 · 阴影与 SSR

> **2026-12-05 文档整理**：41 份独立记录归并为 6 份（本文件是其中之一）。原文在 `archived/`。
> 现行文档：`architecture/culling/S7_ShadowCulling.md`、`architecture/rendering/HzbChainModel.md`、
> `architecture/rendering/TemporalAA.md`；SSR 现状与待办见 `todos/TODO.md`「专项 1 · SSR」。

| 原文 | 问题 | 结论 / 关键点 |
|:--|:--|:--|
| [archived/BugFix_ShadowBuilderSegment_20261203.md](archived/BugFix_ShadowBuilderSegment_20261203.md) | 阴影恢复独立渲染项/构建器段 | 阴影必须走独立构建器段（每几何一条整索引区间命令）；含方向光采样侧偏置修正与 §3.6 的 `register(bN)` 裸全局根因 |
| [archived/BugFix_ShadowMap_SubMeshSplit_StaticArgs.md](archived/BugFix_ShadowMap_SubMeshSplit_StaticArgs.md) | 阴影贴图子网格割裂 | 阴影桶段的**静态字段**误用了主视口子网格区间（段身份没跟随构建器） |
| [archived/BugFix_SSR_WaterGrayAndTrace_20261130.md](archived/BugFix_SSR_WaterGrayAndTrace_20261130.md) | 水面全灰 + 反射图斑马纹 + 反射拉伸 | 三症状五根因；水面 SSR 现仍 `#if 0` 停用（需按阶段 C 重做） |
| [archived/ShadowDirectDiag_20261202.md](archived/ShadowDirectDiag_20261202.md) | 阴影直绘诊断模式 | 排查手段留档（2026-12-03 已移除方法论/"已删除日志"相关章节） |

---

**现状注记（2026-12-05）**：阴影频闪根因（裸全局 `register(bN)` 被编进 `$Globals`→b0）已成为
`.atomcode.md` **规则 32**；方向光阴影盒跟随相机的实现与验收项见 `todos/TODO.md`「专项 2 · 阴影」。
