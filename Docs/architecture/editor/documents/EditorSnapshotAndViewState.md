# 编辑器状态分层与快照（Snapshot / ViewState / EditContext）

> 日期：2026-12-06　状态：**设计定案，未实施**（代码改动暂停）
> 关系：`EditorDocumentModel.md`（会话 / 文档）、`FileOpenAndSessionRouting.md`（统一打开入口）、
> `../viewports/EditorAbstraction.md`（文档 / 视图分离，规划中）、`AssetPipeline.md`（产物 ↔ 描述双向管线）。
> 触发：①多 Tab 恢复到底要存什么；②大场景"每次进入不在上次位置"；③产物可序列化后，
> "快照"该存什么、存哪里——结论是它**不只对场景编辑器有效**，需要一套泛化口径。

---

## 一、先拆词：四件事长期被揉在一起

| 术语 | 定义 | 生命周期 | 进资产文件？ |
|:--|:--|:--|:--:|
| **文档内容** Document Content | 可序列化的资产内容（`.scene` 描述 / 编排产物 / 未来 `.character`、文本等） | 跟随文件 | ✅ 它就是资产 |
| **会话运行态** Session Runtime | 打开期间才有：`ECS::World`、`WorldEnvironmentData`、资产上下文（dependencies/materials/baseURL） | 打开 → 关闭 | ❌ |
| **视图状态** View State | per-view 的 UI 状态：相机位姿、视角模式（透视/正交/2D）、选中、大纲展开、过滤器 | 视图存在期（可选落盘） | ❌ |
| **编辑上下文 / 书签** Edit Context / Bookmark | 显式的"工作区"：相机 + 选中 + **加载范围/分区** + 数据层等 | 显式创建，长期 | ⚠️ 少量、有意图时可作为**独立资产**共享 |
| **用户偏好** User Settings | 跨项目：相机速度、默认 FOV、面板布局、快捷键 | 跨项目 | ❌（用户目录） |

现状问题：编辑器的 `EditorSnapshot` 把这五层揉成一个结构（`entityDescs` / `geoMap` / `fog` / `weather` / `hdr` /
`cameraPosition` / `parentMap` / `selectedEntity` 混存），于是：文档内容双份、保存资产被迫携带 UI 状态、
"每 Tab 一个相机"在多视口下不够用。

## 二、存放策略：业界共识与理由

| 类别 | 放哪 | 依据 |
|:--|:--|:--|
| 自动"上次位置"（高频、无意图） | **编辑器元数据目录**，按资产路径分文件 | Godot：`editstate` 存在编辑器元数据目录，明确用于"切 Tab 恢复"；Unity：SceneView 相机在 `Library/LastSceneManagerSetup.txt`、布局在 `UserSettings/Layouts/*.dwlt`，**都不在场景文件** |
| 显式书签 / 工作区（少量、有意图、可共享） | **独立资产** | UE：World Bookmark 是资产（相机 + 已加载区域 + Data Layer + Actor 上下文），可走源码管理；而"收藏 / 最近使用"放用户设置 |
| 文档内容 | 资产文件 | 三家一致 |
| 用户偏好 / 布局 | **用户目录** | UE `Saved/Config/.../EditorPerProjectUserSettings.ini`；Godot `editor_layout.cfg` |

**反例证据**：Godot 早期把视图位置写进场景文件，后来**因版本控制噪声移除**（issue #5713，维护者明确
"应放用户目录，不要放项目文件"）；Blender 把 workspace/screen 写进 `.blend`，代价是文件膨胀、
UI 状态随文件传播、协作噪声。

一句话：**自动 UI 状态进资产 = VCS 噪声 + 契约污染**；能进资产的只有"少量、显式、有意图"的书签。

## 三、泛化模型（对所有编辑器成立，不限场景）

```
EditorDocument（身份 = 文档路径）
├── content    : 可序列化内容      // 各编辑器自定：SceneDescription / CharacterDescription / 文本…
├── runtime    : 会话运行态        // World + Environment + 资产上下文（非拥有、不落盘）
├── editState  : 文档级可持久状态  // 可选：editstate.json，按文档路径
└── views[]    : ViewState         // per-view：相机 / 模式 / 选中 / 展开 / 过滤
UserSettings（全局）: 偏好 + 布局
```

硬约束：

1. **身份键 = 文档路径 + 视图 id**，禁止用 Tab 索引（Tab 会重排、视图会拆合、同文档可能开多窗口）。
2. **视图状态永不进文档内容**；多视口 = `views[]` 多条目，加视口不重构类型。
3. **视图状态只存"输入性参数"**：不存运行时分配（如 `viewBit` / `hzbIndex`）、不存 GPU 句柄。
4. **布局 / 偏好与文档 editState 分开**（Godot 的 `editstate` vs `editor_layout.cfg` 就是这条）。

## 四、大场景：位置必须和"加载什么"一起恢复

大场景的进入成本 = **定位** + **装配/加载**，相机只解决前者。UE 的做法值得整段借鉴：

- World Bookmark = 相机 + **已加载的 World Partition 区域** + Location Volumes + Data Layers + Actor 上下文；
- **Default Bookmark**：该关卡每次打开时自动应用（团队共享）；个人收藏/最近使用进用户设置；
- 编辑器还默认"**重载上次保存时已加载的区域**"（`Disable Loading Of Last Loaded Regions` 可关）。

落到本项目（City4：15.5k 实体、17.6 MB JSON、18 几何 / 19 纹理，零骨架零剪辑）：

| 层 | 内容 | 存放 | 对应 UE |
|:--|:--|:--|:--|
| 场景默认视角 | 推荐工作区相机（可选） | 团队共享：独立资产 / 场景 sidecar | Default Bookmark |
| 个人上次位置 | 上次相机 + 视角模式 | 编辑器元数据 `editstate.json`（按场景路径） | 用户设置 |
| 显式书签 | 若干命名位置（含选中/展开） | 先个人侧，需要共享再升级为资产 | World Bookmark |
| **加载范围** | 按目标相机推导所需区块（已有 `blockConfig` 雏形） | 由加载器消费 | loaded regions |

**明确一点**：相机持久化**不是**加载优化手段；大场景的进入成本要靠分区/流式（按位置优先构建所需区块），
相机只是让"回到哪个位置"这件事有人记得。

## 五、序列化边界

1. **复用资产层 JSON**：文档内容走 `.scene` / `SceneLoader::SaveToJSON`，不另写一套 `to_json`
   （避免与"四端一致"规则冲突：`EntityDesc` 的 `to_json` 与 `SceneLoader::ParseEntity` 是既有权威对）。
2. **句柄绝不落盘**：`GeometryHandle` / `MaterialHandle` / `SkeletonHandle` / `ClipHandle` / `GpuResourceHandle`
   都是会话内 `{index, generation}` 索引，跨会话无意义且会静默指向错误资产。
3. **环境归会话**（`WorldEnvironmentData`），不重复存进快照。
4. **`precomputed` 不进会话**：它是"保存时重算"的烘焙缓存。
5. **版本号 + 缺键容错**（`.atomcode.md` 规则 31）：editstate / 书签的结构会长期演进，
   旧文件不能整份失效。
6. 旧格式不兼容时**显式作废**（本项目：`Content/Cache/Editor/*.snapshot.json` 于 2026-12-06 起作废）。

## 六、本项目的现状映射（**2026-12-06 清理已完成**）

旧快照系统（`EditorSnapshot` + `.snapshot.json` 磁盘缓存）已删除，会话状态改为分层 `SceneSessionData`：

| 旧字段 | 去向 |
|:--|:--|
| `environment` / `skybox` / `fog` / `weather` / `hdr` / skybox 两个句柄 | ✅ 会话 `environment`（`WorldEnvironmentData`），会话状态只留 `hasSkybox` / `hasEnvironment` 判定位 |
| `entityDescs` / `blockConfig` / `worldConfig` / `geoMap` / `matMap` | ✅ 产物 `data`（`Construct::SceneConstructData`）；`geoMap`/`matMap` 仅作运行时句柄镜像 |
| `dependencies` / `materials` / `baseURL` | ✅ 会话 `SceneSessionData` 的资产上下文字段（导出 `.scene` 用） |
| `lightDescs` | ✅ 删除：光源从 `data.entities[].components.light` 派生（`ApplyTabState` 重建时现算） |
| `cameraPosition` / `cameraForward` / `selectedEntity` / `parentMap` | ✅ 保留为会话内存视图状态（`HasCamera()` 判有效性） |
| `SaveTo` / `LoadFrom`（`.snapshot.json`） | ✅ 删除：序列化只走资产层（`SceneLoader` + 产物 ↔ `SceneDescription` 双向） |

**仍待做（序列化侧）**：产物 → `SceneDescription` 的反向转换（按定案放 `SceneTaskOrchestrator`，与 `Load()` 对称）；
当前 `ExportToDescription` 用「产物 `data.entities` + 会话资产上下文」组装，尚未经过编排器的统一反向转换。
产物 → 描述的反向转换由**编排器**承担，`sourceMeta`（资产上下文）由会话提供，环境用
`ToSceneEnvironment(session.environment)` 回填。

## 七、反模式清单（以后不要再犯）

- ❌ 把视图状态（相机 / 选中 / 展开）写进 `.scene` 等资产文件。
- ❌ 用 Tab 索引 / Tab 顺序作为状态身份。
- ❌ 把 GPU 句柄写进任何落盘结构。
- ❌ 用一个结构同时承担"内容 + 视图 + 偏好"。
- ❌ 把"记住上次相机位置"当成大场景加载优化（那是分区/流式的事）。
- ❌ 为快照另写一套 JSON 序列化，绕过资产层的权威实现。
