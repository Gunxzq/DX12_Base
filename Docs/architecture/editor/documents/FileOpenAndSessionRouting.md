# 文件打开统一入口与会话路由（规范）

> **建档：2026-12-05　定位：规范（normative）——本文是"打开文件"这件事的唯一口径，与代码冲突时先改代码或先改本文，不允许两套并存。**
> 适用：编辑器内一切"打开文件 / 资源"的行为（双击、拖放、菜单、脚本、历史会话恢复）。
> 关联：`EditorDocumentModel.md`（会话与文档模型）、`../panels/EditorPanelSystem.md`（面板容器）、
> `../viewports/EditorAbstraction.md`（编辑器/视口抽象）、`AssetPipeline.md`（构建与装配链路）。

---

## 一、定案（一句话）

**"打开一个文件" = 创建一个会话；会话经统一入口与统一分发，落到"对应编辑器 + 对应视口"。**
没有任何旁路：不允许绕过统一入口直接建资源、直接建会话、直接装配实体。
**范围包含场景（`.scene` / `.json`）**——资源浏览器双击场景时同样只能把路径交给 `Open`，
解析与 `LoadScene` 由 `SceneEditor` 注册的 handler 执行（见 R9）。

理由：会话承载三件必须唯一的东西 —— **归属（ownerSessionId）**、**自己的 World/SceneManager**、
**生命周期（打开/激活/关闭）**。任何旁路都会让这三件中的至少一件失去唯一来源，出现"实体在却无人认领"
"关不掉""装到别人的 World""重复打开"这类问题（都真实发生过，见 §五）。

## 二、三层职责（现状实现）

| 层 | 类 | 职责 | **不负责** |
|:--|:--|:--|:--|
| **① 入口与分派** | `EditorDocs::DocumentOpenService`（由 `EditorDocumentManager` 门面暴露） | `Open(path)`：查扩展名 handler、去重、**入队**；帧同步点 `ProcessPendingOpens()`；`OpenImmediate`：建会话 → 调 handler 的 `parse` → `build` → 激活；失败**回滚会话** | 不解析文件内容、不加载资源、不认识资产类型 |
| **② 会话** | `EditorDocs::SessionRegistry` | 会话表（`EditorSession`）；每会话成对创建 `World` + `SceneManager`；`Activate` 只切 `GameContext::SceneMgr` 引用；`OnEntitiesBuilt` 归属登记；`DespawnPreview` 卸载 | 不解析、不建资源、不认识编排器 |
| **③ 编辑器 + 视口** | `IEditor` 实现（`SceneEditor` / `CharacterEditor` / `TextEditor`）+ `Viewports/` | 注册自己文件类型的 handler；`IEditor::Viewport()` 声明中区介质（`ViewportKind::Scene3D / Text / None`）；注入大纲/属性卡内容 | 不建会话、不排队 |

一次打开的实际链路：

```
双击/拖放 → AssetBrowser::m_onOpenDocument（Editor.cpp:593）
  → EditorDocumentManager::Open            ← 唯一入口（只入队，不建资源）
  → [帧同步点] ProcessPendingOpens()       ← Editor 每帧 Immediate 回调早期
  → DocumentOpenService::OpenImmediate：
        SessionRegistry::CreateSession(kind, absPath, displayName)   // 会话 + 自己的 World/SceneManager
        handler.parse(session)               // 纯 CPU：文件 → 会话上的中间表示
        handler.build(session)               // 帧同步点内提交构建（编排器 → 依赖批 → 事件）
        SessionRegistry::Activate(id)        // 切全局 SceneMgr 引用；容器按会话填充
  → 构建完成事件（GeneratorTaskCompleteEvent，payload = genType<<32|ticket）
  → 对应编辑器的 system 消费 → 会话自己的 Registry 装配 → SessionRegistry::OnEntitiesBuilt 回报归属
```

> **[2026-12-05 状态注记] 延迟激活（LIFO + 就绪自动切）已当日回退 —— 现行口径 = 打开不激活**
>
> **[2026-12-06 口径更新 · 已落地]** 上面这条"打开不激活"的**判据已收窄**：
> `DocumentOpenService::OpenImmediate` 现在 **"当前没有活跃会话 → 自动激活"**（首次打开 / 全部关闭后再打开），
> 已有活跃会话时仍不自动切换（不抢用户当前视图，保留 12-05 的稳定性收益）；
> 配套 `SceneEditor::SyncActiveSessionFromHost` 把宿主激活同步到场景侧记账（否则 `ActiveSceneIndex()` 恒无效）。
> 同批**删除默认场景**：`LoadDefaultSceneDescription` / `GetDefaultSceneDescription` / `SwitchScene` 连体删除，
> 定案 = **加载什么文件就是什么内容**；未打开文件时管线开关为 false，各渲染系统在 Acquire 前早退。
>
> - **现状**：上链路的第 4 步（`Activate(id)`）**已移除**：`OpenImmediate` 只创建会话、不激活，Tab 随之出现，切换完全由用户点击触发（`ViewportTabBar` → `EditorUI::ActivateSession` → 按 `kind` 分发）。"已打开同一文件 → 置前"的分支仍保留 `Activate`（那是用户明确的切换意图）。
> - **失败（保留的改良）**：`SessionRegistry::NotifySessionFailed` → `Editor::DrawOpenFailedPopup` 弹窗一次 + `EraseSession` 销毁失败会话（Tab 一并消失，视口留在原会话）。三条失败路径均已接线：`DocumentOpenService`（parse/build 被拒）、`CharacterEditor::OnConstructComplete`、`SceneEditor` 加载失败回调。
> - **回退原因**：延迟激活把"激活"从打开路径挪到完成路径，引入挂起意图与"何时切"的时序，实测 **Tab 切换不可用/不稳定**。按"先收敛到简单行为"的要求，回到"打开不激活 + 用户点击切换"，把稳定性拉到已知水平。
> - **已知代价**：打开文件的 Tab **不会自动选中**，需用户点一下；首个文件打开后、点击前视口保持 `Idle`（清屏色，无 UI 提示）。
> - **[2026-12-06 实测补充 + 口径修正] 场景会话的代价与修法**：未激活时 `WorldController` 未绑 World，
>   `EditorBuilderUpload` 取 `GetRegistry()` 得 `nullptr` 后直接返回（`EditorRenderBuilderSystems.cpp:80-83`）
>   → **桶不分发、无绘制、剔除数据恒 0**；同时编排器的环境产物当时**算了就丢**（`MakeEnvironmentKey` 零调用点）
>   → `ApplyTabState` 报 `skybox=false`、`SkyboxManager` 永远 invalid（单次运行 1208 条告警）。
>   **修法（当轮已落地，待编译验证）**：①激活判据收窄为"**当前无活跃会话 → 自动激活**"（已有活跃会话仍不抢视图）
>   + `SceneEditor::SyncActiveSessionFromHost` 同步场景侧记账；②环境产物按同一票号入库并由
>   `SceneEditor::OnConstructEvent` 写进归属会话 `environment`。
>   另：`[SpatialHashGrid] Build: entities=1` **不是缺口**（块实体入格 + 成员展开，设计如此）。
>   详见 `EditorDocumentModel.md §7.4`。
> - 被回退的方案（挂起意图 `RequestActivation` / 就绪兑现 `NotifySessionReady` / 挂起会话的不透明遮罩）保留为历史记录，代码中已移除；`ViewportTabBar` 的加载层恢复为"活跃场景 Tab + 尚无内容"的原口径。

## 三、硬性契约（R1~R8，违反即视为缺陷）

| # | 契约 |
|:--|:--|
| **R1** | 一切"打开文件"必须走 `EditorDocumentManager::Open`（→ `DocumentOpenService`）。**禁止**在 UI/渲染相位里直接 `AssetManager::Load*`、直接 `CreateSession`、直接装配实体。 |
| **R2** | 每次打开 = **一个会话**（`EditorSession`：`id` / `kind` / `path` / `displayName` / 自己的 `World` / `SceneManager`）。`session.id` 是本次构建的 `ownerSessionId`，贯穿"会话 → 编排器 → 产物 → 事件 → 装配 → 归属回报"全程。 |
| **R3** | handler 必须**两段式**：`parse`（纯 CPU，不建 GPU 资源、不提交构建）→ `build`（帧同步点内提交）。解析结果落在会话上（如 `session.asset.parsed`），**不得二次解析**。 |
| **R4** | handler **归属对应编辑器**：谁的文件谁注册（`.character` 归 `CharacterEditor`）。门面**不得**持有任何资产类型的解析/构建知识。 |
| **R5** | 会话 → 视口：由编辑器 `IEditor::Viewport()` 声明 `ViewportKind`，容器据此选中区实现（3D 视口是**单例/位置**，可被不同编辑器复用；文本走 `TextViewport`）。 |
| **R6** | 会话 → 实体：**只用会话自己的** `sceneMgr->GetRegistry()` 装配；解析不到会话即**丢弃**，禁止回退全局 `SceneMgr`（那会把实体装进别人的 World）。 |
| **R7** | 构建完成事件**同名**（`GeneratorTaskCompleteEvent`），消费方按 payload 里的 `genType` 过滤；迟到产物（会话已关 / `buildEpoch` 过期）一律丢弃并 `RemoveTypedData`。 |
| **R8** | 未注册扩展名 = **拒绝打开**（记一条"未注册的格式"日志）。不得退回旧预览体系或任何旁路渲染路径。 |
| **R9** | **所有文件都走 `Open`，没有例外（含 `.scene` / `.json` 场景）**：资源浏览器/面板只提供"路径"，**不得**自行解析（`SceneLoader`）、**不得**持有自己的编排器（如 `SceneTaskOrchestrator` 值成员）、**不得**直接提交构建。场景的 parse/build 必须注册在 `SceneEditor` 的 handler 里。 |
| **R10** | **身份去重 + 在途去重**：同一文件已打开 → `Activate` 已有会话（不再新建）；仍在 `Queued/Opening` → 忽略重复请求。路径比较一律用归一化键（`SessionRegistry::MakePathKey`：词法归一 + ASCII 小写），**不得**直接比较原始字符串。 |

## 四、会话 → 视口 → 编辑器（期望形态）

```
会话(EditorSession).kind ──► 编辑器(IEditor) ──► IEditor::Viewport() ──► 视口实现
   Scene              │        SceneEditor              Scene3D（单例）
   CharacterPreview   │        CharacterEditor          Scene3D（同一 3D 视口）
   Text               │        TextEditor               Text
   AssetPreview       │        （待重新规划）            Scene3D
```

- **视口是"位置"不是"数据"**：`Viewports/Scene3DViewport` 承载主视口渲染与相机，`TextViewport` 承载文本；
  会话只描述"内容是谁的"，视口只描述"画在哪"。
- **编辑器是策略持有者**：视口用什么渲染上下文（EditorScene / Preview）、相机模式、面板注入内容，都由编辑器声明。
- 现状补充：3D 视口渲染上下文由 `Editor` 按 `SessionKind` 决定（`Editor.cpp` 的渲染模式切换），
  这与 R5 不冲突 —— `SessionKind` 只是"哪类编辑器"的粗分类，最终仍应走 `IEditor::Viewport()`；
  容器里残留的 `SessionKind` 分支（`EditorLayout.cpp`）属于待收敛项（见 §六）。

## 五、绕过统一入口的风险（都有真实教训）

| 风险 | 后果 | 历史实例 |
|:--|:--|:--|
| UI 相位直接建资源 / 提交构建 | 命令列表与帧资源在错误相位分配 → TDR、崩溃、`COMMAND_ALLOCATOR_RESET` | `EditorDocumentModel.md` §4.5.0-b 的教训（打开必须走帧同步点） |
| 同一文件两处入口 | 两份会话/两份实体、"有时能开有时不能开" | 资产预览曾同时存在"离屏预览体系"与"会话层路径"两套入口（后者最终拆除前者） |
| 无会话直接装配 | 实体没有 `ownerSessionId` → 关会话卸不掉、清 Tab 后残留、无法聚焦/定位 | 早期预览实体靠 `SceneTagComponent` 打补丁，最终因"每会话一个 World"而整体退役 |
| 用全局 `SceneMgr` 装配 | 异步回调归来时会话已切走 → 实体装进别人的 World | 角色/预览装配曾回退全局指针，后改为"解析失败即丢弃" |
| 未注册扩展名静默走别路 | 行为不可预测、面板无对应编辑器、错误无处报 | 预览链路拆除后若再私自加载，就会重现"实体在、没有绘制/没有任何编辑器认领" |
| 跳过 `SetHeapTag` 分发 | 纹理 SRV 落在错误堆 → GBV #708 / 描述符未初始化 | 规则 17 / 27（多堆编辑器模式） |

## 六、现状与缺口（2026-12-05，以代码为准）

**已统一**

- 打开入口唯一：`AssetBrowser → EditorDocumentManager::Open → DocumentOpenService`（排队 + 帧同步点）。
- 会话唯一：`SessionRegistry` 建会话（含每会话 World/SceneManager），`Activate` 切引用。
- handler 注册归属：`.character` 在 `CharacterEditor`；`.scene` / `.json` 在 `SceneEditor`；文本在门面；预览**已整体拆除**。
- **面板不再解析任何文件**：`EditorAssetManager::OnFileDoubleClick` 只剩 `m_onOpenDocument(filePath)`
  （场景分支的 `SceneLoader` / 自有 `SceneTaskOrchestrator` / Tab 去重全部移除，2026-12-05）。
- 事件消费按 `genType` 过滤 + `buildEpoch`/登记表丢弃迟到产物。
- **身份去重（S1，2026-12-05 已实施）**：`SessionRegistry` 维护 `路径键 → sessionId` 索引
  （`MakePathKey` = 词法归一 + 小写；随 Create/Erase/Destroy/Close 同步维护），
  `DocumentOpenService::Open` 命中已打开会话时 `Activate` 置前并直接返回，**不再新建会话**。
- **在途去重 + 打开状态机（S2，2026-12-05 已实施）**：`EditorSession::OpenState{Queued, Opening, Ready, Failed}`；
  `Queued/Opening` 时重复请求被忽略；角色异步构建在提交时置 `Opening`，完成/失败/产物迟到分别落 `Ready`/`Failed`；
  打开失败日志升为 **Error**（`[Document] 打开失败（解析/构建被拒）`）。

**未收口（按风险排序）**

0. **✅ 已收口（2026-12-05）：场景 lane 已并入统一入口** ——
   `.scene` / `.json` 由 `SceneEditor::RegisterDocumentHandlers` 注册 handler
   （parse = `SceneLoader` 解析并暂存 desc；build = `SceneTaskOrchestrator::LoadScene(..., ownerSessionId = session.id)`），
   `SceneTaskOrchestrator` 由 `SceneEditor` 的值成员 `m_sceneOrchestrator` 持有（消费者处）。
   `EditorAssetManager::OnFileDoubleClick` 现在只有一行 `m_onOpenDocument(filePath)`；
   `m_sceneCtor` / `m_onSwitchScene` / `m_sceneSessionId` / `m_sceneDescSink` 与
   `SetSceneSwitcher` / `SetSceneSessionIdProvider` / `SetSceneDescriptionSink` /
   `LoadSceneDescription` / `LoadSceneFromFile` 全部删除（默认场景改走 `SceneEditor::LoadDefaultSceneDescription`）。
1. **资源加载调用未收进 handler**：`SceneEditor.cpp` 的装配实现（`ConstructEntity` 内的
   `AssetManager::Load`，用于 `.character` 复合资产展开）仍在装配期同步加载；理想形态是"加载一律由编排器/编排层发起"。
   （`AssetBrowser.cpp` 里 780~880 的直接 `AssetManager::Load` 位于 `#if 0` 的旧预览死段，不参与运行。）
2. **容器仍有 `SessionKind` 分支**：`EditorLayout.cpp:470/677` 等按 kind 直接判断，应改为向 `IEditor` 询问能力
   （`CanEdit` / `Viewport`），避免新增类型要改容器。
3. **视口路由未集中**：目前由 `Editor` 按会话切换渲染上下文与相机模式；
   `ViewportAggregator / FrameViews`（每帧视图集合、`viewBit`/`hzbIndex` 统一分配）仍是**设计储备**（见 `Docs/todos/TODO.md` 专项 4）。
4. **预览链路空窗**：`SessionKind::AssetPreview` 枚举保留但**无 handler**，双击预览类资产只记日志、不产实体；
   重新规划时按 R3/R4 注册在专门的预览编辑器，**不得**复用场景/角色的构建产物与装配实现。

## 七、新增一种"可打开文件类型"的 5 步

1. **定义了会话类型**：必要时在 `SessionKind` 增加枚举值（不要复用不相干的 kind）。
2. **对应编辑器实现 handler**：`RegisterDocumentHandlers(DocumentOpenService&)` 里 `RegisterHandler(ext, kind, parse, build)`。
   - `parse`：纯 CPU 解析，结果落 `session.asset.*`（或该类型自己的字段）；
   - `build`：帧同步点内提交构建（编排器 per-request 实例 + 登记表，参考 `CharacterEditor::BuildCharacterSession`）。
3. **编辑器声明视口与能力**：`IEditor::Viewport()` 返回合适 `ViewportKind`；`CanEdit` 决定属性卡可编辑范围。
4. **装配实现**：写在**该编辑器自己**的私有方法里（如 `CharacterEditor::Construct` / `SceneEditor::ConstructEntity`），
   **只装配自己需要的组件**，不借用别的编辑器的装配语义；**不要**再抽独立的 `xxxxAssembler` 类
   （装配是消费者行为，定义在消费者处）。
5. **回报归属**：装配完成后调 `SessionRegistry::OnEntitiesBuilt(sessionId, entities)`；
   容器/大纲/属性卡按会话填充内容（不再按扩展名或 `SessionKind` 硬编码）。

> 检查口径：如果为了实现上述任一步而需要在 `EditorLayout`/`DocumentOpenService`/`SessionRegistry`
> 里加 `if (扩展名/类型 == …)`，就说明 handler 归属错了 —— 应该回到对应编辑器里做。

---

**相关文档**：`EditorDocumentModel.md`（会话表与打开流程的原始设计记录）、`../viewports/EditorAbstraction.md`（编辑器/视口三层定案）、
`../panels/EditorPanelSystem.md`（面板与 Dock）、`AssetPipeline.md`（构建产物与事件契约）。
