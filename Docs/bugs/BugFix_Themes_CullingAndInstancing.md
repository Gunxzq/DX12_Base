# 主题归并 · 剔除与实例化

> **2026-12-05 文档整理**：41 份独立记录归并为 6 份（本文件是其中之一）。原文在 `archived/`，本表只做定位。
> 现行约束：`Docs/architecture/culling/`（S1~S7 + PerViewResources）与 `API_Constraints.md`。

| 原文 | 问题 | 结论 / 关键点 |
|:--|:--|:--|
| [archived/BugFix_InstanceCulling_CullParamsCBV_HandleInvalid.md](archived/BugFix_InstanceCulling_CullParamsCBV_HandleInvalid.md) | GBV #961 / 剔除从未执行 | `CullParams` CBV 句柄悬垂；缓冲容量必须 ≥ `sizeof` 且 16B 对齐（→ 规则 13 补充 / 33） |
| [archived/BugFix_L2c_InstanceCulling_ContentCorruption.md](archived/BugFix_L2c_InstanceCulling_ContentCorruption.md) | L2c 实例剔除绘制错乱 | 完整排查链（CPU 侧全链路已验证正常，剩余疑点收窄到 GPU 内读取/布局错位）；结论与证据见原文 |
| [archived/BugFix_ECS_CollectFromECS_SceneFilter.md](archived/BugFix_ECS_CollectFromECS_SceneFilter.md) | 光源收集与多 Tab 场景混串 | 曾是"按 sceneId 过滤"的修复；**⚠️ 现状注记（2026-12-05）**：`SceneTagComponent` 与 sceneId 过滤已随"每会话一个 World"整体退役，本记录转为历史 |
| [archived/BugFix_PerViewResources_20261202.md](archived/BugFix_PerViewResources_20261202.md) | 多视口阴影闪烁 / 错乱 | 每视口独立资源与独立描述符槽（→ `architecture/culling/PerViewResources.md`、规则 30） |
| [archived/BugFix_FrameSync_BucketMapSegmentDiscontinuity.md](archived/BugFix_FrameSync_BucketMapSegmentDiscontinuity.md) | 桶归属错乱 + 渲染位置错乱 | FrameSync 的 bucketMap 段必须连续 |
| [archived/BugFix_BucketMeta_NonZeroRegionOverlap.md](archived/BugFix_BucketMeta_NonZeroRegionOverlap.md) | CS 非零桶区覆盖桶偏移表 | `gBucketMeta` 布局冲突（结构字段与偏移表共用区域） |
| [archived/BugFix_GPUInstanceData_SRV_StrideAlignment.md](archived/BugFix_GPUInstanceData_SRV_StrideAlignment.md) | 剔除全灭 / 频闪 | SRV `StructureByteStride` 与 HLSL 结构体布局必须逐字节一致 |
| [archived/BugFix_Refactor_CullingRegression_20261102.md](archived/BugFix_Refactor_CullingRegression_20261102.md) | 剔除重构后的重大回归 | 三个独立根因：视锥生命周期 / 分发线程组数 / 跨界结构布局 |
| [archived/BugFix_HZB_NDC_UV_YFlip.md](archived/BugFix_HZB_NDC_UV_YFlip.md) | 上半/下半屏恒定被剔 + 远处散落块 | HZB 的 NDC→UV 缺 Y 轴翻转 |
| [archived/BugFix_ReflectionProbe_ResizeTDR.md](archived/BugFix_ReflectionProbe_ResizeTDR.md) | 窗口缩放引发 GPU TDR | 反射探针系统在 resize 路径上的资源重建问题 |

---

**延伸阅读**：`architecture/culling/S5_HZBOcclusion.md`、`S7_ShadowCulling.md`、`PerViewResources.md`；
"CPU 写 / GPU 读"与多消费方槽位陷阱见规则 28。
