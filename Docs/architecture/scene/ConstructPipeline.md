# 构建管线（Loader → 编排器 → 产物 → 装配）· 现状

> **日期：2026-12-05（以当前代码为准）**。本文替代此前散落在
> `SceneFileAndLoading.md` / `AsyncPipelineResponsibilities.md` / `GeneratorDispatchAndDataPool.md`
> 里的"构造器/编排器"描述中已过时的部分（`SceneConstructor` / `CharacterConstructor` /
> `AssetPreviewConstructor` 均已不存在）。
> 历史演进：`SceneConstructor` → `SceneTaskOrchestrator`；`CharacterConstructor` 并入
> `CharacterTaskOrchestrator`（含 `Compose`）；`AssetPreviewConstructor` +
> `AssetPreviewTaskOrchestrator` **整体拆除**（2026-12-05，待重新规划）。

---

## 一、三种角色（职责边界）

| 角色 | 职责 | 现状实现 |
|:--|:--|:--|
| **Loader**（解析） | 文件 JSON → 内存模型（纯 CPU，无 GPU 资源） | `Resource::SceneLoader`（`.scene` → `SceneDescription`）、`Resource::ParseCharacterFile`（`.character` → `CharacterParseResult`） |
| **Orchestrator**（编排） | 描述 → 依赖批 → 句柄/材质就绪 → **产物入库 + 发事件** | `SceneTaskOrchestrator`（场景）、`CharacterTaskOrchestrator`（角色，含 `Compose`） |
| **Assembler**（装配） | 产物 → ECS 实体与组件（编辑器侧） | **实现直接写在消费者编辑器内**（2026-12-05 起不再有独立的 `xxxxAssembler`）：`SceneEditor::ConstructEntity`（场景，含静态烘焙/灯/相机/物理/关系/公告牌）、`CharacterEditor::Construct`（角色，最小集） |

**编排器之间互不 include、互不调用**（用户定案：每种文件类型有自己的专用编排器）。
共享的只有两类东西：

- **身份/路由机制**：`Scene/ConstructIdentity.h` —— `GENERATOR_TYPE_*`、`IntegrationTarget`、
  `MakeConstructPayload(genType, ticket)`、`MakeConstructKey(genType, ticket)`；
- **无状态工具**：`Scene/ConstructTaskUtils.h` —— 纹理 SRV 表 / 几何句柄映射 / 内联材质注册 /
  材质常量缓冲上传 / 产物入库 / 事件投递。提供"按原料（键表 + 实体表）"与"按 `SceneDescription`"两套重载。

## 二、两条链路（当前唯一在用的）

```
场景线：
SceneLoader ──SceneDescription──▶ SceneTaskOrchestrator::LoadScene
                                   ├ 依赖批（meshes / textures / terrains / procedural://）
                                   ├ Construct::BuildTextureSrvTable / BuildGeometryMap / RegisterInlineMaterials
                                   ├ 场景专属：天空盒（GeometryProceduralTask + SkyboxManager）、雾/天气/HDR/环境光全局写入
                                   └ 产物 SceneConstructData → StoreConstructProduct → PostEvent(genType=0)

角色线：
ParseCharacterFile ──CharacterParseResult──▶ CharacterTaskOrchestrator::Compose ──CharacterDescription──▶ Build
                                   ├ 依赖批（meshes / textures）
                                   ├ Construct::*（同上，按原料重载，**不转成 SceneDescription**）
                                   └ 产物 CharacterConstructData → StoreConstructProduct → PostEvent(genType=1)
```

**不允许内部转换**：角色链路全程不出现 `Resource::SceneDescription`（那是场景描述，含天空盒/水系/
雾/天气/块划分/worldConfig 等场景专属段）。两者只共用资产模型（`EntityDesc` / `MaterialDesc`）。

### 二·补 编排器不处理路径（2026-12-05 定案，已实施）

编排器（`SceneTaskOrchestrator` / `CharacterTaskOrchestrator`）**假定传入的引用已经是绝对路径**
（虚拟绝对 `/Content/...` 或物理绝对），自身不做任何目录判断：

| 环节 | 谁负责 |
|:--|:--|
| 容器内引用 → 虚拟绝对（`/Content/...`） | **解析器**：`SceneLoader::LoadFromFile` / `ParseCharacterFile`（`ResolveToVirtual`） |
| 虚拟绝对 / 物理绝对 → 物理路径 | **资产管线入口**：`AssetManager::Load/LoadBatch`、`SkeletonManager::LoadFromJSON`、`AnimationManager::LoadFromJSON`、`Async::ParseMaterialFile`、`AssetLoader`（`ResolveFromRoot`） |
| 依赖收集 / 提交批 / 组装 / 发事件 | 编排器（**无路径逻辑**） |
| 建 ECS 组件 | 装配层（`SceneEditor::ConstructEntity` 等，**不调解析函数**） |

已删除的历史实现：`SceneTaskOrchestrator::resolve`（`Root + baseURL` 自算）、`CharacterTaskOrchestrator` 的
`containerDir` / `absPath` / `CharacterComposeOptions.characterFilePath`、`SceneEditor::ConstructEntity` 的
`pathBase` 参数，以及"就地改写 `m_desc.dependencies` 为绝对路径"的对齐 hack。规则与理由见
`Docs/architecture/assets/AssetPathResolution.md`。

## 三、产物与事件（分发契约）

| 项 | 内容 |
|:--|:--|
| 事件名 | **统一** `Event::GeneratorTaskCompleteEvent`（不按类型分事件） |
| payload | `(genType << 32) | ticket`；`ticket` 来自 `Core::RuntimeIdGenerator`（全局单调，不撞号） |
| 产物存放 | `Core::SharedDataStore`，key = `MakeConstructKey(genType, ticket)`（genType=0 兼容历史 `scene_construct_<id>`） |
| 消费方 | 按 `genType` 过滤：`0` → `SceneEditor` 的 `EditorSceneConstructSystem`；`1` → `CharacterEditor` 的 `EditorCharacterConstructSystem`；`2` → 已拆除 |
| 自校验 | 产物自带 `genType`，消费方比对 key 与产物字段，防 key 撞车取错数据 |
| 清理 | 消费方取完即 `RemoveTypedData`；迟到产物（会话已关/epoch 过期）一律丢弃 |

**入库 + 广播不可取消**（用户定案）：不使用事件系统就无法异步，是否处理由负载里的 `genType`/`ticket` 决定。

## 四、隔离模型（重要现状变更）

- **每会话一个 `World` + `SceneManager`**：由 `EditorDocs::SessionRegistry` 在 `CreateSession` 时成对创建，
  `Activate` 只切换 `GameContext::SceneMgr` 的引用 → 33 处消费者自动跟随。
- **实体级场景标签已退役**：`SceneTagComponent`（2026-12-05 删除）。渲染分发谓词改为**恒真**
  （`Dispatch` / `DispatchAll` 仍接收谓词但传恒真）；导出枚举、大纲、光源采集、剔除系统均**不再按 sceneId 过滤**。
- 剔除层的 `CulledSet::Entry::sceneId`、`GetEntitiesByScene`、`SpatialHashGrid::AddEntity(sceneId)` 同步删除。

## 五、编辑器侧挂接（谁请求谁处理）

| 环节 | 实现 |
|:--|:--|
| 打开文件 | `AssetBrowser 双击 → m_onOpenDocument → DocumentOpenService::Open`（排队）→ 帧同步点 `ProcessPendingOpens` → `OpenImmediate`（建会话 → handler.parse → handler.build）。handler 归属：`.scene`/`.json` → `SceneEditor`，`.character` → `CharacterEditor`；面板**不再解析任何文件**（R9） |
| `.character` handler | 注册在 `CharacterEditor::RegisterDocumentHandlers`；build 用 **per-request** `shared_ptr<CharacterTaskOrchestrator>` + `m_pendingBuilds[会话id]` + `epoch`（FStreamableHandle 模式） |
| 完成事件消费 | 各自注册 system（`interestedMessages = GeneratorTaskCompleteEvent`），按 genType 过滤后取产物 |
| 装配 | 用**会话自己的** `SceneManager::GetRegistry()`（解析失败即丢弃，**不回退全局**） |
| 归属回报 | `SessionRegistry::OnEntitiesBuilt(sessionId, entities)` → MarkDirty + 相机聚焦 |

## 六、资产预览（genType=2）现状

2026-12-05 **整体拆除**：`AssetPreviewTaskOrchestrator`（含 `Compose*`/`Build*`）、`EditorDocumentManager`
里的预览 handler、`SceneEditor` 的 `SetNonSceneConstructSink`、`CharacterEditor::OnPreviewConstructReady`
全部删除。双击 `.dxmesh/.obj/.mat/.dds/.png/...` 现在只记一条"未注册的格式"日志、不产实体。
重新规划时的落点：**预览涉及原子资产（网格/材质/纹理）自身的描述与装配口径**，按同一模式另立
"预览自己的描述 + 编排器 + 装配实现（写在预览编辑器内）"，不要复用场景/角色的构建产物。

---

**相关文档**：`architecture/scene/SceneFileAndLoading.md`（场景文件与加载）、
`architecture/scene/SceneWorldIsolation.md`（每会话 World 的实施与教训）、
`architecture/editor/EditorDocumentModel.md`（会话/打开服务）、
`architecture/core/GeneratorDispatchAndDataPool.md`（生成器分发与数据池）。
