# 场景数据与控制器分离（SceneDataAndController）

> 状态：🟡 **部分实施 + C2 已取消（2026-12-06）**：环境侧接口已落地（`WorldController::SetEnvironment/ApplyEnvironment/ResetEnvironmentToDefaults/CaptureEnvironmentFromServices` + 六管理器有效性自判），控制器已单例化；本文的 `WorldData`/`SceneData` 类型方案**按 2026-12-06 决策取消**（`WorldData` 组合只在使用方，`SceneData` 概念丢弃），§七 收窄表随之作废，其余关于"控制器不持数据"的边界仍然有效。
> **会话结构定案（2026-12-06，已实施）**：`EditorSession` = `shared_ptr<ECS::World>` + `WorldEnvironmentData environment`（**删除** `sceneMgr` 字段）；切 Tab 为数据驱动 —— `WorldController::GetInstance().SetWorld(session.world, session.environment)`；`SessionRegistry` 只负责建 World，销毁活跃会话时解绑单例（`SetWorld(nullptr, 默认环境)`）。环境是会话数据，服务只是缓存（切走前 `CaptureEnvironmentFromServices` 回写会话）。
> **[2026-12-06 实测注记 · 当轮已修，待编译验证]** "接口落地"≠"数据到位"：编辑器打开 `.scene` 时
> `[ApplyTabState] Completed [0]: skybox=false, env=true, entities=8, lights=3`，而文件里确有 `sceneEnvironment.skybox`
> —— 根因是编排器把环境组装成 `WorldEnvironmentData` 后**算了就丢**（入库键函数 `MakeEnvironmentKey` 零调用点），
> 会话 `environment` 因此恒为默认值，`SkyboxManager` 永远 invalid。即 §二 的 D3（语义状态住单例 → 跨会话继承）
> 已随数据化消除，但**反向空档**（描述 → 会话环境缺少交付与写入端）成为新缺口。
> 修法：`ConstructIdentity.h` 共享 `MakeEnvironmentKey` + 编排器 Step 4b 入库 + `SceneEditor::OnConstructEvent`
> 写进归属会话 → `ApplyTabState → WorldController::SetEnvironment` 幂等下发。证据见 `../editor/documents/EditorDocumentModel.md §7.4`。
> 关联：`SceneManager.md`（本文演进其「中心权威 / 子模块化 / 序列化器」三处口径，见 §十二）、`SceneWorldIsolation.md`（每会话 World 已落地）、`World.md`（World 是 ECS 绝对源头）、`SceneStateMachine.md`（场景文件=扁平纯容器）、`SceneSnapshot.md`（快照职责收窄）、`SceneFileAndLoading.md`（序列化四端）、`../editor/documents/EditorDocumentModel.md`（会话/文档）
> 触发：①评估 `SceneManager` 的必要性（其中 `RenderScene` 是旧包装层）；②编辑器「会话-文档-每会话 World」与全局渲染 PASS 上下文（`RenderContext`）是两套独立切换；③天空盒/环境/天气这类**不可 ECS 化**的全局状态，在切换时被跨会话继承（预览读到上一个场景的雨和天空盒）。

**v2 相对 v1 的变更（2026-12-05，用户确认）**：

| # | 变更 | 落点 |
|:--:|:--|:--|
| 1 | **流送改为 cell 组件化**（不引入 `SceneData` 的 level 子容器）：数据 `StreamingLayout` + cell 标记组件 + 判定/加载/卸载系统 | §一、§五 |
| 2 | **环境从「一层」扩为「全局层 + 局部覆盖层」**：局部覆盖用 ECS 体积实体，作用于全局基值 | §四 |
| 3 | **历史包袱清单正式化**：6 项确认淘汰（中心权威定位 / 子模块化方向 / `RenderScene` / `Additive` 枚举 / 序列化器自称 / `EditorStateFile`） | §十一 |
| 4 | **反射缺席的应对**：序列化维持手写，用「字段表驱动」+「合并子结构」降本，并据此决定数据块粒度 | §十 |
| 5 | **两处降级**：`L1.5 派生数据` 由"层"降为"原则"；`S4 会话不持控制器` 由主路径降为可选优化 | §三、§九 |
| 6 | **切换矩阵重写**：删除"同 SceneData 换关卡"（无结构支撑），改为"同 World 内 cell 加载/卸载" | §八 |
| 7 | **实施步骤单列**（v2 补，2026-12-05 用户确认）：`SceneManager` / `RenderScene` / `RenderContext` 三对象的落地步骤 Step 0~5 + 硬依赖 + 里程碑 | §十六 |

---

## 一、定案口径（2026-12-05，用户定）

**场景 = `World`（ECS 数据）+ `SceneEnvironment`（环境数据）的组合，两者合起来才是"完整场景"。**

| 概念 | 归属 | 性质 | 谁持有 |
|:--|:--|:--|:--|
| `World`（Registry + 实体/组件） | 数据 | 可查询、可序列化 | 会话 / 关卡 |
| `SceneEnvironment`（天空盒/环境光/雾/天气参数/HDR） | 数据 | **值语义 POD + 资产引用**，可序列化 | 会话 / 关卡（**与 World 成对**） |
| `StreamingLayout`（cell 布局：范围 + 内容来源 + 半径） | 数据 | 值语义，可序列化 | 与 `SceneData` 同生命周期 |
| `SceneManager` | **控制** | 提供操作世界的便捷方式，**只更新数据**，不持有数据 | 上下文（可共享，处理器式） |
| 各 Manager（Light/ReflectionProbe/Fog/Weather/Water/Skybox） | **服务** | 资源与 GPU 上传，**不决定"当前是什么"** | 进程（上下文装配） |
| `RenderContext`（PASS profile） | **视图** | 决定"怎么看"（哪些 PASS 跑），不决定"是什么" | **每视口**（非全局） |

三条硬约束：

1. **数据不含控制器指针** —— `SceneEnvironment` 里不出现 `SceneManager*`、不出现 Manager 指针、不出现 GPU 资源；
2. **控制器不持 per-session 状态** —— `SceneManager` 的任何方法都是「给定数据 + 服务 → 更新数据」，因此可以被多个会话共享；
3. **服务不持语义状态** —— 服务允许有资源缓存（按句柄键控），但**不允许**持有"当前天空盒是谁 / 现在下不下雨"这类语义；这类语义的唯一家在 `SceneEnvironment`。

**两条推论（v2 新增）**：

| # | 推论 | 含义 |
|:--:|:--|:--|
| A | **流送用 cell 组件表达，不引入 level 子容器** | 我们 World 是 ECS-first（实体可带任意标记），所以"流送单位"退化为「带 `cellId` 的实体 + 状态组件」，无需世界内再造容器层（对比 UE `ULevel` / Frostbite `SubWorld` 是为非 ECS-first 的世界准备的）。详见 §五 |
| B | **环境分两层：全局基值 + 局部覆盖** | `SceneEnvironment` 只负责全局层；"这片林子起雾、进洞窟变暗"这类区域差异由 **ECS 体积实体**表达，按混合规则作用于全局基值。详见 §四 |
| C | （延后）**会话只需数据** | 会话持有 `SceneManager` 指针本身不构成架构问题（控制器若确实无状态，多一个指针无害）；**优先保证控制器真的无状态**，是否收掉指针延后决定。见 §九 S4 |

---

## 二、现状评估（诊断 + 证据）

### 2.1 D1：`SceneManager` 五类职责挤在一个类里

`Engine/Scene/SceneManager.h:74-188` 自称「场景序列化器 + 环境状态容器」，实际承担：

| # | 职责 | 接口 | 真实性 |
|:--:|:--|:--|:--|
| a | World 绑定 | `Initialize/SetWorld/GetWorld/GetRegistry`（:102/:87/:92/:162） | 真 |
| b | 实体转发 | `CreateEntity/CreateEntities/RemoveEntity/RemoveAllEntities`（:109-118） | **纯转发** `m_world->...`，唯一附加值是两个 `MarkDirty()` |
| c | 环境 Desc 容器 | `m_skybox`/`m_environment`（:183-184）+ `Set/Get`（:132-136） | **两个 POD 字段**，不参与渲染 |
| d | RenderScene 宿主 | `unique_ptr<RenderScene>`（:187）+ `GetRenderScene()`（:153） | 见 §六 |
| e | 场景生命周期 | `SceneState`/`PrepareSceneSwitch`/`GetCurrentSceneName`（:122-146） | `PrepareSceneSwitch` = 清实体 + 改状态 |
| f | 大气层转发 | `GetAtmosphereLayer()`（:158）→ `EnvironmentLayer::Get()` | **单例转发，零逻辑** |

「序列化器」是虚名：`SceneManager` 内**没有任何序列化代码**，真正的读写序列化在 `SceneTaskOrchestrator` / `SceneEditor::ExportToDescription`。
→ 该自称与「子模块化设想」均判为**历史包袱**，见 §十一。

### 2.2 D1b：口径已漂移（重构前必须先对齐）

| 位置 | 说法 |
|:--|:--|
| `SceneManager.h:89-92` | 「每场景独立 World/Registry **当前暂未启用**，已回到单 World + SceneId 过滤基线，**不要在未验证前重新接入**」 |
| `EditorDocs::SessionRegistry::AttachSessionWorld` | 每个非 Text 会话**成对创建** `World` + `SceneManager`；`Activate` 里 `m_context->SceneMgr = active.sceneMgr.get()` 全局换绑 |
| `SceneWorldIsolation.md` 顶部 | 「每会话独立 World + SceneManager **已由 SessionRegistry 成对创建**（2026-12-05），实体级 `SceneTagComponent` 与 sceneId 过滤已退役」 |

→ **现状 = 编辑器「每会话一 World + 一 SceneManager」，Game 端「单 World」**；`SceneManager.h` 的注释停在回退版本。按本设计，`SceneManager` 不再属于会话，"漂移"这条前提自然失效（但**文档口径仍需修**）。

### 2.3 D2：`RenderScene` 方向反了

`Engine/Scene/RenderScene.h:24-65` + `RenderScene.cpp`（全文件 24 行）内容：

| 观察 | 事实 |
|:--|:--|
| 内容 | **5 个裸指针**：LightManager / ReflectionProbeManager / AO / DescriptorHeaps / DeviceContext |
| 拥有什么 | **零**——全部指向进程单例或 `GameContext` 已有设施 |
| 与 `GameContext` 重复 | `GameContext.h` 已有 `DeviceContext`(:121)、`DescriptorHeaps`(:131)、`RenderSlotCache`(:142) |
| 消费者形态 | 13 处全是 `GetRenderScene()->GetLightManager()` 两级跳转 |
| 唯一真实逻辑 | `OnScenePreUnload()`（`RenderScene.cpp:14-24`）= `LightManager::Clear()` + `ReflectionProbeManager::Shutdown()` |

对照 UE：`FScene` **由 `UWorld` 拥有**、随 World 生灭、持有的是**渲染侧数据**（primitive/光源数组/GPU buffer），不是管理器指针。我们是反的——持管理器指针，于是它连"每场景"都做不到：所有场景看到的是同一批单例。

### 2.4 D3：语义状态住进程单例 → 双真相 + 跨会话继承

| 状态 | 持有者 | 作用域 | 重置手段 |
|:--|:--|:--|:--|
| 天空盒（GPU 资源 + SRV） | `SkyboxManager::GetInstance()`（`SkyboxManager.h:28`） | **进程级单例** | `ClearSkybox()`（:58，靠人调） |
| 雾 / 天气 / 水 | `EnvironmentLayer::Get()`（`EnvironmentLayer.h:34`）→ `FogManager/WeatherManager/WaterManager::GetInstance()` | **进程级单例** | 只有 `Shutdown()`（销毁，非"回默认"） |
| 光源 / 反射探针 | `LightManager::GetInstance()` / `ReflectionProbeManager` | **进程级单例** | `Clear()` / `Shutdown()` |
| 天空盒 **Desc** | `SceneManager::m_skybox`（`SceneManager.h:183`） | 每 SceneManager | 无 |

**天空盒有两份真相**：`SceneManager::m_skybox`（Desc，序列化用）+ `SkyboxManager` 单例（渲染实际读）。`SceneEditor.cpp:1634-1647` 必须同时写两处，写漏即分叉。

**现存的补丁**（`SceneEditor.cpp:1631-1663`）：

```cpp
// 1. Clear 全局管理器状态
SkyboxManager::GetInstance().ClearSkybox();
LightManager::GetInstance().Clear();
m_sceneMgr->SetSkybox({});  m_sceneMgr->SetEnvironment({});
DX12Engine::World::WaterManager::GetInstance().SetEnvironmentMap({});
// 2. Rebuild 全局管理器状态
m_sceneMgr->SetSkybox(snap.skybox);  m_sceneMgr->SetEnvironment(snap.environment);
ApplySceneEnv(m_context->DeviceContext, snap.fog, snap.weather, snap.hdr);
SkyboxManager::GetInstance().SetSkybox(snap.skyboxTextureHandle, snap.skyboxGeometryHandle);
```

这是"快照"路线的已存在版本，但它是 `SceneEditor` 这个 Tab 的**手写流程**，不在 World 里。

**于是"预览继承场景 A 的天空盒/雨"机制明确**：`SkyboxManager::GetInstance()` 全 Engine 只有 `SceneTaskOrchestrator.cpp:222-230`（场景装配）在设；`ClearSkybox|SetSkybox` 在 Editor 只有 `SceneEditor.cpp:1632/1639/1647/2103-2104` 在设与清。**角色预览（Character 会话）从不触碰这两处**——它有自己的 World + SceneManager（env Desc 为空），但渲染读的是进程单例，而单例还留着场景 A 的状态。

> **结论：根因不是"快照没做好"，是"语义状态住在进程单例里，而切 World 只换了 World"。** 按 §一 的口径，环境成为数据后，这三条问题（D1c/D2 的清理/D3）同时消失。
>
> ✅ **解决口径（2026-12-06 定案）**：`WorldData::environment`（`WorldEnvironmentData`，会话持有、控制器非拥有）
> + `WorldController::ApplyEnvironment()`（**全量推送**：未提供项推默认值，I9）
> + 编辑器端切换/关闭显式 `ResetEnvironmentToDefaults()`（I10）。
> 角色预览没有环境来源 → 走**全量默认值**，因此不再继承场景 A 的天空盒与雨。
> 补齐口径见 `WorldDataLayering.md` 的 §三 / §六 / I9 / I10。

---

## 三、目标分层（四层 + 一条原则）

| 层 | 内容 | 归属 | 生命周期 | 是否可序列化 |
|:--|:--|:--|:--|:--:|
| **L1 数据** | `World`（Registry + 实体/组件）+ `SceneEnvironment`（值语义）+ `StreamingLayout`（cell 布局） | 会话 / 关卡 | 随会话/关卡 | ✅ |
| **L2 控制** | `SceneManager`（无状态操作器）+ `SceneSerializer`（`SceneDescription ↔ SceneData` 纯函数）+ 流送系统（判定/加载/卸载） | 上下文（可共享） | 进程 | — |
| **L3 服务** | `AssetManager` / `GpuResourceManager` / `LightManager` / `ReflectionProbeManager` / `FogManager` / `WeatherManager` / `WaterManager` / `SkyboxManager`（只做资源与上传） | 上下文 | 进程 | — |
| **L4 上下文** | `GameContext` / Editor 上下文（设备、堆、各服务指针、控制器指针） | 进程 | 进程 | — |
| **L5 视图** | `EditorViewport` + `RenderContext`（per-视口 profile） | 视口 | 视口 | — |

> **v2 变化**：v1 的「L1.5 派生数据」**不再单独成层**（目前真正属于它的实例只有槽位表一类，立层易成空抽象）。它改为下面第 4 条**原则**，等第二个、第三个实例出现再考虑抽象。

**五条纪律**：

| # | 纪律 | 违反的症状（历史已见） |
|:--:|:--|:--|
| 1 | 数据层不得引用控制/服务 | 组件里塞路径（已修）；`SceneEnvironment` 塞 Manager 指针 |
| 2 | 控制层无 per-session 状态 | `SceneManager` 被会话独占，切会话靠换指针（现状） |
| 3 | 服务层无语义状态 | 天空盒/雨被跨会话继承（现状 D3） |
| 4 | **派生数据不写回数据层**（原 L1.5 降为原则） | `boneBufferAddress` 类字段（已知例外，需显式标注）；cell 的加载状态可挂组件但**不进序列化** |
| 5 | 视图只看数据 | `RenderContext` 全局单一 → 多视口无法各自 profile（现状） |

---

## 四、环境数据：全局层 + 局部覆盖层（v2 扩为两层）

> ✅ **归属与命名修正（2026-12-06 口径，见 `WorldDataLayering.md §三`）**：
> ① 环境归属从 Scene **提升到 World**：真相 = `WorldData::environment`，不是 `SceneData` 成员；
> ② **两个名字分工**——资产描述层保留旧名 `Resource::SceneEnvironment`（JSON 契约、无资源句柄），内存模型层用 `World::WorldEnvironmentData`（参数 + 天空盒纹理/网格句柄）。`BackgroundDesc` 改名方案**已取消**；
> ③ 覆盖语义 = **提供即覆盖、未提供保留现值**；无来源（角色预览）时用**全量默认值**；编辑器端切换/关闭必须显式 `ResetEnvironmentToDefaults()`。
> 本节其余内容（值语义 + 资产引用、全局基值 + 局部体积两层、天气只存参数不存状态机）**继续有效**。

### 4.1 为什么必须两层

大型引擎普遍是两层结构（UE：WorldSettings + 可放置 `ExponentialHeightFog`/`PostProcessVolume`；Unity HDRP：RenderSettings + Global/Local Volume）。只有全局层时，我们只能表达"整个世界是雨天/黄昏"，**无法表达"这片林子起雾、进洞窟变暗、室内换后处理"**。

两层职责：

| 层 | 表达 | 归属 | 序列化 |
|:--|:--|:--|:--:|
| **全局基值** | 整个世界的默认环境（天空盒/环境光/雾基值/天气参数/HDR） | `SceneEnvironment`（数据块） | ✅ |
| **局部覆盖** | 区域内对基值的覆盖（雾浓度、后处理、环境光） | **ECS 体积实体 + 组件** | ✅（作为实体的组件序列化） |

**这不是"要不要 ECS 化"的翻案**：全局是"有一个默认值"，局部是"在某个空间范围内覆盖它"——后者天然是空间实体，正好是 ECS 的强项。两者的关系是 **基值 → 覆盖 → 混合**，不是二选一。

### 4.2 全局层：资产描述 `SceneEnvironment` → 内存模型 `WorldEnvironmentData`

**两个名字，两种用途（2026-12-06 口径，详见 `WorldDataLayering.md §三`）**：

| | 资产描述层 | 内存模型层 |
|:--|:--|:--|
| 类型 | `Resource::SceneEnvironment`（`SceneDescription.h`，**保留原名**） | `World::WorldEnvironmentData`（`Engine/World/`） |
| 用途 | `.scene` 的 `sceneEnvironment` 段，JSON 契约 | 构建产物 + 世界运行时数据 |
| 资源句柄 | ❌ 不得出现 | ✅ 含天空盒纹理/网格句柄（专供 `SkyboxManager`） |
| 谁写 | `SceneLoader`（解析）/ 保存端 | 编排器（场景线）；无来源时 `MakeDefaultEnvironment()` |
| 落点 | — | `WorldData::environment`（会话持有，控制器非拥有） |

**字段（内存模型）**：`ambientLight` / `skybox`（+ skyboxTextureHandle / skyboxGeometryHandle）/ `fog` / `weather` / `hdr` / `autoExposure` / `bloom` /（待收）`waterEnvMap`。

**约束**：

- 描述层：值语义 + 资产引用，**无 GPU 资源、无 Manager 指针**；解析期额外记录"哪些字段被提供"（`provided` 掩码，供覆盖语义使用）；
- 默认值可构造：`MakeDefaultEnvironment()` = 无天空盒 + 默认环境光 + 默认雾/天气/HDR —— 这是"预览会话开箱干净"的依据；
- 环境**不是 ECS 组件**：不塞进 ECS（硬造"环境实体"会引入"谁赢/怎么销毁"问题），只作为服务层输入；能由 ECS 体系处理的内容一律不进 `WorldEnvironmentData`；
- 覆盖语义：**提供即覆盖、未提供保留现值**；无来源（角色预览）时全量默认值；编辑器端切换/关闭显式 `ResetEnvironmentToDefaults()`。

### 4.3 局部覆盖层：体积实体（设计形态，未实施）

| 项 | 内容 |
|:--|:--|
| 组件 | `EnvironmentVolumeComponent{ shape（球/盒/凸包）, 混合权重曲线, 覆盖字段位掩码, 覆盖值 }` |
| 空间查询 | 相机位置 → 命中体积集合（复用空间索引/区块结构，与剔除同源） |
| 混合规则 | 基值 ← 按权重叠加覆盖（无界体积 = 全局覆盖，等价于"另一个基值"） |
| 序列化 | 作为**实体组件**序列化（沿用规则 23 的四端口径） |
| 与流送的关系 | 体积实体可带 `cellId`，随 cell 加载/卸载（§五） |

**明确边界**：本设计的 `SceneEnvironment` 只负责全局层；局部覆盖是**后续增量**，不影响数据/控制分离的结论。先把全局层做对（它才是当前 bug 的根因），体积层按需增量加。

---

## 五、流送：cell 组件化（v2 新增，用户确认方案）

### 5.1 为什么不引入 level 子容器

| 引擎 | 流送单位 | 归属机制 | 需要容器层 |
|:--|:--|:--|:--:|
| UE | `ULevel`（容器） | Actor → Level | ✅ |
| Frostbite | `SubWorld`（引用资产） | Entity → SubWorld | ✅ |
| **我们（ECS-first）** | **cell（组件标记）** | 实体 → `cellId` | ❌ 不需要 |

我们的 `World` 本身就是 ECS 容器、实体可带任意标记，所以"流送单位"退化为**组件 + 系统**——不需要在 `SceneData` 里再造一层子容器。这也意味着**流送不需要新的构建路径**：cell 内容复用现有「场景描述 → ECS 实体」的构建管线，只是多一个归属标记。

### 5.2 四个角色

| 角色 | 层 | 内容 |
|:--|:--|:--|
| **数据** | `SceneData.StreamingLayout` | cell 定义：`cellId`、空间范围（AABB / 网格分块）、**内容来源**（内容描述引用或实体描述列表）、加载半径 / LOD 层、优先级 |
| **标记** | ECS 组件（实体上） | ① 内容实体：`StreamingCellComponent{ cellId }`（归属）<br>② cell 自身：`StreamingCellStateComponent{ state, priority }`（`Unloaded / Loading / Loaded / Unloading`） |
| **控制** | 系统（L2） | ① **高频 AlwaysRun**：相机位置/视距 → 判定需加载、可卸载的 cell → 发消息<br>② **低频 WithMessage**：执行加载（提交内容构建）/ 卸载（按 `cellId` 批量回收实体 + 释放资源） |
| **服务** | L3 | `AssetManager` 异步加载；`GpuResourceManager` + fence 释放（规则 11/26） |

**"组件从何而来"**：cell 实体**不来自场景文件**——场景加载时由 `StreamingLayout` 生成（轻量：只有 cell 标记 + 空状态，**不带渲染组件**）；cell 的**内容实体**来自各自的内容描述，走与普通实体**完全同构**的构建路径（只是多一个 `cellId`）。

**"何时加载 / 卸载"**：距离/视锥判定（AlwaysRun）→ 预算控制（每帧最多提交 N 个）→ 异步完成回调（消息）→ 实体注入 + 打 cellId；离开视距且引用归零 → 按 cellId 批量销毁 → 资源走 fence 回收。**规则对齐**：这就是项目规则 3 的形状（高频连续判定走 AlwaysRun，低频离散事件走消息），不开特例。

### 5.3 数据 vs 运行态（与 §一 纪律一致）

| 内容 | 性质 | 序列化 |
|:--|:--|:--:|
| cell 布局（范围、内容来源、半径、优先级） | **数据** | ✅ |
| cell 运行时状态（已加载/加载中/优先级升序） | **运行态** | ❌ |

cell 状态挂在组件上，**不属于控制器缓存** → 不破坏"控制器无状态"纪律。

### 5.4 三个必须提前定清的风险

| # | 风险 | 建议口径 |
|:--:|:--|:--|
| 1 | **保存与流送冲突**：若只序列化"已加载实体"，保存即固化（未加载 cell 内容丢失） | 保存以 **`StreamingLayout` + cell 内容描述**为准，不以"当前已加载实体"为准；编辑器编辑期"全量加载"（流送暂停开关） |
| 2 | **与手放实体区分**：用户手放的实体不能被流送卸载 | 只有带 `StreamingCellComponent` 的实体参与回收；手放实体无该组件 → 天然安全 |
| 3 | **卸载原子性** | cell 状态先置 `Unloading`（禁止重入加载）→ 销毁实体 → 句柄释放走 `GpuWorkItem` + fence；对应 §十三#8 的两段式 |

### 5.5 必须先回答的一个开放问题：cell 与 `BlockComponent` 的关系

我们已有"区块"概念（`BlockComponent`：集群父子关系 / 包围盒 / 强制可见）。**cell（流送粒度）与 block（逻辑分组）是同一套空间分块，还是两层？** 这必须在实现前定，否则两套分块会打架。三种口径：

| 口径 | 含义 | 代价 |
|:--|:--|:--|
| A 复用 | cell 直接用 block 的标识与范围 | block 被赋予流送语义，逻辑分组与加载粒度绑死 |
| B 分层 | block ⊂ cell（或 cell ⊂ block），各自独立标识 | 需要明确两层映射与查询顺序 |
| C 独立 | cell 只管流送，block 只管逻辑 | 空间查询要做两次，需要缓存复用 |

**本文不预设结论**，列为 §十三#9 待定项；但**建议先定它再写代码**，因为实体标记、空间索引、保存语义都会受影响。

---

## 六、`RenderScene` 的重新定位（三问定生死）

| 问 | 答 | 依据 |
|:--|:--|:--|
| 它是**数据**吗？ | ❌ 不是 | 不含任何语义状态，只是一个入口集合 |
| 它是**控制器**吗？ | ❌ 不是 | 没有操作逻辑；`OnScenePreUnload` 是清理，不是操作 |
| 它是**服务**吗？ | ⚠️ 半是 | 持有的 3 个 Manager 属服务层；`DescriptorHeaps/DeviceContext` 属上下文 |

**结论：`RenderScene` 作为独立对象应当消失**，三块职责分别归位：

| 它的内容 | 归位 | 理由 |
|:--|:--|:--|
| `DescriptorHeaps` / `DeviceContext` | **L4 上下文**（`GameContext` 已有同名字段） | 纯重复，删指针 |
| `LightManager` / `ReflectionProbeManager` / `AmbientOcclusionManager` | **L3 服务**（直取；S2 后这些服务无语义状态，无需"每场景实例"） | 它们本来就不是每场景的 |
| `OnScenePreUnload()` 的清理 | **L2 控制器**（卸载场景流程的一步；S2 后自然消失——服务不持语义状态就无需清） | 现在是在给 D3 打补丁 |

**条件正确（必须写清边界）**：本结论成立的前提是两条不变量——①**无渲染线程**（渲染侧不持跨帧副本）；②**渲染派生数据每帧从 `SceneData` 重建**。一旦引入渲染线程 / 异步剔除 / 跨帧持久场景代理，就必须重建"世界在渲染侧的镜像"（形态接近 UE `FScene`：由 `World` 拥有、随 World 生灭、不含服务指针、不参与序列化）。**目前无此需求，不预建。**

---

## 七、`SceneManager` 的收窄（控制层接口）

**保留（纯操作，输入输出都是数据 + 服务）**：

| 方法（草案） | 语义 |
|:--|:--|
| `LoadScene(SceneData&, const SceneDesc&, Services&)` | 装配：填充 World + SceneEnvironment + StreamingLayout |
| `UnloadScene(SceneData&)` | 清 World（实体）+ SceneEnvironment 回默认 + 停流送 |
| `ApplyEnvironment(SceneData&, Services&)` | 把 `SceneEnvironment` 推到服务（天空盒绑定/雾参数/天气参数/HDR），**幂等** |
| `SwitchScene(SceneData& old, SceneData& new, Services&)` | 组合：先 apply 新、再卸载旧，保证**原子**（§八） |

**下沉 / 删除**：

| 现状 | 去向 | 说明 |
|:--|:--|:--|
| `CreateEntity/CreateEntities/RemoveEntity/RemoveAllEntities` | 消费者直接用 `World` | 数据层操作，不需要"管理器"包装 |
| `m_skybox`/`m_environment` 字段 | → `SceneEnvironment` | 消灭双真相的一半 |
| `RenderScene` 宿主 | 消失（§六） | |
| `GetAtmosphereLayer()` 转发 | 上下文直接提供服务指针 | 零逻辑转发 |
| `GetRegistry()` | `world->GetRegistry()` | 零逻辑转发 |
| `SetWorld()` | 不需要（World 属数据，随 `SceneData` 走） | 漂移注释同时失效 |
| `m_renderSlotCache` + `MarkDirty()` | 改为**显式** `NotifyWorldChanged()`，或 Registry 变更回调 | 现状"转发时顺带 MarkDirty"是合理副作用，但要显式化 |
| `SceneState` / `PrepareSceneSwitch` | 见 §十一：`PrepareSceneSwitch`+`Additive` 判为历史包袱；`SceneState` 保留为控制器状态 | 属"控制"而非"数据" |
| **内部子模块化（PhysicsScene/AudioScene/RenderScene）** | **放弃该方向**（§十一） | ECS-first 下"场景在物理/音频领域的视角"应由服务层 + ECS 组件承担 |
| **"场景序列化器"自称** | 序列化独立为 `SceneSerializer`（纯函数） | 控制器不兼职序列化（§十一） |

---

## 八、切换类型矩阵（v2 重写）

分离之后，「世界内容变化」分两类：**同一 `SceneData` 内的变化**（实体增删、环境调参、cell 流送）与**换 `SceneData`**（换会话/换预览）。两类都**不需要手工 Clear→Rebuild**。

| 操作 | `World` | `SceneEnvironment` | `StreamingLayout` | 服务（L3） | `RenderContext`（每视口） | 手工 Clear/Rebuild？ |
|:--|:--|:--|:--|:--|:--|:--:|
| **同 `SceneData`：cell 加载/卸载**（相机移动触发流送） | 不换（实体增删） | **不换** | **不换** | 不动 | 不换 | ❌ 不需要 |
| **同 `SceneData`：改环境**（编辑天空盒/雾/天气参数） | 不换 | **变（值）** | 不换 | 按数据 apply（幂等） | 不换 | ❌ 不需要 |
| **换 `SceneData`：场景 ↔ 角色预览** | **换** | **换成预览默认值**（`SceneEnvironment{}`） | **换成空 layout** | 按数据重新 apply | 预览视口 = `Preview` | ❌ 不需要 |
| **换 `SceneData`：文档 Tab ↔ Tab** | **换** | 各自的值 | 各自的 layout | 按数据重新 apply | 各自视口 | ❌ 不需要 |
| **无活跃文档** | 无 | 无 | 无 | 不动 | `Idle` | ❌ 不需要 |
| **挂起/恢复**（关预览回场景） | 原 `SceneData` 保留 | 原样（随数据） | 原样 | 按数据重新 apply | 恢复 | ❌ 不需要 |

> **v2 删除项**：v1 的「同 `SceneData` 换关卡（共享同一份环境配置）」一行**删除**——我们 `SceneData` 没有子容器结构，该行是空头承诺。它被上表第 1 行（cell 加载/卸载）取代：**"换关卡"在我们的模型里 = 流送系统加卸载 cell，不换 World、不换环境**。

**为什么"雨和天空盒被继承"在这个结构下不可能发生**：

1. `SceneEnvironment` 是**数据**，与 `World` 同属一个 `SceneData` → 预览会话拿到的是 `SceneEnvironment{}`（默认无天空盒/无雨），不是"上一个场景留下的"；
2. 服务层**不再持有语义状态** → 渲染时"当前天空盒是谁"只能来自数据，"单例残留"这个概念消失；
3. 于是 `SceneEditor.cpp:1631-1663` 那套 `Clear() → Rebuild` 手工序列**整段删除**，不迁移、不保留 fallback。

**原子性**：换 `SceneData` = 换一个组合（指针级），World/Environment/Layout 天然同时生效；`RenderContext` 属视口、在视口侧同一步切换。**不存在"换了一半被渲染一帧"的窗口**。

**流送的原子性单独约束**：单个 cell 的加载/卸载各自原子（`Loading → Loaded`、`Unloading → Unloaded`），但**不做全局屏障**——流送本来就是渐进的，只要保证"已加载实体集合"每帧自洽即可（每个 cell 内部不出现半成品实体）。

---

## 九、迁移路径（v2：主线三步 + 两条可选轨道）

> 原则：每步**不要求下一步已完成**，每步结束时系统可运行；文档先行、代码分步。

### 9.1 主线（解决当前 bug 与真相唯一）

| 步 | 内容 | 触达点 | 风险 | 验证 |
|:--:|:--|:--|:--:|:--|
| **S0（止血，可选但推荐）** | 预览/角色会话创建时，把 `SceneEnvironment{}` 默认值推一次服务（等价于 `ClearSkybox` + 雾/雨回默认 + `Water().SetEnvironmentMap({})`） | `SessionRegistry::AttachSessionWorld` 或 `CharacterEditor` 装配收尾 | **低** | 打开场景 → 开角色预览 → 预览**无雨、无场景天空盒**；关预览回场景，环境**原样** |
| **S1** | 抽出 `SceneEnvironment`（数据）+ 控制器 `ApplyEnvironment(SceneData&, Services&)`；渲染消费点改为**读数据**而非读单例语义 | 新结构 + `SkyRenderer`/后处理/`FogManager`/`WaterManager` 消费点、`SceneTaskOrchestrator`（装配）、`SceneEditor`（导出四端） | **中** | ①重复 apply 幂等；②改数据后下一帧生效；③序列化四端往返不丢字段 |
| **S2** | 服务降级：`SkyboxManager`/`FogManager`/`WeatherManager`/`WaterManager` 去语义状态（只留资源缓存 + 上传入口），删掉 `Clear()/Shutdown()` 式语义重置 | 服务头/实现 + 全部 `GetInstance()` 消费点 | **中** | 连续开关场景/预览 10 次：无残留、无闪烁、句柄数回落 |

**S0 建议**：**用 S1 的接口形态写**（S0 就调用 `ApplyEnvironment(SceneEnvironment{}, services)`），这样 S0 不是一次性补丁，S1 只是把它提升为正式数据。

### 9.2 可选轨道 A：控制器收口（S3 / S4，可延后）

| 步 | 内容 | 触达点 | 风险 | 验证 |
|:--:|:--|:--|:--:|:--|
| **S3** | 删 `RenderScene`：`DescriptorHeaps/DeviceContext` 走上下文；三个 Manager 直取服务；`OnScenePreUnload` 随 S2 消失；`SceneManager` 收窄为 §七 接口 | `Bootstrap.cpp:655-664`、`Editor.cpp:145/831`、`SessionRegistry.cpp:49`、`EditorRenderPipelineSystems.cpp:333/379`、`Game.cpp:106/201/300/444`、`GameRenderPipeline.cpp:280/495/984` | **中高** | 编译通过 + 编辑器主视口/预览/Game 三个上下文渲染一致；13 处两级跳转全改直取、无空指针 |
| **S4（⚠️ 2026-12-05 晚：① 已提升为 W4）** | ①`EditorSession` 不再持 `SceneManager`，改持 `SceneData`；②`RenderContext` 改 per-视口 | `SessionRegistry`（`AttachSessionWorld`/`Activate`/`DestroySession`）、`EditorViewport`、`FrameDriver::SetRenderContext` 调用点 | **中高** | 多 Tab 各自独立；主视口 `EditorScene` 与预览视口 `Preview` **同时**存在且各自正确 |

> **v2 降级说明**：S4 的第 ① 项（会话不持控制器）**不是架构必要条件**——只要控制器确实无状态，会话多持一个指针无害。**优先做的是"S2 让控制器/服务真的无状态"**，① 收益边际，放到最后且可放弃。
> ⚠️ **2026-12-05 晚反转（用户定案）**：① 已**提升为正式步骤 W4** —— 因为会话当前持的 `sceneMgr` 里装着环境数据（`SceneEnvironment`），"会话应持数据"而不是"经控制器间接持数据"。见 `WorldControllerAndAssembler.md` §五。
> S4 的第 ② 项（`RenderContext` per-视口）是**能力缺口**（多视口同时不同 profile），与控制器无关，可按需单独提升优先级。

### 9.3 可选轨道 B：流送（cell 组件化，§五）

| 步 | 内容 | 依赖 | 风险 | 验证 |
|:--:|:--|:--|:--:|:--|
| **S5** | `StreamingLayout`（数据）+ cell 标记/状态组件 + 判定系统（AlwaysRun）+ 加载卸载（WithMessage） | **先定 §5.5 cell↔Block 关系**；建议在 S1 之后（环境数据稳定后） | **中高**（保存语义、卸载原子性） | ①相机移动触发加卸载；②保存以 layout 为准（未加载 cell 不丢）；③手放实体不被卸载；④连续移动无泄漏 |
| **S6** | 局部环境体积（§4.3）：`EnvironmentVolumeComponent` + 命中/混合 | S5 可选（体积可先不带 cellId） | **中** | 进入体积后参数渐变、离开复原；与全局基值混合正确 |

---

## 十、序列化与「反射缺席」的应对

### 10.1 现状定位

我们没有反射系统（属性声明即元数据），**短期内不做**（用户 2026-12-05 定）。这意味着序列化继续走**手写四端**（规则 23）：`Desc` + `to_json/from_json` + `SceneLoader::Parse*` + `ExportToDescription` + 装配侧。

### 10.2 两条降本路径（不依赖框架改造）

| 手段 | 做法 | 适用 |
|:--|:--|:--|
| **① 字段表驱动** | 数据块定义一张静态表 `{ jsonKey, 类型, 访问器, 默认值 }`，`to_json`/`from_json`/导出都**遍历表**、共用一个通用迭代器 | 字段多、结构扁平（`SceneEnvironment`） |
| **② 合并子结构** | 把相关字段合并（如 `AtmosphereParams{ fog, weather, hdr }`），一处进出一组 | 元素多、语义成组（`StreamingLayout` 的 cell 数组） |

**建议**：`SceneEnvironment` 用 ①（字段多且语义独立）；`StreamingLayout` 用 ②（本质是一组 cell 定义）。**这决定数据块该拆多细——设计阶段就要按此约束定，否则实现时才发现"四端 × 十几个字段"。**

### 10.3 明确不做的

- 不引入通用反射/属性系统（成本远超收益）；
- 不做"组件级通用序列化"（当前所有组件序列化都经 Desc，规则 23 已覆盖）；
- 不为流送设计新的文件格式——`StreamingLayout` 只是 `SceneDescription` 的一个新段。

---

## 十一、历史包袱淘汰清单（v2 新增，用户确认）

### 11.1 确认淘汰（6 项）

| # | 包袱 | 为什么是包袱 | 处置 |
|:--:|:--|:--|:--|
| 1 | **`SceneManager` 的「中心权威 / 持有环境与实体」定位** | 与「数据是权威、控制器只更新数据」直接冲突；且它列出的"持有"实际都是转发 | 淘汰定位：数据在 `SceneData`，控制器不持有 |
| 2 | **内部子模块化设想（`PhysicsScene` / `AudioScene` / `RenderScene`）** | 只有 `RenderScene` 落了地，而它是坏形态（指针中转）；ECS-first 下"场景在物理/音频领域的视角"应由**服务层 + ECS 组件**承担，不是场景管理器内部再挂子模块 | **放弃该方向**，不按子模块化演进 |
| 3 | **`RenderScene` 作为独立对象** | 三问定生死：非数据、非控制、半服务（§六） | 淘汰，职责三分归位 |
| 4 | **`SceneTransition::Additive` + `PrepareSceneSwitch` 引擎级枚举** | 在 ECS-first + cell 流送下，"叠加加载" = **只 spawn 不 despawn**，应由流送系统（cell 注入/卸载）或编辑器操作表达，**不该是引擎级场景枚举** | 淘汰；"叠加"语义由 §五 承接 |
| 5 | **「`SceneManager` 是场景序列化器」的自称** | 序列化该有明确一层（`SceneSerializer`：`SceneDescription ↔ SceneData` 纯函数）；控制器兼职会造成职责漂移 | 淘汰自称，序列化独立 |
| 6 | **`EditorStateFile`** | 文档自身已标"即将废弃"（`SceneSnapshot.md` 关联栏） | 淘汰，状态合并进会话/文档模型 |

### 11.2 保留但降级

| 项 | 降级方式 |
|:--|:--|
| `SceneSnapshot` 承载场景/环境状态 | 降级为**文档 UI 状态**（相机/选中/滚动）；环境住 `SceneEnvironment`，不进快照 |
| `SceneWorldIsolation.md` 的「每会话 `World` + **`SceneManager`**」 | 前半（每会话 World）有效；后半（会话持控制器）降级为可选（§9.2 S4 ①） |
| `Prefab`（文档存在、能力未落地） | 降级为"实体模板 + 实例化"，与跨文件 GUID 引用方案合并考虑；**本轮不作为本设计的依赖** |

### 11.3 不是包袱（别误伤）

| 项 | 为什么保留 |
|:--|:--|
| `SceneStateMachine.md` 的「场景文件 = 扁平纯容器」 | 与 `SceneEnvironment` 完全一致，是资产设计 |
| `World.md` 的「World 不提供业务语义」 | 正因这条，环境才是**并列数据块**而非塞进 World——是我们的优势约束 |
| `RenderContext` 全局单一 | 是**能力缺口**（待改 per 视口），不是历史残留 |
| `sceneId` 过滤 / `SceneTagComponent` | 已由"每会话 World"取代 → 属**已退役历史**，文档保留作教训，**不要再当作现有约束** |
| `BlockComponent` | 现有能力，可能在 cell 流送中复用（§5.5），需先定关系 |

---

## 十二、与既有文档的口径关系（只标状态，不删原文）

| 文档 | 既有口径 | 本文关系（v2） |
|:--|:--|:--|
| `SceneManager.md` §1.2 目标 1 | 「SceneManager 是运行时场景的**中心权威** — 持有实体清单、环境状态、生命周期状态」 | ⚠️ **淘汰该定位**（§11.1#1）：数据是权威（`SceneData` = World + SceneEnvironment + StreamingLayout），控制器不持有数据。原文"Scene 是活体状态（ECS 实体 + 环境 + 光照 + 天空盒）"与本文一致，保留 |
| `SceneManager.md` §1.2 目标 5 | 「内部按领域拆分为 `PhysicsScene` / `AudioScene` / `RenderScene` 等子模块」 | ⚠️ **放弃该方向**（§11.1#2）：领域视角由**服务层 + ECS 组件**承担，不再在场景管理器内部挂子模块 |
| `SceneManager.md` 标题/概述 | 「场景序列化器」 | ⚠️ **淘汰自称**（§11.1#5）：序列化独立为 `SceneSerializer` 纯函数 |
| `SceneWorldIsolation.md` | 每会话独立 `World` + `SceneManager` 已落地 | ✅ 前半有效（每会话独立 World）；后半（会话持控制器）降级为可选（§9.2 S4①）。⚠️ **2026-12-05 晚**：S4① 已提升为正式步骤 **W4**（`WorldControllerAndAssembler.md` §五） |
| `SceneIsolation.md` | 评估记录（A 方案 = 独立 World） | 无冲突，历史记录保留 |
| `SceneSnapshot.md` | 快照承载场景切换状态 | ⚠️ **收窄**：环境不进快照（住 `SceneEnvironment`），只留文档 UI 状态 |
| `SceneStateMachine.md` | 场景文件 = 扁平纯容器（实体/环境/依赖） | ✅ 完全一致；`StreamingLayout` 只是该容器的**新增段**，不改变"扁平纯容器"结论 |
| `World.md` | World 是 ECS 绝对源头，**不提供业务语义** | ✅ 所以 `SceneEnvironment` / `StreamingLayout` 与 World **并列**，不塞进 World |
| `../editor/documents/EditorDocumentModel.md` | 会话 = 文档；预览实体与场景实体同构 | ✅ 一致；本文只改"会话持什么"，且该改动已降级为可选 |
| `../rendering/RenderPipelineSpecification.md` | 渲染管线五层模型 / 桶与材质槽 | ✅ 无冲突：`RenderContext` per-视口是视图层粒度调整，不触桶模型 |
| `Engine/Scheduler/RenderContext.h` 注释 | 「上下文决定剔除与各类 PASS 是否开启」 | ✅ 一致；本文只改**粒度**（全局单一 → per-视口） |

---

## 十三、风险与未决

| # | 问题 | 现状 / 建议口径 |
|:--:|:--|:--|
| 1 | **Game 端与编辑器口径不一致**（单 World vs 每会话 World） | 在数据模型下统一：Game 端 = 「当前只有一个 `SceneData`」。不冲突，但需明确 Game 是否要"切关卡即换 World" |
| 2 | **天气是状态机，不只是参数** | `SceneEnvironment.weather` 只存**参数**（目标雨强/湿度/闪电倍率）；渐变推进、雨天关 CSM 等**状态机仍在服务层**，由数据驱动。禁止把状态机塞进数据（数据必须可序列化） |
| 3 | `SceneManager` 退役/收窄的波及面 | `SceneMgr` 引用面较大；其中渲染层依赖场景管理器（层级味道），S3 应一并改为依赖 `Registry`/`RenderSlotCache` |
| 4 | `RenderSlotCache::MarkDirty` 归属 | 现状是 `SceneManager::RemoveEntity` 顺带 MarkDirty。S3 后改为 Registry 变更回调或显式 `NotifyWorldChanged()`，**不要**让 Builder 每帧自己判断 |
| 5 | 资源句柄生命周期 | `SceneEnvironment` 只存资产引用/句柄 → 换数据时谁 `Release`？沿用 `GpuWorkItem` + fence（规则 11/26），禁止 Controller 直接调 `GpuResourceManager::Release` |
| 6 | 多视口 `RenderContext` 改造面 | 全局单值 → per-视口，要求 PASS 执行能按视口走两套 profile，**帧驱动器循环结构可能要改**（本设计里唯一可能动帧调度的部分） |
| 7 | `SceneState` 归属 | 属"控制"（生命周期跟踪），不进数据；可留在 Controller，或独立 `SceneLifecycle`。**`PrepareSceneSwitch` 随 Additive 一并淘汰**（§11.1#4） |
| 8 | 切换的 fence 时机 | 换 `SceneData` 后旧 World 实体销毁 + GPU 资源回收需要 fence；建议"切换请求 → 等 fence → 生效"两段式，避免新 scene 首帧读到旧资源 |
| 9 | **cell 与 `BlockComponent` 的关系未定**（§5.5） | 三种口径（复用 / 分层 / 独立）待定；**建议实现前先定**，否则实体标记、空间索引、保存语义都会受影响 |
| 10 | **流送的保存语义**（§5.4#1） | 保存必须以 `StreamingLayout` + 内容描述为准，不能以"当前已加载实体"为准；编辑器编辑期需"全量加载/流送暂停"开关 |
| 11 | 局部环境体积的混合规则 | 多体积重叠时的权重归一化方式（距离衰减 / 显式权重 / 优先级覆盖）未定；建议先只支持"单个无界体积作为全局覆盖"，再加有界混合 |
| 12 | 流送的每帧预算 | "每帧最多提交 N 个 cell"的 N 与判定的空间索引复用（与剔除同源）需要实测调参 |

---

## 十四、验证清单（各步落地后人工执行）

### 14.1 主线（S0~S2）

1. **预览干净**：打开含天空盒+雨的场景 → 开角色预览 → 预览**无场景天空盒、无雨**；关预览回场景，环境**原样恢复**（不需要快照）；
2. **环境跟随数据**：改 `SceneEnvironment` 的天空盒/雾密度 → 下一帧生效，无需重启场景；
3. **幂等**：同一个 `SceneEnvironment` 连续 apply 3 次，画面与资源句柄不变（无重复创建）；
4. **序列化往返**：场景保存/重载，`sceneEnvironment`（ambient + skybox + fog + weather + hdr + waterEnvMap）逐字段一致（规则 23 四端）；
5. **无泄漏**：连续开关 10 次场景/预览，`GpuResourceManager` / 各 Manager 活跃数回落，无线性增长；
6. **零清理序列**：全仓不再出现 `ClearSkybox()` + `SetSkybox()` 的手工 Clear→Rebuild 配对（S2 后应为 0 处）。

### 14.2 控制器收口（S3 / S4，若做）

7. **三上下文一致**：编辑器主视口 / 预览 / Game 渲染一致，无空指针（13 处两级跳转改直取后）；
8. **多视口并存**：主视口（`EditorScene`）+ 预览视口（`Preview`）**同时**显示各自正确内容。

### 14.3 流送与局部环境（S5 / S6，若做）

9. **流送触发正确**：相机移动使 cell 进入/离开视距 → 实体增删正确，画面无空洞、无残留；
10. **保存不固化**：在 cell 部分加载状态下保存 → 重新打开，**未加载 cell 的内容完整**（以 layout 为准）；
11. **手放实体安全**：用户手动添加的实体不带 `cellId` → 永远不被流送卸载；
12. **卸载无泄漏**：连续来回移动 20 次，实体数与 GPU 句柄数不随次数增长（fence 回收生效）；
13. **局部环境混合**：进入体积后参数按权重渐变、离开复原；全局基值改变时体积覆盖仍正确。

---

## 十五、相关文档

- `SceneManager.md` — 场景管理器（本文淘汰其「中心权威 / 子模块化 / 序列化器自称」三处口径，见 §十二）
- `SceneWorldIsolation.md` — 每场景/每会话独立 World（已落地；控制器归属部分被本文降级）
- `World.md` — World 是 ECS 绝对源头（环境与流送布局与之并列）
- `SceneStateMachine.md` — 场景文件 = 扁平纯容器（`StreamingLayout` 为其新增段）
- `SceneSnapshot.md` — 快照（本文收窄其职责为文档 UI 状态）
- `SceneFileAndLoading.md` §8 — 编辑器序列化已知缺口
- `AssetPipeline.md` — 构建管线（流送内容复用此管线）
- `../editor/documents/EditorDocumentModel.md` — 会话/文档模型
- `../core/InitializationOrder.md` — Bootstrap 装配顺序（S3 触达）
- `../rendering/RenderPipelineSpecification.md` — 渲染管线五层模型（视图层粒度参照）
- `../../.atomcode.md` 规则 3（AlwaysRun vs WithMessage）、规则 23（四端一致性）、规则 11/26（资源释放与命令池配对）

---

## 十六、实施步骤（`SceneManager` / `RenderScene` / `RenderContext`）

> 状态：📋 **步骤规划（2026-12-05 用户确认），未实施**
> 范围：只处理这三个对象的落地；**流送（§五）与局部环境体积（§4.3）不在本轮范围**，属未来项。
> 纪律：**每步一个独立提交（人工执行）**；每步结束时系统可运行、可回滚到上一步。

### 16.1 三个对象的处置结论

| 对象 | 结论 | 依据 |
|:--|:--|:--|
| **`SceneManager`** | **不删，收窄**：保留为无状态控制器（装配/卸载/应用环境），删掉实体转发、环境字段、`RenderScene` 宿主、零逻辑转发与"序列化器"兼职 | §七、§11.1 |
| **`RenderScene`** | **融化后删除**：`DescriptorHeaps/DeviceContext` 归上下文，三个 Manager 归服务，`OnScenePreUnload` 随服务去语义状态而失效 | §六（三问定生死） |
| **`RenderContext`** | **改按视口**：从帧驱动器全局单值改为每视口持有，`Idle` / `Preview` / `EditorScene` 各自成立 | §十三#6、§9.2 |

### 16.2 三条硬依赖（决定顺序）

1. **环境数据必须先落地**，否则 `SceneManager` 的 env 字段无处可去，删它就是删功能（Step 0 → Step 1 → Step 4）；
2. **`RenderScene` 的删除必须排在"服务去语义状态"之后**——`OnScenePreUnload` 的两句清理（`LightManager::Clear` + `ReflectionProbeManager::Shutdown`）是在给"服务持语义状态"打补丁；服务不持语义状态后它才**自然失效**，此时删掉不是丢逻辑（Step 2 → Step 3b）；
3. **`RenderContext` 与其他步骤无依赖**，但要动帧调度、风险最高 → **始终最后做**，且不与前几步混在同一次改动里（Step 5）。

### 16.3 步骤清单

#### Step 0 — 地基：`SceneEnvironment` 数据块（影子数据，不改行为）

| 项 | 内容 |
|:--|:--|
| 做什么 | 新增 `SceneEnvironment`（`skybox` / `ambient` / `AtmosphereParams{fog, weather, hdr}` / `waterEnvMap`，按 §十 用**合并子结构**降低枚举面）+ 默认值；临时挂在 `SceneManager` 上作成员；补齐序列化四端 |
| 不做什么 | **渲染侧一行不改**（数据存在但无人消费），先验证序列化正确性 |
| 触达 | 新结构 + `SceneDescription`（新增段）+ `SceneLoader::Parse*` + `ExportToDescription` + 装配侧 |
| 验收 | 编译通过；**画面零变化**；保存→重载，`sceneEnvironment` 逐字段往返一致 |
| 风险 / 回滚 | **低** / 纯新增，删除即可 |

#### Step 1 — 环境切源：消灭双真相

| 项 | 内容 |
|:--|:--|
| 做什么 | 实现控制器 `ApplyEnvironment`（幂等：把数据推到服务）；渲染消费点（天空盒 / 后处理 / 雾 / 水面环境图）改为**读数据**；`SceneManager::m_skybox/m_environment` 降级为转发 |
| 触达 | `ApplyEnvironment` 实现 + `SkyRenderer`/后处理/`FogManager`/`WaterManager` 消费点 + 装配与导出 |
| 验收 | ①改 `SceneEnvironment` → 下一帧生效；②连续 apply 3 次幂等（不闪、不重建资源）；③预览显示默认值、**不继承**场景环境；④序列化往返仍一致 |
| 风险 / 回滚 | **中** / 保留旧字段双写一期，确认稳定后删除 |
| 收益 | 当前 bug（预览继承雨 + 天空盒）**在这一步根治** |

#### Step 2 — 服务去语义状态

| 项 | 内容 |
|:--|:--|
| 做什么 | `SkyboxManager`/`FogManager`/`WeatherManager`/`WaterManager` 只留资源缓存与上传入口，删"当前值"字段与 `Clear()/Shutdown()` 式语义重置；删除编辑器里那套 `Clear() → Rebuild` 手工序列（`SceneEditor.cpp:1631-1663`） |
| 触达 | 四个服务头/实现 + 全部 `GetInstance()` 消费点 + 编辑器切换流程 |
| 验收 | 连续开关场景/预览 10 次：无残留、无闪烁、句柄数回落；全仓不再出现 `ClearSkybox()+SetSkybox()` 配对 |
| 风险 | **中** — 这是 Step 3b 的**前置条件** |

#### Step 3 — 融化 `RenderScene`（拆两小步）

| 子步 | 内容 | 验收 | 风险 |
|:--:|:--|:--|:--:|
| **3a** | 13 处 `GetRenderScene()->GetXxx()` 改为**直取**上下文或服务（机械替换，类先保留） | 编译通过；编辑器主视口/预览/Game 渲染一致；`RenderScene` 变零调用 | 中（面广但机械） |
| **3b** | 删除 `RenderScene` 类 + `SceneManager` 的宿主字段与 `GetRenderScene()`；`OnScenePreUnload` 直接删（Step 2 已使其无意义） | 全仓零引用；无空指针 | 低 |
| **硬依赖** | 3b **必须在 Step 2 之后**；3a 可独立先做 | | |

#### Step 4 — `SceneManager` 收窄（可拆 4 个独立提交）

| 子步 | 内容 | 说明 |
|:--:|:--|:--|
| **4a** | 删实体转发（`CreateEntity`/`CreateEntities`/`RemoveEntity`/`RemoveAllEntities`），消费者改直接用 `World` | 最大面（§十三#3 记录的约 33 处引用），机械替换；`MarkDirty` 改为显式 `NotifyWorldChanged()` |
| **4b** | 删零逻辑转发：`GetRegistry()` / `GetAtmosphereLayer()` / `SetWorld()` | 消费者各自直取 |
| **4c** | 删 `PrepareSceneSwitch` + `SceneTransition`（含 `Additive`） | 包袱淘汰 §11.1#4；"叠加"语义未来由流送（§五）表达 |
| **4d** | 定稿控制器接口：`LoadScene` / `UnloadScene` / `ApplyEnvironment` / `SwitchScene` + `SceneState`；序列化独立为 `SceneSerializer` | 淘汰"序列化器自称" §11.1#5 |

验收（每小步）：编译通过 + 编辑器与 Game 各跑一遍基本场景加载/切换；4c 后全仓无 `Additive` 引用。

> **实施记录（2026-12-05）**：
> - **Step 3 已落地**：13 处 `GetRenderScene()->GetXxx()` 全部改直取（光源/AO → 单例；探针 → 新增 `GameContext::ReflectionProbeMgr`；Heaps/Device → 上下文已有）；`RenderScene.h/.cpp` 已删除；`SceneManager` 的宿主字段与 `GetRenderScene()` 已移除。`OnScenePreUnload` 全工程 0 调用者，随类一并删除（服务去语义状态后已无意义）。
> - **Step 4a 已落地**：实体转发 4 个 API 删除；7 处调用（SceneEditor/OutlinerPanel/GameSceneManager）改为直接对 `World` 调用，并新增显式副作用出口 `SceneManager::NotifyWorldChanged()`（原"转发时顺带 MarkDirty"的显式化）。
>   ⚠️ **2026-12-05 晚反转（用户定案）**：本步**回退**——实体 CRUD 便捷方法收回世界控制器（内部自动 `NotifyWorldChanged`），理由是"变更通知不能退化为调用方纪律"（7 处手工配对即为证据）。设计与回退清单见 `WorldControllerAndAssembler.md` §二。
> - **Step 4b 按影响面调整**：`GetAtmosphereLayer()`（0 调用者）已删；**`GetRegistry()` 保留**（31 处消费者，它是 World 的数据访问器而非控制接口，删除只增噪声）；**`SetWorld()` 保留**（唯一调用者是场景 World 销毁路径的重绑，属生命周期口，不是"每场景切换开关"）。两者理由已写进头文件注释。
> - **Step 4c 已落地**：`SceneTransition`（含 `Additive`）与 `PrepareSceneSwitch` 删除（0 调用者）。
> - **Step 4d 落地形式为口径**：`SceneManager` 原本就没有序列化代码，"序列化器"自称已从类注释删除，并写明 `SceneDescription ↔ 数据` 由 `SceneLoader` / `SceneTaskOrchestrator` / `ExportToDescription` 承担；**未**新造 `SceneSerializer` 类（无代码可迁，避免空类）。

#### Step 5 — `RenderContext` 按视口（最后做，风险最高）

| 子步 | 内容 | 风险 |
|:--:|:--|:--:|
| **5a** | 数据结构：视口持有自己的 `RenderContext`；`FrameDriver` 支持"按视口取 profile"（先允许视口覆盖全局默认） | 中 |
| **5b** | 帧循环按视口切 profile（`EditorScene` 主视口 + `Preview` 预览视口 + 无文档 `Idle` 同时成立） | 中高（唯一动帧调度的改动） |

验收：主视口与预览视口**同时**显示各自正确内容；无文档时编辑器外壳仍渲染（`Idle` 的 `DerivedCollect` + `UI` 保留）。

### 16.4 三个对象在各步中的状态演变

| 步 | `SceneManager` | `RenderScene` | `RenderContext` |
|:--|:--|:--|:--|
| Step 0 | 多一个 `SceneEnvironment` 成员（临时持有） | 不动 | 不动 |
| Step 1 | env 字段降为转发 | 不动 | 不动 |
| Step 2 | 不动（其清理逻辑失去对象） | 清理逻辑失去意义 | 不动 |
| Step 3 | 删宿主字段与 `GetRenderScene()` | **融化 → 删除** | 不动 |
| Step 4 | **收窄为控制器** | — | 不动 |
| Step 5 | — | — | **per-视口化** |

### 16.5 里程碑（可中途停下交付）

| 里程碑 | 包含 | 达成后能说什么 |
|:--|:--|:--|
| **M1**（Step 0 + 1） | 环境数据化 + 切源 | 「预览不再继承场景环境」根治；环境只有一个真相 |
| **M2**（Step 2 + 3） | 服务去语义 + 融化包装层 | 旧包装层彻底消失，且不是丢逻辑而是逻辑归位 |
| **M3**（Step 4） | 控制器收窄 | 控制器只剩"操作世界"的职责，序列化独立 |
| **M4**（Step 5） | 多视口 profile | 主视口与预览可各自使用不同 PASS 集合 |

### 16.6 与 §九「迁移路径」的编号映射（避免两套编号混淆）

§九 是**能力迁移视角**（S0~S6，含流送与局部环境），本节是**三对象的落地视角**（Step 0~5）。对应关系：

| §九 | §十六 | 说明 |
|:--|:--|:--|
| S0 止血 | Step 1 的前置小补丁 | 建议直接用 `ApplyEnvironment` 形态写（§9.1） |
| S1 | **Step 0 + Step 1** | 环境数据化 + 切源 |
| S2 | **Step 2** | 服务降级 |
| S3 | **Step 3 + Step 4** | 删 `RenderScene` + 收窄 `SceneManager` |
| S4（可选） | **Step 5**（`RenderContext` 部分）；「会话不持控制器」不排入 | S4① 已降级为可选（§9.2）。⚠️ **2026-12-05 晚提升**：「会话不持控制器」升为正式步骤 **W4**，见 `WorldControllerAndAssembler.md` §五 |
| S5 / S6 | **不在本节范围** | 流送 / 局部环境体积属未来项 |

### 16.7 执行纪律

1. **一步一提交**，人工执行；单步内不要把"数据改动"与"帧调度改动"混在一起；
2. **每步先看上一里程碑是否稳定**（M1 不稳不进 M2）；
3. **编译由人工执行**（按项目规则），本文只给验收现象，不预设"能编译即通过"；
4. **回滚点**：Step 0/4 纯新增或纯删除，回滚成本低；Step 1/2 有"双写过渡期"，回滚靠保留旧字段；Step 5 需保留"全局单值 fallback"直到 5b 验证通过。


