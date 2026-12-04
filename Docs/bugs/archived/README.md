# bugs/archived — 原始 BugFix 记录

**归档时间**：2026-12-05（文档整理）。

本目录保存 `Docs/bugs/` 原有的 **41 份独立记录**（含 `BUGS.md` 旧索引、`Recap_*` 复盘、`ShadowDirectDiag_*`、
`terrain_debug.md` 等非 `BugFix_` 命名的记录）。原文**未做任何删改**。

为什么归档：

- 原目录 41 份文件彼此重叠（同一主题 3~5 份），检索成本高、且部分结论已被后续架构演进取代；
- 现在按主题归并为 6 份索引文档（上一级目录的 `BugFix_Themes_*.md`），表格里给出
  **问题 + 一句话结论 + 原文链接**；细节仍以本目录原文为准。

6 份主题索引：

| 主题 | 覆盖内容 |
|:--|:--|
| `../BugFix_Themes_RenderingPipeline.md` | 渲染管线 / PSO / 根签名 / 描述符 / RTV / 资源状态 / 地形形变 |
| `../BugFix_Themes_CullingAndInstancing.md` | 剔除 / 实例化 / 合批 / 多视口 / HZB / 反射探针 resize |
| `../BugFix_Themes_ShadowAndSSR.md` | 阴影构建器段 / 阴影子网格割裂 / SSR 水面与描迹 / 直绘诊断 |
| `../BugFix_Themes_Editor.md` | 编辑器主循环 / CommandList / 大纲脏状态 / 拾取 / Gizmo / 输入 / Tab 切换 |
| `../BugFix_Themes_Assets.md` | FBX 导入导出 / 光源 Desc 序列化四端一致 |
| `../BugFix_Themes_InfraAndRecap.md` | 分配器与 EnTT 修复 / 跨阶段问题链复盘 / 旧索引 |

**新增 bug 的流程**：① 写原始记录进本目录（命名 `BugFix_<简述>[_日期].md`）；
② 在对应 `BugFix_Themes_*` 表格里加一行（问题 + 一句话结论 + 链接）。
