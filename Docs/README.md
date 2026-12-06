# Docs 文档索引

> **整理日期：2026-12-05（以当前代码现状为准）**
> 结构原则：`architecture/` 只放**现状 + 后续功能方向**；被推翻的旧方向与排查记录进 `bugs/`；
> 时点快照 / 外部目标分析 / 散笔记一律**归档**（不删除，只移动 + 标注）。
> **待办只有一份**：[`todos/TODO.md`](todos/TODO.md)。整理规矩见文末「使用原则」。

---

## 🚀 快速定位

| 要找的东西 | 去看 |
|:--|:--|
| 引擎分层与总体结构 | `architecture/core/EngineOverview.md`、`DirectoryStructure.md`、`EngineConstraints.md` |
| **资源管线四角色（Loader → 编排器 → AssetManager → 装配）** | **`architecture/assets/AssetPipeline.md`**（2026-12-06 现状） |
| 渲染管线五层模型 / 材质槽 / 桶 | `architecture/rendering/RenderPipelineSpecification.md`、`SubMeshMaterialSlots.md` |
| 剔除（空间索引 / HZB / 阴影段） | `architecture/culling/CullingPipeline.md` + `S1` / `S5` / `S7` |
| 编辑器（会话 / 打开服务 / 面板 / 拾取） | **`architecture/editor/documents/FileOpenAndSessionRouting.md`**（统一入口规范）、`EditorDocumentModel.md`、`EditorPanelSystem.md`、`Picking.md` |
| 资产体系（标准与定义 / 复合资产展开） | **`architecture/assets/AssetDefinition.md`**（总纲）、`AssetPipeline.md`、`CompositeAssetExpansion.md` |
| 某个 bug 的根因 | `bugs/BugFix_Themes_*.md` → 原文在 `bugs/archived/` |
| 现在该做什么 | `todos/TODO.md` |
| 硬性约束（D3D12 / API 规则） | `API_Constraints.md` + 仓库根 `.atomcode.md` |

---

## 📐 architecture/ — 架构现状与功能方向

### core/ — 基础设施（16 份）

`EngineOverview` · `EngineConstraints` · `DirectoryStructure` · `InitializationOrder` · `Frame` ·
`EngineMonitor` · `EventSystemAndDataLayer` ·
`GeneratorDispatchAndDataPool` · `ProjectConfigSystem` · `config` ·
`ConfigSystem` · `MemoryAllocStrategy` · `TimerManager` · `InputSystem` · `PhysicsAndParallelCaches` ·
`CallbackTokenPattern`

### rendering/ — 渲染管线（40 份）

- **主文档**：`RenderPipelineSpecification`（五层模型）· `SubMeshMaterialSlots`（材质槽约定）·
  `RendererDataDriven` · `PipelineLayer` · `PipelineStateLifecycle` · `ReversedZMigration` ·
  `FormatConsistency` · `SceneRenderingFlow` · `RenderDataAccess` · `WindowFrameResources` ·
  `FrameResourceManager` · `ThreePassCompact` · `BlockBaking` · `StaticEntityPersistentBuffer`
- **特性**：`HdrPipeline` · `TemporalAA` · `AmbientOcclusion` · `Reflection` · `HzbChainModel` ·
  `FogSystem` · `EnvironmentLayer` · `WaterSystemArchitecture` · `LOD` · `BillboardSystemArchitecture` ·
  `ProceduralGeometryPipeline` · `AdaptiveFarPlane` · `PipelineWarmup`（预热与首帧稳定）·
  `SkinnedAnimation`（运行时骨骼动画 System/Builder/Renderer）· `AnimationBindingAndSharing`（`.anim` 句柄绑定与共享·设计草案）·
  `shadow` · `pass`
- **性能 / 数据**：`EngineCoreFixedOverhead` · `AdaptivePerformance`
- **储备与技术笔记（2026-12-05 并入）**：`VfxRoadmap` · `ScreenSpaceDistortion` · `VoxelShadingLook` ·
  `WaterRenderingTechniques` · `InstanceDataMaterials` · `TextureArrayVsMaterialArray`

### world/culling/ — 剔除（7 份）

`README`（阶段图 S1~S7 + 文件映射）· `CullingBlueprint`（S0 蓝图）· `CullingPipeline`（总览）·
`S1_SpatialCulling` · `S5_HZBOcclusion` · `S7_ShadowCulling` · `PerViewResources`（多视口资源隔离）

### assets/ — 资产体系（5 份 + `animation/` 子目录 3 份）

**`AssetDefinition`（标准与定义总纲，建议首读）** · **`AssetPipeline`（管线四角色流程）** ·
`CompositeAssetExpansion`（展开发生在哪 / 任务归谁）· `AssetSpecification`（各原子格式字段级规范）·
`AssetPathResolution`（路径解析口径）

**`animation/` 子目录 = 动画/骨骼/角色的资产设计 + 转 ECS 形态**：
`CharacterAsset`（`.bone`/`.character`/`.anim` 格式 + 装配映射 → ECS）· `AnimationAsset`（`.anim` 格式与转换）·
`SkeletalMeshAssetPipeline`（dxmesh 子网格 + Blender→AssetTool→引擎管线 + 挂点）
> 运行时实现（骨骼动画 System / 句柄绑定与共享）已移到 `rendering/`；编辑器侧动画视口在 `editor/`。

> **2026-12-06 删并记录**：`AssetArchitecture` / `AssetFormatStrategy` / `AssetLoaderImprovement` /
> `AssetPreviewSystem` / `AssetTypeDefinition` / `ResourceManager` / `TexGeoMat` 七份已删除（内容已收口到上述主体，
> 或属已失效/已拆除方向）；角色与骨骼相关的两份已移入 `animation/`。需要原文用 git 回顾。

### world/scene/ — 场景与实体（12 份）

**`SceneDataAndController`（数据/控制分离 · 设计草案）** ·
**`WorldControllerAndAssembler`（世界控制器唯一实例 + 装配器迁出 · 设计草案）** ·
**`WorldDataLayering`（World ⊃ Background / Scene / Character 数据分层 · 设计草案）** ·
`SceneFileAndLoading` · `SceneManager` ·
`SceneWorldIsolation`（每会话 World）· `SceneIsolation` · `SceneStateMachine` ·
`World` · `RelationshipModel` · `EntityTemplates` · `PrefabAndGenerator`

### editor/ — 编辑器（15 份，按能力分子目录）

`Editor`（编辑器总览）

- **`documents/`（5）**：`EditorDocumentModel`（会话 + 打开服务）· **`FileOpenAndSessionRouting`（统一打开入口与会话路由 · 规范）** ·
  **`EditorSnapshotAndViewState`（状态分层 / 快照边界）** · `SnapshotSystem`（工作区→暂存→提交 的版本化事务） · `SceneSnapshot`（场景快照）
- **`panels/`（4）**：`EditorPanelSystem`（面板体系）· `ComponentEditorSystem`（属性卡）· `EnvironmentPanel` · `IconResourceManager`
- **`viewports/`（4）**：`EditorAbstraction`（编辑器抽象 / 视口位置化）· `ViewportToolbar` · `Picking`（筛选与更新分离） · `AnimationViewport`
- **`debug/`（1）**：`SingleFrameStep`（单帧步进调试）

> 2026-12-06 迁移：`SingleFrameStep`（原 `core/`）、`SnapshotSystem`（原 `core/`）、`SceneSnapshot`（原 `world/scene/`）按"编辑器能力"归入此处；
> `EngineMonitor`（自述为 CORE 只读监控）与 `WireframeDebugDraw`（渲染器实现）留在原处。

---

## 🐛 bugs/ — 主题化 Bug 记录（6 份索引 + 原文归档）

| 主题索引 | 覆盖 |
|:--|:--|
| `bugs/BugFix_Themes_RenderingPipeline.md` | 渲染管线 / PSO / 根签名 / 描述符 / RTV / 资源状态 / 地形 |
| `bugs/BugFix_Themes_CullingAndInstancing.md` | 剔除 / 实例化 / 合批 / 多视口 / HZB / 反射探针 |
| `bugs/BugFix_Themes_ShadowAndSSR.md` | 阴影构建器段 / 子网格割裂 / SSR 水面与描迹 / 直绘诊断 |
| `bugs/BugFix_Themes_Editor.md` | 编辑器主循环 / CommandList / 大纲 / 拾取 / Gizmo / 输入 / Tab |
| `bugs/BugFix_Themes_Assets.md` | FBX 导入导出 / 光源 Desc 四端一致 |
| `bugs/BugFix_Themes_InfraAndRecap.md` | 分配器与 EnTT / 跨阶段问题链复盘 / 旧索引 |

原文（41 份，未删改）：`bugs/archived/`。新增 bug 的流程见 `bugs/archived/README.md`。

---

## ✅ todos/ — 待办（唯一入口）

- [`todos/TODO.md`](todos/TODO.md) —— **唯一活跃待办**：P0 正确性 / P1 性能 / P2 架构债 / P3 功能储备 +
  四个专项（SSR、阴影、公告牌、视口聚合器）+ 已关闭清单。
- `todos/archived/` —— 16 份历史待办（本轮 10 份并入 `TODO.md` 后归档，顶部均有"已并入"注记）。

---

## 🗄️ 归档区（历史只读，不删除）

| 目录 | 内容 |
|:--|:--|
| `snapshots/archived/` | 19 份时点快照（渲染管线 / GPU Driven / 阴影 / SSR / 容器化等阶段记录） |
| `notes/archived/` | `P2P.md`（P2P / CS 架构讨论）、`book.md`（参考书单）；其余 8 份笔记已归入 `architecture/` 对应主题 |
| `targets/archived/UKW_PowerUpKit/` | 9 份外部项目（UKW PowerUpKit）资产格式与管线分析 |
| `bugs/archived/` | 41 份原始 BugFix 记录（含旧 `BUGS.md` 索引） |
| `todos/archived/` | 16 份历史待办 |

`tools/AssetTool.md` —— 资产工具链说明（仍有效）。

---

## 📌 使用原则

1. **以现状为准**：`architecture/` 的文档与代码冲突时，**以代码为准**，就地加带日期的状态注记
   （例：`> 现状（YYYY-MM-DD，以代码为准）：…`）；不要留下"看着像现状其实是历史"的正文。
2. **错误方向进 `bugs/`**：被推翻的方案、失败的排查链、作废的数据形态，记到
   `bugs/BugFix_Themes_*` 表格 + `bugs/archived/` 原文，正文用 ❌ / ⚠️ 标明。
3. **功能方向进 `architecture/`**：尚未实施的特效 / 优化 / 架构改进写在对应主题文档里（可标"储备"），
   不另开散文件。
4. **待办唯一**：只维护 `todos/TODO.md`；专项细节链接到归档原文，不在 TODO 里复制长文。
5. **整理不删内容**：历史记录一律"移动 + 标注状态"，不用删除来制造整洁。
