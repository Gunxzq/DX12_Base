# 世界数据分层规范（CORE）— World ⊃ Background / Scene / Character

> 状态：✅ **规范（2026-12-06 口径统一定稿）**。已核准动 CORE；两层命名分工（资产描述 `SceneEnvironment` / 内存模型 `WorldEnvironmentData`）与覆盖语义见 §三、§六。
> **实施状态（2026-12-06 实测）**：C1 ✅、C4 ✅（含编辑器接入）、C5 ✅、C6 ✅（含会话单例化）；C2 **已取消**；C3 **明确保留**；另新增**会话结构定案**（会话 = World + `WorldEnvironmentData`）。逐项见 §九「实施状态快照」。
> **范围**：只覆盖 **引擎 CORE**（`Engine/`）。**编辑器运用（`Editor/`）暂搁置**，本文只规定 CORE 侧必须成立的形状与边界；编辑器如何适配在 §九 中列为"后续阶段"。
> **准入规则**：本规范的 §一~§五 与 §十（验收标准）**未获核准前，不允许改动 `Engine/` 下任何相关类型**。
> 关联：`WorldControllerAndAssembler.md`、`SceneDataAndController.md`、`AssetPipeline.md`、`World.md`
> 取代：本文上一版（候选方案稿）的 §三「候选分层方案」降级为 §十一 附录（保留取舍记录）。

---

## 〇、一句话定义（先钉死四个词）

| 词 | 一句话 | 归属层 | 禁止含义 |
|:--|:--|:--|:--|
| **World** | 会话/关卡持有的**容器**：一个实体容器 + 一份环境（`WorldEnvironmentData`） | 运行时（`Engine/World/`） | ❌ 不得指"磁盘上的场景文件" |
| **Environment** | 整个世界的**全局环境**：天空盒、天气、雾、环境光、HDR。内存模型 = `WorldEnvironmentData`；资产描述 = `SceneEnvironment` | 运行时数据（属 World） | ❌ 不得指"场景内的体积雾/后处理体积"（那是场景内实体） |
| **Scene** | **场景内容与场景资产**：场景元数据（路径/依赖/流送布局/块划分）、`.scene` 格式、构建管线 | 资产 + 构建管线 | ❌ 不得指"世界容器"（反例：现 `SceneManager`、`SceneState`） |
| **Character** | **角色内容与角色资产**：`.character` 格式、角色构建产物 | 资产 + 构建管线 | ❌ 不得指"场景的一部分"（角色属于 World，不属于 Scene） |

**层级关系（唯一正确读法）**：

```
WorldData（会话/关卡持有，控制器非拥有）
├── entities    : ECS::World            ← 实体容器（场景实体与角色实体共存）
└── environment : WorldEnvironmentData  ← 全局环境（内存模型；含服务层资源句柄）

SceneData（会话/文档持有，**不在 WorldData 内**）
└── 场景资产记账：sceneFilePath / 原始依赖与材质清单 / 块划分 / worldConfig
```

> **为什么背景属 World 而不属 Scene**：一个 World 里同时装场景内容和角色；若背景挂 Scene，则"角色预览的 World 没有 Scene"时背景无处安放（现状正是因此造出了 `CharacterEnvironment`）。大型引擎主流同向：Godot `World3D.environment`、Frostbite `WorldRenderSettings`、UE `WorldSettings`。

---

## 一、术语与用词规则（规范性）

| # | 规则 | 强度 |
|:--:|:--|:--:|
| T1 | 运行时容器、容器级状态、控制器，一律 `World*` 前缀 | **MUST** |
| T2 | 全局背景参数，一律 `Background*` 前缀（不再用 `SceneEnvironment`） | **MUST** |
| T3 | 场景元数据、`.scene` 资产、场景构建管线，一律 `Scene*` 前缀 | **MUST** |
| T4 | 角色资产与角色构建管线，一律 `Character*` 前缀 | **MUST** |
| T5 | 不得出现"把容器级东西命名为 `Scene*`"的新类型（存量按 §八 映射表迁移） | **MUST NOT** |
| T6 | 不得新建"第二套背景数据"（渲染侧快照除外，见 I7） | **MUST NOT** |

---

## 二、数据所有权与生命周期（CORE 视角）

### 2.1 现状（实测，作为迁移基线）

| 位置 | 现状 | 所有者 |
|:--|:--|:--|
| `Bootstrap` | 持有一个 `SceneManager` **值成员**（默认实例），`GameContext::SceneMgr` 指向它 | Bootstrap |
| `Editor::SessionRegistry` | 每会话 `make_shared<SceneManager>()`，`Activate` 时换 `GameContext::SceneMgr` 指针 | 每会话 |
| `Game::GameWorld` | 持有 `GameSceneManager`；其 `m_sceneMgr` 是**非拥有指针**（`Initialize` 注入） | Bootstrap 的实例 |
| `SceneManager::m_world` | **非拥有指针**，指向别处创建的 `ECS::World` | 外部（Bootstrap / 会话） |

**结论**：现状是**多实例**模型（默认 1 + 每会话 N），且**控制器不拥有数据**。

### 2.2 目标（CORE 规范）

| 对象 | 所有权 | 生命周期 |
|:--|:--|:--|
| `WorldData` | **由持有方拥有**（CORE 内：Bootstrap/Game 的 World 持有者；编辑器侧：会话——**本期不改**） | 随持有方 |
| `WorldData::entities` | `WorldData` 拥有（`std::shared_ptr<ECS::World>`，与既有 `EditorSession::world` 可共享） | 随 `WorldData` |
| `WorldData::environment` | `WorldData` 值持有（`WorldEnvironmentData`：参数 + 服务层资源句柄） | 随 `WorldData` |
| `SceneData` | **会话/文档**持有（**不进 `WorldData`**） | 随会话 |
| `WorldController` | **上下文持有（唯一实例）** | 进程 |
| `WorldController` 的数据访问 | **只持"当前活跃 `WorldData*`"（非拥有）** | 由持有方设置 |

**关键边界（必须写清，否则 CORE 改动会破坏编辑器）**：

> **CORE 阶段只做"数据分层 + 控制器改为不拥有数据"**，**不做"唯一实例化"**。
> 原因：编辑器现在依赖"每会话一实例"（`SessionRegistry` 创建并换绑）。若 CORE 直接把控制器改成全局唯一并删除 per-session 实例，编辑器编译/运行都会断。
> "唯一实例"属于 §九 的**后续阶段**（编辑器改完后另行验收）。

---

## 三、精确类型清单（CORE）

> 命名空间与文件路径即契约；名字不含糊是"极其明确"的第一要求。

| 类型 | 命名空间 | 文件（目标） | 职责 | 状态 |
|:--|:--|:--|:--|:--|
| `WorldData` | `DX12Engine::World` | `Engine/World/WorldData.h`（新） | 运行时世界的数据聚合：`entities` + `environment`（**不含 `SceneData`**） | 新建 |
| `WorldEnvironmentData` | `DX12Engine::World` | `Engine/Renderer/World/TaskOrchestrator/ConstructData.h`（**原地保留，不单独拆文件**） | **世界环境的内存模型 + 构建产物**：全局环境参数 + 服务层资源句柄（天空盒纹理/网格，专供 `SkyboxManager`）。**不是 ECS 组件**，能由 ECS 体系处理的内容一律不进它 | 已有（本版即符合规范） |
| `SceneEnvironment` | `DX12Engine::Resource` | `Engine/Asset/Definitions/SceneDescription.h`（**保留原名**） | **资产描述层**：`.scene` 的 `sceneEnvironment` 段，JSON 契约（值语义 + 资产引用 + 手动 to/from_json）；**不得出现任何资源句柄**；解析期额外记录“哪些字段被提供”（掩码） | 保留 |
| `SceneData` | `DX12Engine::World` | `Engine/World/SceneData.h`（新） | 场景**资产记账**：场景文件虚拟路径、原始依赖/材质清单缓存、块划分/世界范围配置。**由会话/文档持有，不进 `WorldData`** | 新建（字段最小集，见下） |
| `WorldController` | `DX12Engine::World` | `Engine/World/WorldController.{h,cpp}`（由 `Engine/Scene/SceneManager.*` 迁移改名） | 控制器：CRUD（唯一入口）+ 背景应用/捕获 + 装配入口调用 | 迁移改名 |
| `WorldState` | `DX12Engine::World` | 同上（`WorldController.h`） | 容器生命周期状态（原 `SceneState`） | 迁移改名 |
| `WorldLifecycleEvent` | `DX12Engine::World` | 同上 | 容器生命周期事件（原 `SceneLifecycleEvent`） | 迁移改名 |
| `EntityChangeEvent` | `DX12Engine::World` | 同上 | 实体变更事件 | 迁移（命名已合规，仅换目录/命名空间） |
| `SceneConstructData` | `DX12Engine::Scene` | `Engine/Scene/SceneConstructData.h`（保留） | 场景**装配产物**（最小集，见 §三.2） | 瘦身 |
| `CharacterConstructData` | `DX12Engine::Scene` | `Engine/Scene/CharacterConstructData.h`（保留） | 角色**装配产物**（最小集） | 瘦身（删 `environment`） |
| `SceneAssembler` / `CharacterAssembler` | `DX12Engine::Scene` | `Engine/Scene/*Assembler.{h,cpp}`（新） | 产物 → ECS 实体/组件 | 新建 |

### 3.1 `WorldData` 字段（规范性）

```cpp
namespace DX12Engine::World {
struct WorldData {
    std::shared_ptr<ECS::World> entities;      // 实体容器（场景实体 + 角色实体共存）
    WorldEnvironmentData        environment;   // 世界环境（内存模型；默认构造 = 引擎默认值）

    // 运行时真正需要的、**已解析**的派生配置（不是 SceneData 整体）
    //   例：空间索引范围 / 块划分 → 由 SceneData 的配置解析后落到这里
    // std::optional<SpatialConfig> spatial;
};
}
```

- **MUST**：`environment` 为**值成员**（可整块替换、可逐字段覆盖）；
- **MUST NOT**：`WorldData` 内出现 `SceneData`、控制器指针、`Renderer::*` 类型、Manager 指针；
- **MUST NOT**：`WorldData` 承载"下次保存要原样写回"的资产记账（那属 `SceneData`）。

> **判据**：**"下次保存要写回的东西"归 `SceneData`（会话持有）；"这一帧要用的值"归 `WorldData`。**

### 3.2 装配产物字段（最小集，规范性）

```cpp
struct SceneConstructData {
    // ① 路由身份（统一 ConstructIdentity）
    ConstructIdentity id;
    // ② 装配输入（实体 + 句柄）
    std::vector<Resource::EntityDesc> entities;
    std::unordered_map<std::string, Resource::GeometryHandle> geoMap;
    std::unordered_map<std::string, Resource::MaterialHandle> matMap;
    // ③ 世界环境（World 级；构建器产出的**内存模型**，含服务层资源句柄）
    WorldEnvironmentData environment;
};
```

**关于产物里的环境（2026-12-06 口径）**：

- `environment` 是 `WorldEnvironmentData`（内存模型），**允许**携带 `skyboxTextureHandle` / `skyboxGeometryHandle` —— 它们专供 `SkyboxManager`，是"可直接应用"的输入，**不是 ECS 组件**；
- 产物**不得**携带会话路径、原始依赖/材质清单、块划分/worldConfig（那些属 `SceneData` 的资产记账）；
- 路径 → 资源句柄的解析发生在编排器（场景线）；**角色线不产出 `environment`**。

**必须删除的字段**（迁移去向见 §八）：
`SceneConstructData::skybox`、`::environment`（旧 `SceneEnvironment` 副本）、`::blockConfig`、`::worldConfig`（场景元数据）、`::sceneFilePath`（会话记账）、`::originalDependencies`、`::originalMaterials`、`::baseURL`（导出记账）；
`CharacterConstructData::environment`（`CharacterEnvironment`，删除后角色预览使用所在 World 的 `environment`）。

---

## 四、不变量（可静态/机械检查，编号即引用名）

> 注：I1 / I2 / I5 的检查目标文件（`Engine/World/*.h`）**为待建**；文件建成后这些检查立即生效。
> I4 的检查在迁移完成后才应为空——现状仍有 4 处绕过调用（`SceneEditor.cpp:315`、`:1856`、`OutlinerPanel.cpp:514`、`GameSceneManager.cpp:136`），属"迁移基线"，不是放行条件被豁免。

| # | 不变量 | 检查方式 |
|:--:|:--|:--|
| **I1** | `WorldData` / `SceneData` 头文件**不 include 任何 `Renderer/`**（`WorldEnvironmentData` 现随 `ConstructData.h` 定义、含 `Renderer/Material/MaterialHandle.h`，属**已知例外**：它同时是构建产物，等 C5 迁 `Engine/World/` 时再收口） | `grep -n "Renderer/" Engine/World/WorldData.h Engine/World/SceneData.h` 应为空；`ConstructData.h` 的 `Renderer/` 引用计入例外清单 |
| **I2** | 环境数据**两份结构各恰一份**：资产描述 `Resource::SceneEnvironment`（无资源句柄）+ 内存模型 `World::WorldEnvironmentData`（参数 + 服务句柄）；**禁止第三份或别名副本**（`BackgroundDesc`/`BackgroundData` 改名方案**已取消**） | `grep -rn "struct SceneEnvironment\|struct WorldEnvironmentData"` 各命中一次；`grep -rn "BackgroundDesc\|BackgroundData"` 应为 0 |
| **I3** | 环境数据的**唯一真相**是 `WorldData::environment`；渲染侧 `Renderer::Environment::AtmosphereParams` 只能是**快照视图** | 服务侧（Fog/Weather/Skybox/HDR）不得有"当前值"作为外部读取来源（除渲染帧内取值） |
| **I4** | 实体 CRUD 只有**一个入口**：`WorldController::CreateEntity/CreateEntities/RemoveEntity/RemoveAllEntities`，且内部必须触发 `NotifyWorldChanged()` | `grep -rn "GetWorld()->CreateEntity\|GetWorld()->RemoveAllEntities\|GetWorld()->DestroyEntity"` 在 `Engine/` 应为空 |
| **I5** | `SceneData` **不含任何环境数据**（不得出现 `WorldEnvironmentData` / `SceneEnvironment` 字段） | `grep -n "Environment" Engine/World/SceneData.h` 应为空 |
| **I6** | 装配产物只含 §三.2 的字段；`environment` 允许带**服务层资源句柄**（专供 `SkyboxManager`），但**不得**出现会话路径、依赖清单、块划分/worldConfig | 对 `SceneConstructData`/`CharacterConstructData` 逐字段核对 |
| **I7** | 控制器**不拥有** `WorldData`（只持非拥有指针）；`WorldData` 的销毁由持有方负责 | 代码审阅：控制器无 `unique_ptr<WorldData>`/`shared_ptr<WorldData>` 成员 |
| **I8** | 装配器与控制器**不写全局渲染状态**（雾/天气/HDR/天空盒）——只允许控制器经 `Apply*` 接口写 | `grep -rn "SetParams\|SetHdr\|SetSkybox" Engine/Scene/*Assembler*` 应为空 |
| **I9** | `ApplyEnvironment` 必须**全量推送**：服务层每个参数都来自数据（缺省项推默认值），**禁止"只推变化项"** | 切会话 / Reset 后服务层参数 == 数据；无上一个会话的残留值 |
| **I10** | 覆盖语义 = **提供即覆盖、未提供保留现值**（由资产描述解析期记录的 `provided` 掩码驱动）；**无来源时用全量默认值**（`MakeDefaultEnvironment()`）；编辑器端切换/关闭必须显式 `ResetEnvironmentToDefaults()` | 连续 Apply 幂等；Reset 后服务层 == 引擎默认值；game 端子场景只给部分字段时其余保留 |
| **I11** | 环境**不得**做成 ECS 实体/组件——它是全局量，只作为服务层输入 | `grep -rn "EnvironmentComponent" Engine/ECS` 应为空（局部体积层是例外且属设计储备，见 `SceneDataAndController.md §4.3`） |

---

## 五、依赖规则（include 方向）

| # | 规则 | 现状证据 |
|:--:|:--|:--|
| **D1** | `Engine/World/*.h`（数据头）→ **允许**依赖 `Engine/Asset/IO/Loader/SceneDescription.h`、`Engine/ECS/*`；**禁止**依赖 `Engine/Renderer/*`、`Engine/Scene/*` | `SceneDescription.h` 是叶子头（仅 `MaterialDesc` + `DirectXMath` + `nlohmann`），已被 `Engine/Scene/*` 依赖，方向可接受 |
| **D2** | `Engine/World/WorldController.cpp` → **允许**依赖 `Engine/Renderer/*`（要调服务应用背景）；**头文件不得暴露** Renderer 类型（前向声明 + 指针参数） | 现 `SceneManager.h` 已只前向声明 `RenderSlotCache`/`D3D12DeviceContext` |
| **D3** | `Engine/Scene/*`（构建管线）→ **允许**依赖 `Engine/World/*`（产物携带背景/需要读 `WorldData` 的形状）；**反向禁止** | 需在迁移后检查（当前 `Scene/*` 被 `SceneManager.h` 反向依赖：`SceneManager.h` include `SceneConstructData` 前向声明，注意别成环） |
| **D4** | 任何 `Engine/` 文件 → **禁止**依赖 `Editor/` | 现状已满足（编辑器靠 Base/EditorLib 层） |
| **D5** | **资产描述**头（`SceneEnvironment`）不得出现 `D3D12_*`、`GpuResourceHandle`、`GeometryHandle`；**内存模型**（`WorldEnvironmentData`）**允许**服务层资源句柄（`GpuResourceHandle` / `GeometryHandle`，专供 `SkyboxManager`），但不得出现 `D3D12_*` 原生类型与 Manager 指针 | 描述侧只允许"资产引用 key/路径 + 数值 + 枚举"；内存侧句柄由资源层解析产出 |

---

## 六、数据流（谁是唯一写入者）

```
① 解析    SceneLoader / ParseCharacterFile   →  SceneEnvironment（+ provided 掩码）+ EntityDesc 列表（纯 CPU）
①b 转换   编排器（场景线）                      →  SceneEnvironment + 已解析资源 → WorldEnvironmentData
② 编排    SceneTaskOrchestrator               →  SceneConstructData{身份, 装配输入, environment}
          CharacterTaskOrchestrator           →  CharacterConstructData{身份, 部件, 骨架/剪辑}（**不含 environment**）
③ 装配    SceneAssembler / CharacterAssembler →  往 registry 建实体组件（不碰环境/全局状态）
④ 数据落地 WorldData                          →  environment = 产物.environment（**提供即覆盖、未提供保留**）；entities = 会话 World
④b 无来源  WorldData 无 environment 来源时     →  environment = MakeDefaultEnvironment()（全量默认值）
⑤ 应用    WorldController::ApplyEnvironment() →  环境数据 → 渲染服务（**全量推送**、幂等、唯一推送口）
⑥ 消费    渲染系统每帧读服务                  →  AtmosphereParams 只是快照
⑦ 回收    WorldController::CaptureEnvironmentFromServices() → 服务现场 → 数据（仅切换/导出前）
⑧ 重置    WorldController::ResetEnvironmentToDefaults()     → 编辑器端切换/关闭时显式复位
⑨ 保存    ExportToDescription                 →  WorldData.environment → `.scene` 的 sceneEnvironment 段（四端之一，规则 23）
```

规则：
- **④ 是唯一写 `WorldData::environment` 的地方**；覆盖语义按 I10（提供即覆盖、未提供保留）；
- **⑤ 是唯一写渲染服务的入口**，且必须全量推送（I9）；
- **③ 不得写环境**（I8）；
- **⑥ 只读服务，不得反推数据**；`⑦` 是唯一的"服务 → 数据"通道，且只允许在切换/导出前调用；
- **角色预览路径**：无 `environment` 来源 → 走 ④b 全量默认值，保证"预览角色时看到默认天空/雾"，不再继承上一个场景的天气。

---

## 七、禁止模式（反例，代码评审直接拒）

| # | 反例 | 为什么禁止 |
|:--:|:--|:--|
| **P1** | 消费者写 `sceneMgr->GetWorld()->CreateEntity()` 绕过控制器 | 破坏 I4：缓存失效退化为调用方纪律（已实测 7 处手工配对） |
| **P2** | 在 `SceneData` 里放背景字段 | 违反 I5：背景属 World |
| **P3** | 新建 `CharacterEnvironment` / `PreviewEnvironment` 之类"第二套背景" | 违反 T6/I2 |
| **P4** | 装配器里写 `FogManager::SetParams` / `DeviceContext::SetHdr*` / `SkyboxManager::SetSkybox` | 违反 I8：全局状态只能由控制器推 |
| **P5** | `WorldData` 内出现 `LightManager*` / `TextureHandle` / `D3D12_GPU_VIRTUAL_ADDRESS` | 违反 D5/I1：数据层不得沾运行时资源 |
| **P6** | 把 `WorldController` 做成拥有 `WorldData` 的管理器 | 违反 I7：所有权在持有方（会话/Game） |

---

## 八、旧 → 新映射表（迁移清单）

| 旧 | 新 | 处理 |
|:--|:--|:--|
| `Resource::SceneEnvironment` | **保留原名**（资产描述层，JSON 契约，无资源句柄） | **不改名**（2026-12-06 口径：描述层保留旧名；`BackgroundDesc` 改名方案**取消**） |
| —（新增） | `World::WorldEnvironmentData` | **内存模型 + 构建产物**（参数 + 服务层资源句柄）；由 `ConstructData.h` 迁到 `Engine/World/` |
| `Scene::SceneManager` | `World::WorldController` | 迁移改名（`Engine/Scene/` → `Engine/World/`） |
| `Scene::SceneState` | `World::WorldState` | 迁移改名 |
| `Scene::SceneLifecycleEvent` | `World::WorldLifecycleEvent` | 迁移改名 |
| `Scene::EntityChangeEvent` | `World::EntityChangeEvent` | 仅换目录/命名空间 |
| `SceneManager::m_world`（裸指针） | `WorldController::m_active`（`WorldData*`，非拥有） | 语义变更：指向聚合数据而非裸 World |
| `SceneManager::m_sceneEnvironment` | `WorldData::environment`（`WorldEnvironmentData`） | 数据出列，类型由"描述"升级为"内存模型" |
| `SceneManager::m_skybox` / `m_environment`（已合并） | `WorldData::environment.skybox` / `.ambientLight` | 已由 Step 0 合并 |
| `SceneConstructData::skybox` / `::environment` | `::environment`（**一个** `WorldEnvironmentData`） | 删重复副本 |
| `SceneConstructData::skyboxTextureHandle` / `::skyboxGeometryHandle` | 收进 `WorldEnvironmentData`（专供 `SkyboxManager`） | 从场景产物顶层字段移入环境内存模型 |
| `SceneConstructData::sceneFilePath` | `SceneData::sceneFilePath` | 移出产物 |
| `SceneConstructData::originalDependencies` / `::originalMaterials` / `::baseURL` | `SceneData::original*` | 移出产物 |
| `SceneConstructData::blockConfig` / `::worldConfig` | `SceneData::blockConfig` / `::worldConfig` | 移出产物 |
| `SceneConstructData::waterBlocks` | 保留（装配输入） | 待 §十二 #3 定 |
| `Scene::CharacterEnvironment` | **删除** | 角色用所在 World 的 `environment` |
| `SceneEditor::ConstructEntity` | `Scene::SceneAssembler::AssembleSceneEntity` | 迁出（编辑器侧调用点后续改） |
| `CharacterEditor::Construct` | `Scene::CharacterAssembler::AssembleCharacter` | 迁出（同上） |
| `name`/`genType`/`taskId`/`ownerSessionId`、`entities`/`geoMap`/`matMap` | **原样保留**（§三.2 ① ②） | 不变，仅结构体瘦身后的剩余字段 |

### 8.2 控制器成员/接口的归宿（补齐，避免"忘了某个成员"）

| 现状成员/接口 | 归宿 | 说明 |
|:--|:--|:--|
| `m_world`（裸指针） | `WorldController::m_active->entities` | 改为指向聚合数据 |
| `m_sceneEnvironment` | `m_active->background` | 数据出列 |
| `m_sceneName` | `m_active->scene.name`（建议） | 场景名属场景元数据，不属控制器 |
| `m_state`（`SceneState`） | `World::WorldState`（控制器自身状态） | 属"控制"而非"数据"，不进 `WorldData` |
| `m_renderSlotCache` | **保留**（非拥有服务指针） | 派生缓存失效的落点 |
| `GetWorld()` / `GetRegistry()` / `GetRegistryForInternalUse()` | **保留**（转发到 `m_active->entities`） | 31 处消费者；数据访问器 |
| `SetWorld()` | **保留** | World 销毁路径的重绑口（见 `WorldControllerAndAssembler.md` §六） |
| `SetSkybox`/`SetEnvironment`/`Set|Get|GetMutableSceneEnvironment`/`GetSkybox`/`GetEnvironment` | 转发到 `m_active->background` 对应字段（或改名 `*Background*`） | 兼容期保留旧名，避免编辑器同时改 |
| `CreateEntity`/`CreateEntities`/`RemoveEntity`/`RemoveAllEntities` | **保留**（唯一入口，内部 `NotifyWorldChanged`） | I4 |
| `NotifyWorldChanged()` | **保留** | 由 CRUD 内部调用 |
| `Initialize` / `Shutdown` | **语义调整**：不再创建/销毁数据，只设置 `m_active` | I7 |

---

## 九、分步边界：哪些 CORE 改动现在能独立完成

| 阶段 | 内容 | 是否可在"编辑器搁置"下独立完成 | 对编辑器的影响 |
|:--:|:--|:--:|:--|
| **C1** | ~~`SceneEnvironment` → `BackgroundDesc` 改名~~ **已取消**；改为：描述层保留 `SceneEnvironment`，新增内存模型 `WorldEnvironmentData`（参数 + 服务层资源句柄） | ✅ 可 | 无别名包袱（描述层沿用旧名），编辑器零改动 |
| **C2** | 新增 `WorldData`（`entities` + `environment`）+ `SceneData`（会话持有，不进 `WorldData`） | ✅ 可 | 零影响（新类型，无人构造） |
| **C3** | 装配产物瘦身（删重复副本/移出记账与句柄/删 `CharacterEnvironment`） | ⚠️ 可，但**产物字段删除会打断编辑器**（`SceneEditor` 读 `sceneData.skybox` 等） | **需编辑器同步**；建议 CORE 先加新字段并保留旧字段一段时间（双写过渡） |
| **C4** | 装配器迁出到 `Engine/Scene/*Assembler` | ⚠️ 需把 `SceneEditor::ConstructEntity` 的**实现**搬走，编辑器保留薄调用 | 编辑器保留调用点，改动可控 |
| **C5** | `SceneManager` → `World::WorldController` 迁移改名 + 数据出列（`m_active` 指向 `WorldData`） | ⚠️ 需编辑器同步改 `m_sceneMgr` 用法 | 编译期成片改，建议与编辑器一起做 |
| **C6** | 控制器"唯一实例化"（删除每会话实例） | ❌ **不能** | 必须编辑器先改成"会话持 `WorldData`" |

**建议的 CORE 推进顺序**：**C1 → C2（可立刻做）**；C3/C4 用"加新不删旧 + 双写"过渡；C5/C6 等编辑器阶段。

### 9.2 实施状态快照（2026-12-06，以代码为准）

| 阶段 | 状态 | 证据 / 剩余 |
|:--:|:--:|:--|
| **C1** 描述层 `SceneEnvironment` 保留 + 新增内存模型 `WorldEnvironmentData` | ✅ **已完成** | `TaskOrchestrator/ConstructData.h`：`WorldEnvironmentData`（哨兵覆盖模式 + `MakeDefaultEnvironment` / `MakeOverrideEnvironment` / `MergeEnvironment`）；`SceneDescription.h` 的 `SceneEnvironment` 未改名 |
| **C2** 新增 `WorldData` + `SceneData` | ❌ **已取消（2026-12-06 决策）** | 理由：`WorldData` 只是 `ECS::World` + `WorldEnvironmentData` 的组合，**该合并结构只存在于使用方（编辑器）**，CORE 不必建类型；`SceneData` 概念已丢弃 |
| **C3** 装配产物瘦身 | ✅ **保留（不放宽）** | `CharacterConstructData` 已瘦身为 `{id, skeleton, initialClip, parts[]}`；`SceneConstructData` 的 `precomputed`（静态组件预烘培矩阵）/ `blockConfig`（剔除系统块划分）/ `worldConfig` / `entityMotionPolicy` **明确保留**——它们虽是"创建 ECS"的输入，但语义归静态组件与剔除系统，暂不迁出 |
| **C4** 装配器迁出 | ✅ **已完成（CORE + 编辑器接入）** | `Engine/Renderer/World/Construct/Assembler/`：`AssemblerCommon`（`CreateEntityWithName` / `WriteTransform` / `WriteEntityAsset` / `WriteRelationships` / `WriteMesh` / `WriteSkinned`）+ `SceneAssembler::AssembleScene` + `CharacterAssembler::AssembleCharacter`。编辑器已接入：`CharacterEditor::Construct` 直接调 `AssembleCharacter`；`SceneEditor` 的 713 行 `ConstructEntity` 已拆为「资产派生 → CORE 公共件」+「编辑器特化 `ConstructEntityExtras`」 |
| **C5** `SceneManager` → `WorldController` + 数据出列 | ✅ **已完成** | 类名/命名空间（`DX12Engine::World`）/`WorldState`/环境接口（`SetEnvironment`/`ApplyEnvironment`/`ResetEnvironmentToDefaults`/`CaptureEnvironmentFromServices`）全部就位；"数据出列到 `WorldData`"随 C2 取消而作废 |
| **C6** 控制器唯一实例化 | ✅ **已完成** | CORE：`WorldController::GetInstance()`（进程级单例），`Bootstrap` 不再持值成员；**编辑器已改**：`SessionRegistry` 不再 `make_shared<WorldController>()`，`Activate` 时把会话的 World + 环境压给单例 |
| **会话结构（2026-12-06 定案）** | ✅ **已完成** | `EditorSession` = `shared_ptr<ECS::World>` + `WorldEnvironmentData environment`（**删** `sceneMgr` 字段）；切换 Tab = 数据驱动（`WorldController::SetWorld(session.world, session.environment)`）；`SessionRegistry` 只建 World；文档激活 / 角色构建解析器 / 场景 Tab 切换 / 环境面板捕获全部走单例 + 会话数据 |
| **装配器边界（C4 附带决策）** | ✅ | 装配器是**无状态自由函数**（消费者自己调用、可自行创建）；编辑器特化走 `PostEntityFn` / `PostPartFn` 钩子；CORE 不写 `StaticComponent` 与剔除参数 |
| **计划外已完成** | ✅ | `EnvironmentLayer` 整体拆除（47 处调用点直连管理器）；环境管理器命名空间统一到 `World`；`Bootstrap` 接入 `WorldController`（`Initialize(&m_world)` 省略环境 = 全量默认值） |

---

## 十、验收标准（CORE 改动放行条件）

| # | 条目 | 验证方式 |
|:--:|:--|:--|
| A1 | §四 不变量 I1~I8 全部成立 | 逐条 grep/代码审阅（每条都给了检查命令） |
| A2 | §五 依赖规则 D1~D5 无违反 | `grep` include 方向 + 编译（CORE 单独编译通过） |
| A3 | §三 类型清单的名字/命名空间/文件**逐字一致** | 对照表核对 |
| A4 | §八 映射表**每一项都有归宿**（迁移或明确保留） | 逐行核对，无"忘了"的字段 |
| A5 | 背景只有一份结构定义（I2） | `grep -rn "struct .*Background"` |
| A6 | 装配产物无 GPU 句柄 / 无会话路径 / 无依赖清单（I6） | 结构体字段核对 |
| A7 | 不改动 `Editor/`（本期范围） | `git diff --name-only` 不含 `Editor/` |

---

## 十一、附录：候选方案与取舍记录（历史，供评审回溯）

| 方案 | 形状 | 结论 |
|:--|:--|:--|
| **A**（采纳） | `WorldData { entities, background, scene }` | ✅ 与大型引擎主流一致（Godot `World3D.environment` / Frostbite `WorldRenderSettings` / UE `WorldSettings`）；预览与场景共存无歧义；切换原子 |
| B | 背景挂 `SceneData`（现状） | ❌ 角色预览的 World 无 Scene 时背景无处安放 → 逼出 `CharacterEnvironment`；用户已否决 |
| C | 背景与 World 平级 | ❌ 与 World 强绑定却拆成两个对象，切换原子性变差 |

大型引擎对照（设计层）：Godot 4 `World3D.environment`；UE5 `WorldSettings` + Level 内可放置 `SkyAtmosphere`/`ExponentialHeightFog`/`PostProcessVolume`；Unity HDRP per-scene `RenderSettings` + 可跨场景 `Global Volume`；Frostbite `WorldRenderSettings` + `SubWorld`。
→ 归纳：**全局背景属 World 级；局部氛围属场景内实体**（后者对应本规范 §0 的禁止含义，以及 `SceneDataAndController.md` §4.3 的体积层）。

---

## 十二、待决（仍需你确认，未定前 CORE 不进入 C3 之后的步骤）

| # | 问题 | 建议 |
|:--:|:--|:--|
| 1 | 环境光（ambient）唯一真相归 `environment.ambientLight` 还是光照系统 | **已定**：归 `WorldData.environment.ambientLight`（数据驱动）；`LightManager` 只做 GPU 上传 |
| 2 | 环境是整体替换还是逐字段覆盖 | **已定（2026-12-06）**：**提供即覆盖、未提供保留现值**（由资产描述解析期记录的 `provided` 掩码驱动，I10）；无来源（角色预览）时用**全量默认值** `MakeDefaultEnvironment()`；编辑器端切换/关闭必须显式 `ResetEnvironmentToDefaults()` |
| 3 | `waterBlocks` 去留 | 保留在产物（装配输入），流送阶段再并入 procedural 描述 |
| 4 | 天空盒 GPU 句柄的解析时机与持有者 | 资源层（`GpuResourceManager`）持有，装配/应用时按 key 解析 |
| 5 | `SceneData` 是否本期就建（字段最小集：`sceneFilePath` / `original*` / 块划分） | 建议本期只建**空壳 + `sceneFilePath`**，其余随 C3 迁移 |
| 6 | CORE 是否保留"每会话实例"兼容层（C5 前） | 保留（`using SceneManager = WorldController` 过渡），避免编辑器同时改 |
