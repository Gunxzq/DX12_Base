# 资源管线四角色（AssetPipeline）

> 日期：2026-12-06　状态：📋 **现状口径**（以当前代码为准）　范围：CORE 资源管线（编辑器 / Game 共用）
> 定位：本文只描述**管线的流程**（四个角色 + 交接契约 + 禁则）。资源的**定义与标准**见
> `AssetDefinition.md`；路径解析细则见 `AssetPathResolution.md`；会话/打开服务见 `../editor/documents/EditorDocumentModel.md`。

---

## 〇、一条主线

```
文件 ──①Loader──▶ 描述（纯 CPU，无 GPU/无句柄）
                        │
                        ▼
                  ──②Orchestrator（编排器）──▶ 依赖批
                        │                        │
                        │                        ▼
                        │                  ──③AssetManager──▶ 原子资产句柄
                        │                        │  （异步：cpuWork → gpuWork → onComplete）
                        │◀────── 就绪回调（主线程）┘
                        ▼
              产物入库 + 发事件（genType, ticket）
                        │
                        ▼
                  ──④Assembler（装配器）──▶ ECS 实体 / 组件
```

要点：**四角色严格按"谁产出什么"切分**，任何一步都不越界替下一步做事（§五 是禁则总表）。

---

## 一、四角色一览

| 角色 | 做什么 | **不做什么** | 现状实现 |
|:--|:--|:--|:--|
| **①Loader**（解析） | 文件 / 内存 JSON → **描述**（纯 CPU 内存模型） | 不建 GPU、不提交加载、不碰 ECS | `Resource::SceneLoader::LoadFromFile`（`.scene`）、`Resource::ParseCharacterFile`（`.character`） |
| **②Orchestrator**（编排） | 描述 → 依赖批 → 句柄就绪 → **产物入库 + 发事件** | 不建实体、不做路径判断、不直接加载资源 | `Construct::SceneTaskOrchestrator`、`Construct::CharacterTaskOrchestrator` |
| **③AssetManager**（资源执行） | 路径 → **原子资产句柄**（异步、缓存、批计数） | 不组装、不关心"句柄怎么被组合" | `Resource::AssetManager::Load` / `LoadBatch` + `Async::BackgroundExecutor` |
| **④Assembler**（装配） | 产物 → **ECS 实体与组件** | 不解析文件、不加载资源、不做路径处理 | `DX12Engine::Construct` 命名空间的无状态自由函数（`Engine/Renderer/World/Construct/Assembler/`） |

**编排器之间互不 include、互不调用**（每种文件类型有自己的专用编排器）。共享的只有两类：

- **身份/路由**：`ConstructIdentity.h` —— `GENERATOR_TYPE_*`、`MakeConstructPayload(genType, ticket)`、`MakeConstructKey(genType, ticket)`；
- **无状态工具**：`ConstructTaskUtils.h` —— 纹理 SRV 表、几何句柄映射、内联材质注册、材质常量缓冲上传、产物入库、事件投递。

---

## 二、逐角色：输入 / 输出 / 失败语义 / 禁则

### 2.1 Loader（解析）

| 项 | 内容 |
|:--|:--|
| 输入 | 文件路径（或内存 JSON） |
| 输出 | 场景：`SceneDescription`（`entities` / `dependencies` / `materials` / `precomputed` / `sceneEnvironment`）<br>角色：`CharacterParseResult`（顶层平表 + 整数下标，内联材质/骨架/剪辑已展开为值） |
| 关键动作 | **路径归一化**：容器内引用 → **虚拟绝对**（`ResolveToVirtual`）；相对基准 = 文件自身目录或 `baseURL` |
| 失败语义 | 解析失败 → 返回空/报错；**版本不匹配 → 明确报错**（禁止静默降级）；**缺键 → 取默认值不报错**（新字段不得成为必填） |
| 禁则 | 不建 GPU 资源、不提交异步任务、不创建实体 |

### 2.2 Orchestrator（编排）

| 项 | 内容 |
|:--|:--|
| 输入 | 描述（引用**已是**虚拟绝对/物理绝对路径） |
| 步骤 | ①收集依赖 → `AssetManager::LoadBatch`（meshes / textures / terrains / `procedural://`）<br>②就绪后建映射：`BuildTextureSrvTable` / `BuildGeometryMap` / `RegisterInlineMaterials`<br>③组产物：`SceneConstructData{id, entities, geoMap, matMap}` / `CharacterConstructData{id, skeleton, initialClip, parts[]}`<br>④`StoreConstructProduct`（分配票号、入库）<br>⑤`UploadMaterialBuffer`（**批的子任务**，GPU 就绪）→ `DispatchConstructComplete(genType, ticket)` |
| 环境 | **只有场景线**产出：`SceneEnvironment`（资产描述）→ `WorldEnvironmentData`（内存模型 + 天空盒纹理/网格句柄）。角色线**不产环境**，用所在 World 的 |
| 失败语义 | 任一依赖失败 → 不产产物、不派发事件（批失败回调）；迟到的批完成按 `epoch`/会话 id 丢弃 |
| 禁则 | **无路径逻辑**（不做 `Root + baseURL` 自算、不就地改写描述里的路径）；不建 ECS；**不做内部类型转换**（角色链路全程不出现 `SceneDescription`） |

### 2.3 AssetManager（资源执行）

| 项 | 内容 |
|:--|:--|
| 输入 | `Load(path, cb, priority)` 或 `LoadBatch(AssetBatch)`；路径为虚拟绝对 → 内部转物理 |
| 输出 | `AssetResult`（句柄 + 计数 + 该种类专用字段）写入 `m_cache`（键 = 归一化虚拟绝对路径） |
| 判型 | **按 loader 入口 + 字段 `IsValid()`**（无类型枚举；`AssetType` 已删除） |
| 三段式 | `cpuWork`（后台：读文件/解析）→ `gpuWork`（后台：建 DEFAULT 资源 + 录制 COPY，Close 不 Submit）→ `onComplete`（**主线程**：注册 Manager + 分配 SRV） |

| 原子资产 | cpuWork | gpuWork | onComplete（主线程） |
|:--|:--|:--|:--|
| Mesh | 读 `.dxmesh`，解析顶点/索引 | 建 DEFAULT VB/IB + COPY 上传 | `GeometryResourceManager::RegisterGeometry` |
| Texture | 读 `.dds`/`.png`…，解析 + 建纹理 | 无 | 分配 SRV → `TextureManager::RegisterTexture` |
| Material | 两种来源：①`.mat` 文件 → `MaterialLoader` 的 `cpuWork` 解析；②场景/角色**内联**材质 → 由编排器 `RegisterInlineMaterials` 直接注册（**不经** AssetManager） | 无 | 分配材质槽 / `MaterialManager::RegisterMaterial` |

| 批与缓存 | 内容 |
|:--|:--|
| 缓存 | 路径（虚拟绝对）→ `AssetResult`；同路径重复请求命中缓存 |
| 批计数 | `AssetBatch`：`completedCount` / `failedCount` / `activeSubTasks`（子任务栅栏）+ `onAllComplete` |
| 执行引擎 | `BackgroundExecutor::Tick` 五阶段：①清理已完成 CPU 任务 ②收集就绪 GPU 工作 ③提交 COPY→Direct(Wait) ④fence 检查后回调 ⑤执行延后主线程回调；**唯一任务提交入口** |

**禁则**：不组装、不创建 ECS、不解释字段语义；**禁止在 LoadTask 内部再提交任务**（批是单层完成判定）。

**三条硬约束（GPU 侧）**：

| # | 约束 | 理由 |
|:-:|:--|:--|
| 1 | Mesh 的 VB/IB 与材质常量缓冲**必须走 COPY 队列上传到 DEFAULT 堆**（UPLOAD 堆只作中转） | DEFAULT 堆才是着色器可读的常驻位置；UPLOAD 堆内容不能长期保留 |
| 2 | 后台录制 gpuWork 时**必须做对称 Barrier**（初始 → 所需 → 恢复初始） | 录制与实际执行跨线程，不对称会把状态泄漏给下一个使用者（规则 10） |
| 3 | 加载**本身全并行**：依赖不在任务图里，而在**句柄层**；复合资产的"依赖"用**计数聚合**（`AssetBatch` / pending 计数）表达 | 磁盘加载之间无依赖，任务图串行化只会白等；句柄依赖才需要等

### 2.4 Assembler（装配）

| 项 | 内容 |
|:--|:--|
| 输入 | 产物（`SceneConstructData` / `CharacterConstructData`）+ **目标会话自己的** `Registry` |
| API（全部无状态自由函数） | `CreateEntityWithName`（实体 + NameComponent）· `WriteTransform` · `WriteEntityAsset`（网格 + 渲染槽：槽位 = 材质，子网格区间聚合）· `WriteMesh`（直接句柄版）· `WriteSkinned` · `WriteRelationships`（parent/socket/group/follow）· `AssembleScene`（含 children 递归）· `AssembleCharacter`（部件树 + 挂点 + 蒙皮桶路由） |
| 收尾 | `RenderSlotCache::MarkDirty`（槽位/桶重建）+ `SpatialIndex::MarkDirty`（粗筛重建）+ `SessionRegistry::OnEntitiesBuilt`（回报会话） |
| 失败语义 | 目标 Registry 解析失败 → **丢弃产物并记录**，不回退全局 Registry；单实体写入失败 → 记录并继续（不产半份"错乱"世界） |
| 禁则 | 不解析文件、不加载资源、不做路径处理；**不创建 GPU 资源**；不读会话/文档状态（只吃产物 + Registry） |

---

## 三、跨角色契约

| 契约 | 内容 |
|:--|:--|
| **事件** | 统一 `Event::GeneratorTaskCompleteEvent`；payload = `(genType << 32) | ticket`，`ticket` 来自进程级 `Core::RuntimeIdGenerator`（全局单调） |
| **产物流转** | `Core::SharedDataStore`，key = `MakeConstructKey(genType, ticket)`（`genType==0` 兼容历史 `scene_construct_<id>`）；消费方取完即 `RemoveTypedData`；**迟到产物一律丢弃** |
| **消费路由** | `0` → `SceneEditor` 的构造系统；`1` → `CharacterEditor` 的构造系统；`2`（资产预览）**已退役**；消费方必须**自校验**产物的 `genType` |
| **路径职责** | Loader 归一化为虚拟绝对 → Orchestrator 假设已绝对 → AssetManager 负责虚拟→物理 |
| **环境归属** | 只有场景线产出 `WorldEnvironmentData`；每会话 World 持有；环境**不是 ECS 组件** |
| **线程模型** | 主线程：Manager 注册、ECS 装配、事件分发；后台：文件 IO/解析/GPU 命令录制；`onComplete` 回主线程 |
| **隔离** | 每会话一个 `World`；装配用会话自己的 Registry；实体级场景标签已退役（渲染分发谓词恒真） |

---

## 四、两条现行链路（时序）

```
场景线：
SceneLoader ──SceneDescription（含 SceneEnvironment + provided 掩码）──▶ SceneTaskOrchestrator::Load
    ├ 依赖批：meshes / textures / terrains / procedural://
    ├ 映射：BuildTextureSrvTable / BuildGeometryMap / RegisterInlineMaterials
    ├ 环境：SceneEnvironment + 已解析资源 → WorldEnvironmentData（含天空盒句柄，非 ECS 组件）
    └ 产物 SceneConstructData{id, entities, geoMap, matMap}
        → StoreConstructProduct → DispatchConstructComplete(genType=0)
        → SceneEditor 构造系统 → AssembleScene → ECS + MarkDirty

角色线：
ParseCharacterFile ──CharacterParseResult（内联已展开为值）──▶ CharacterTaskOrchestrator::Load
    ├ 依赖批：网格 + 材质纹理（仅 GPU 资产）
    ├ 骨架 / 剪辑：CPU 同步注册（SkeletonManager / AnimationManager）
    ├ 材质：BuildTextureSrvTable → RegisterInlineMaterials
    └ 产物 CharacterConstructData{id, skeleton, initialClip, parts[]}
        → StoreConstructProduct → DispatchConstructComplete(genType=1)
        → CharacterEditor 构造系统 → AssembleCharacter → ECS + MarkDirty
        ⚠ 角色不产出环境
```

---

## 五、禁则总表（跨角色硬约束）

| 角色 | 禁则 | 违反后果 |
|:--|:--|:--|
| Loader | 不得建 GPU/提交加载/建实体 | 解析线程碰 GPU → 崩溃；职责扩散到编排器 |
| Orchestrator | 不得做路径拼接、不得建 ECS、不得内部转换类型 | 路径双份基准 → 缓存 key 分叉；角色链引入场景字段 |
| Orchestrator | 不得在 LoadTask 内再提交任务 | `AssetBatch` 单层计数漏账 → 永远不完成 |
| AssetManager | 不得组装、不得解释字段语义 | 资源层出现业务分支 |
| Assembler | 不得解析文件/加载资源/建 GPU 资源 | 装配期阻塞、双重加载 |
| 全体 | 不得为"Game 端也许这样用"加兼容/双轨（规则 36） | 双轨路径长期共存，没人敢删 |

---

## 六、边界与缺口

- **genType=2（资产预览）已退役**：不在四角色流程内；将来重建按"预览自己的描述 + 编排器 + 装配实现"另立，不复用场景/角色产物。
- **Game 端暂不纳入**本次改造范围（规则 36）。
- **文档欠账（2026-12-06 实测）**：CORE 侧的 `SceneConstructor` / `SceneConstructSystem` **代码已不存在**（现为
  编排器 + 装配器；编辑器侧只剩 `EditorSceneConstructSystem`，那是会话构造系统，属编辑器实现），但仓库里仍有
  **43 份活文档 / 191 行**在使用这两个旧名。本文只保证**四角色流程本身**口径正确；其余文档的旧名替换属后续清理，
  不与本次整合混做（避免一次改 40+ 文件、无法逐条复核）。
