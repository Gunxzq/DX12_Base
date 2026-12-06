# 世界控制器与场景装配（WorldController / SceneAssembler）

> 状态：✅ **已实施（2026-12-06）**：控制器（`SceneManager` → `World::WorldController`，进程级单例 `GetInstance()`，含 `Initialize/SetWorld/SetEnvironment/ApplyEnvironment/ResetEnvironmentToDefaults/CaptureEnvironmentFromServices`）与**装配器**（`Engine/Renderer/World/Construct/Assembler/`：`AssemblerCommon` / `SceneAssembler::AssembleScene` / `CharacterAssembler::AssembleCharacter`，无状态自由函数 + `PostEntityFn` 钩子）均已落地；**编辑器已接入**（角色走 `AssembleCharacter`，场景拆为 CORE 资产写入 + `ConstructEntityExtras` 特化）。装配器 API 清单见 `AssetPipeline.md` 顶部。
> 关联：`SceneDataAndController.md`（本文**回退**其 Step 4a 并承接其 §9.2 S4①）、`AssetPipeline.md`（本文**反转**其「装配实现写在消费者内」的 2026-12-05 决策）、`World.md`（World 是 ECS 绝对源头）、`SceneFileAndLoading.md`（序列化四端）、`../editor/documents/EditorDocumentModel.md`（会话/文档）
> 触发：①`SceneManager` 命名歧义（Scene 属资产层、World 属运行时层、该类实际是"控制"）；②Step 4a 删掉实体转发后，"World 变更通知"退化为调用方纪律；③会话当前持 `world + 控制器`，而期望是**持数据**（`world + 环境数据`）。
>
> ⚠️ **范围收窄（2026-12-05 晚，用户定调）**：本期**只做引擎 CORE（`Engine/`）**，编辑器运用（`Editor/`）**暂搁置**。
> 因此本文的 W2（编辑器调用点改造）、W4（会话持数据）、W5（全局改名落地到编辑器）**暂不执行**；
> CORE 侧的数据分层与类型契约定稿在 **`WorldDataLayering.md`（CORE 规范）**，动 CORE 前必须先过那份规范的 §四 不变量与 §十 验收标准。

---

## 一、本轮定案（用户口径，2026-12-05）

| # | 定案 | 含义 |
|:--:|:--|:--|
| 1 | **世界控制器是唯一实例，也是 World 变更的唯一入口** | 控制器只持**非拥有的 `WorldData*`**（`WorldData = ECS::World + WorldEnvironmentData`，见 `WorldDataLayering.md §3.1`）；实体 CRUD **由控制器提供便捷方法**（而不是让消费者直接捅 `ECS::World`） |
| 2 | **环境控制就是这个世界控制器本身**（不另立） | 环境的**真相**在 `WorldData::environment`（`WorldEnvironmentData` 内存模型）；应用/捕获/重置是控制器职责，同一实例保证"世界 + 环境"不会被两个对象分别改 |
| 3 | **装配职责从消费者迁出** | 恢复独立 `SceneAssembler`：`产物（ConstructData）→ ECS 实体/组件` 集中在引擎侧，不再散落在 `SceneEditor` / `CharacterEditor` |
| 4 | **会话持有的是数据** | `SceneData = World + SceneEnvironment`（未来再加 `StreamingLayout`）；会话不持控制器 |
| 5 | **CRUD 便捷方法是必要能力** | 回退 `SceneDataAndController.md` 的 Step 4a（其判据是"纯转发即删"，但没算上"变更通知靠纪律"的代价） |

### 1.1 命名对照（消除 Scene/World 混用）

| 词 | 层 | 代表物 |
|:--|:--|:--|
| **Scene** | **资产/描述层**（磁盘） | `SceneDescription`、`SceneLoader`、`.scene`、`SceneConstructData` |
| **World** | **运行时 ECS 容器**（内存） | `ECS::World`、`Registry`、实体/组件 |
| **WorldController** | **控制层**（本文改名的目标） | 现 `Scene::SceneManager`：唯一实例，持 `World` + `SceneEnvironment`，提供 CRUD / 环境应用 / 装配入口 |
| **SceneAssembler** | **装配层**（控制器的协作方） | 现散落在 `SceneEditor::ConstructEntity` / `CharacterEditor::Construct` |
| **SceneData** | **数据层（会话持有物）** | `{ World, SceneEnvironment }` |

> 为什么不叫 `WorldManager`：它**不拥有** `World` 的生命周期（`World` 属 `SceneData`、由会话持有），"Manager"会让人以为它是池/所有者。`WorldController` 与它"提供操作世界的便捷方式"的定位一致。

---

## 二、为什么要回退 Step 4a（决策反转记录）

### 2.1 两次判据的差异

| 视角 | 判据 | 结论 |
|:--|:--|:--|
| `SceneDataAndController.md` §十六 Step 4a | "便捷入口只在**附带不变式/副作用**时才有价值；纯转发即删" | 删掉 4 个实体转发，让消费者直捅 `World` |
| **本轮定案** | "World 变更必须有**单一入口**；便捷方法本身就是期望" | **恢复** CRUD 便捷方法 |

**两者都对，分歧在于把"变更通知"算在哪一侧**。4a 之后唯一的副作用（`RenderSlotCache::MarkDirty`）被显式化为 `NotifyWorldChanged()`，但**它变成了调用方纪律**：实测 7 处调用点（`SceneEditor` ×3、`OutlinerPanel` ×2、`GameSceneManager` ×2）全部是手工配对。未来新增第 8 处忘记调 → 渲染槽位不重建，**且没有任何编译期或运行期报错**——这正是 `RenderScene` 那类"静默不一致"的同型风险。

### 2.2 回退清单（低成本，7 处）

| 文件 | 现状（4a 之后） | 回退为 |
|:--|:--|:--|
| `Engine/Scene/SceneManager.{h,cpp}` | 无 CRUD，只有 `NotifyWorldChanged()` | 恢复 `CreateEntity` / `CreateEntities` / `RemoveEntity` / `RemoveAllEntities`，**内部统一调 `NotifyWorldChanged()`** |
| `Editor/.../SceneEditor.h` `CreateEntity()` | 手工组合 `GetWorld()->CreateEntity()` + `NotifyWorldChanged()` | 直接转调控制器 |
| `SceneEditor.cpp` 两处 `RemoveAllEntities` | 手工组合 | 直接转调控制器 |
| `Editor/.../OutlinerPanel.cpp` 两处 | 手工组合 | 直接转调控制器 |
| `Game/.../GameSceneManager.{h,cpp}` | 手工组合 | 直接转调控制器 |

> 保留 4a 的**正面成果**：`NotifyWorldChanged()` 这个显式钩子不删（改为控制器 CRUD 内部调用），消费者不再关心它。

---

## 三、世界控制器（WorldController）职责与接口

### 3.1 持有与不做

| 持有 | 说明 |
|:--|:--|
| `WorldData *m_active`（**非拥有**） | 指向会话/关卡持有的 `WorldData`（`= entities(ECS::World) + environment(WorldEnvironmentData)`） |
| `Renderer::RenderSlotCache *`（非拥有） | 派生缓存失效的落点 |

**明确不持有**：`WorldData` 本体（所有权在会话/文档，控制器只持指针）、环境数据副本（真相在 `WorldData::environment`）、`SceneData`（资产记账，会话持有）。

**明确不做**：序列化（归 `SceneLoader` / `ExportToDescription`）、渲染资源管理（归服务层）、每帧几何采样（归 Builder）。

### 3.2 接口定稿（草案）

```cpp
namespace DX12Engine::World {

class WorldController {
public:
    // ── 绑定 / 切换（不创建、不销毁数据）──
    void SetActive(WorldData *data);   // 非拥有；会话切换只改指针（替代旧 Initialize/SetWorld 语义）
    void Shutdown();                   // 只解绑
    WorldData *Active() const;

    // ── 实体 CRUD（唯一入口；内部自动 NotifyWorldChanged）──
    uint64_t CreateEntity();
    std::vector<uint64_t> CreateEntities(uint32_t count);
    void RemoveEntity(uint64_t entity);
    void RemoveAllEntities();

    // ── 环境：数据 ↔ 服务（真相 = WorldData::environment）──
    void ApplyEnvironment(Renderer::D3D12DeviceContext *dc);            // **全量推送**、幂等（I9）
    void CaptureEnvironmentFromServices(Renderer::D3D12DeviceContext *dc); // 仅切换/导出前（I3）
    void ResetEnvironmentToDefaults();                                  // environment = MakeDefaultEnvironment()

    WorldEnvironmentData &GetMutableEnvironment();       // = m_active->environment
    const WorldEnvironmentData &GetEnvironment() const;

    // ── 装配入口（转调 *Assembler；控制器不自己实现装配）──
    void AssembleScene(const SceneConstructData &data, Boot::GameContext *ctx);
    std::vector<ECS::Entity> AssembleCharacter(const CharacterConstructData &data, Boot::GameContext *ctx);

    // ── 访问器（转调 m_active->entities）──
    ECS::World *GetWorld() const;
    ECS::Registry *GetRegistry() const;   // 保留（31 处消费者，数据访问器）
    void NotifyWorldChanged();            // 保留（由 CRUD 内部调用）
};
}
```

**"唯一实例"的落点**：`Boot::GameContext::WorldCtl`（进程级唯一），配合"当前活跃 `WorldData*`"；切 Tab/切会话时只改 `SetActive(WorldData*)`，不换控制器实例、不重建服务状态。

---

## 四、场景装配器（SceneAssembler）迁出

### 4.1 现状（两份实现散落在编辑器里）

| 实现 | 位置 | 范围 | 签名 |
|:--|:--|:--|:--|
| 场景装配 | `SceneEditor::ConstructEntity`（**static**） | 静态烘焙 / 灯 / 相机 / 物理 / 关系 / 公告牌 / 材质槽 | `(Entity, const EntityDesc&, geoMap, matMap, const SceneEnvironment&, Registry*, GameContext*)` |
| 角色装配 | `CharacterEditor::Construct` | 最小集（Name/Transform/Mesh/RenderSlot/Skinned） | `(const CharacterConstructData&, Registry*, GameContext*) -> vector<Entity>` |

代码注释（2026-12-05）写着「装配是**消费者**的行为，实现直接定义在消费者处 —— 不再有独立的 xxxxAssembler」。**本文反转该决策**：装配算法与"谁触发它"无关，放在消费者里导致①两份重复的组件构建逻辑；②引擎侧无法复用（Game 端/未来流送都要装配）；③编辑器文件臃肿（`SceneEditor.cpp` 已 3000+ 行）。

### 4.2 目标形态

```
Engine/Scene/SceneAssembler.{h,cpp}
class SceneAssembler {
public:
    /// 场景实体（原 SceneEditor::ConstructEntity）
    static void AssembleSceneEntity(ECS::Entity entity, const Resource::EntityDesc &eDesc,
                                    const geoMap &, const matMap &, const Resource::SceneEnvironment &sceneEnv,
                                    ECS::Registry *registry, Boot::GameContext *context);

    /// 角色（原 CharacterEditor::Construct）
    static std::vector<ECS::Entity> AssembleCharacter(const CharacterConstructData &data, ECS::Registry *registry,
                                                      Boot::GameContext *context);
};
```

### 4.3 迁出的三条边界（必须守住）

1. **装配只做"产物 → ECS 组件"**：不调解析函数（路径已在 Loader 归一化）、不碰资产 IO（除已有的 `.character` 展开例外，见 §八未决 1）；
2. **不写全局渲染状态**：雾/天气/HDR/天空盒一律归控制器 `ApplyEnvironment`，装配器只装配实体与组件；
3. **依赖方向**：`Engine/Scene` 不得反向依赖 `Editor`（当前装配在 Editor 内，迁出后依赖变干净；`CharacterConstructData` 已在 `Engine/Scene`，可行）。

### 4.4 消费者侧变成什么

```cpp
// SceneEditor::OnSceneConstructReady（示意）
m_worldCtl->AssembleScene(*sceneData, registry, m_context);   // 装配
m_worldCtl->ApplyEnvironment(m_context->DeviceContext);        // 环境（数据 → 服务）
```

编辑器只保留"取产物 → 调控制器"，不再内含装配算法。

---

## 五、会话持有什么（`SceneData`）

> ⚠️ **口径修正（2026-12-05 晚，见 `WorldDataLayering.md`）**：本节原定「`SceneData = World + SceneEnvironment`」把 World 包进了 Scene，
> 方向反了。按用户定调「world 包含 scene 和角色」+「背景（天空盒/天气/环境）与场景分离」，正确分层是：
> `WorldData { std::shared_ptr<ECS::World> entities; WorldEnvironmentData environment; }` —— 环境提升为 **World 级 `WorldEnvironmentData`**（内存模型），
> `SceneData`（文件路径/依赖清单/流送布局/块划分）由会话/文档持有、**不进 `WorldData`**。本节的"会话只持数据、不持控制器"结论**不变**。

### 5.1 目标结构

```cpp
struct SceneData {
    std::shared_ptr<ECS::World>            world;        // ECS 数据
    Resource::SceneEnvironment             environment;  // 环境数据（唯一真相）
    // 未来：Resource::StreamingLayout      streaming;    // 见 SceneDataAndController.md §五
};
```

| 角色 | 谁持有 | 说明 |
|:--|:--|:--|
| `SceneData` | **会话**（`EditorSession`） | 数据：世界 + 环境 |
| `WorldController` | **上下文**（`GameContext::WorldCtl`，唯一实例） | 控制：CRUD / 环境应用 / 装配入口 |
| 渲染服务（Skybox/Fog/Weather/HDR/AO/Light/Probe） | 上下文 / 单例 | 缓存与上传 |

**现状差距**：`EditorSession` 现在持 `world` + `sceneMgr`（控制器），环境数据装在控制器里 → 环境数据实际是"控制器的成员"而不是"会话的数据"。这正是要改的点。

### 5.2 两小步迁移（避免一次动主链）

| 步 | 内容 | 不改什么 |
|:--|:--|:--|
| **W3** | 把 `SceneEnvironment` 与 `World` 合成 `SceneData`（`SceneManager::m_sceneEnvironment` → `SceneData::environment`；控制器持 `SceneData*`） | 消费者调用路径不变（控制器接口不动） |
| **W4** | 会话只持 `SceneData`；控制器归上下文唯一实例；`GameContext` 的"活跃场景"从 `SceneMgr*` 改为 `SceneData*` | 单个会话内部行为不变 |

> W4 就是 `SceneDataAndController.md` §9.2 的 **S4①**（当时被降级为可选），本文把它提升为正式步骤。

---

## 六、改名细则（`SceneManager` → `WorldController`）

| 项 | 内容 |
|:--|:--|
| 类名 / 文件名 | `Scene::SceneManager` → `Scene::WorldController`；`Engine/Scene/SceneManager.{h,cpp}` → `WorldController.{h,cpp}` |
| 上下文字段 | `GameContext::SceneMgr` → `WorldCtl`（可**后做**，先改类型名以缩小 diff） |
| 保留方法名 | `SetWorld()` 保留（World 销毁路径的唯一调用者；`GetRegistry()` 保留（31 处消费者）） |
| 影响面 | **104 处** `SceneMgr` 引用（`SessionRegistry.cpp` 19 / `Editor.cpp` 13 / `GameRenderPipeline.cpp` 9 / `SceneEditor.cpp` 9 / `SessionRegistry.h` 6 / `Game.cpp` 5 / `CharacterEditor.*` 8 / 其余零散） |
| 时机 | **放在 W1~W4 之后**做一次纯机械改名，避免"结构改动 + 全局改名"混在一个 diff 里 |

---

## 七、步骤规划

| 步 | 内容 | 依赖 | 风险 | 验收 |
|:--:|:--|:--|:--:|:--|
| **W1** | 回退 Step 4a：CRUD 收回控制器（内部自动 `NotifyWorldChanged`），7 处调用点改回 | 无 | 低 | 全仓无 `->GetWorld()->CreateEntity()` 式手工组合；实体增删后渲染槽位自动更新 |
| **W2** | 装配迁出：新增 `Engine/Scene/SceneAssembler`，两个编辑器改为转调控制器/装配器 | 无（与 W1 并行） | 中 | 场景/角色装配结果与迁移前**逐字段一致**（对比日志/大纲/属性卡） |
| **W3** | `SceneData` 合体（world + env），控制器持 `SceneData*` | W1 | 中 | 环境编辑/保存/切换行为不变 |
| **W4** | 控制器唯一实例 + 会话剥控制器（承接 S4①） | W3 | 中高 | 多 Tab 各自独立；切 Tab 只换活跃 `SceneData` 指针 |
| **W5** | 改名 `WorldController`（纯机械） | W1~W4 | 中 | 编译通过 + 无残留 `SceneManager` 标识符 |
| **W6** | （原 Step 5）`RenderContext` 按视口 | 无 | 中高 | 主视口与预览各用不同 PASS 集合 |

**顺序理由**：W1/W2 是"纠正 + 归位"，先做能让后续结构改动落在正确形状上；W3/W4 动会话主链，必须单独可回滚；W5 纯机械放最后；W6 与本文无耦合。

---

## 八、未决与风险

| # | 问题 | 现状 / 建议 |
|:--:|:--|:--|
| 1 | `SceneEditor::ConstructEntity` 内仍有 `AssetManager::Load`（`.character` 递归展开的同步调用） | 迁出时两种选择：①装配器保留该调用（承认例外）；②下沉到编排器（干净但改动大）。**建议先①**，并在装配器注释里标为过渡形态 |
| 2 | "唯一实例"与"每会话 env 数据"的张力 | 控制器唯一、数据分片：控制器持**指向当前活跃 `SceneData` 的指针**，切换即改指针；不允许多实例 |
| 3 | `SceneAssembler` 是否需要"预览装配"变体 | 当前预览走角色链路（最小集）；若未来预览需要更多组件，用同一个装配器 + 参数开关，不要另立 `PreviewAssembler` |
| 4 | 改名与 W1 合并是否更好 | 不建议：改名 104 处噪声会淹没 W1 的逻辑改动，评审困难 |
| 5 | 流送 cell 与 `BlockComponent` 的关系 | 仍待定（`SceneDataAndController.md` §5.5）；W3 的 `SceneData` 应为 `StreamingLayout` 预留位置 |

---

## 九、与既有文档的口径关系（只标状态，不删原文）

| 文档 | 既有口径 | 本文关系 |
|:--|:--|:--|
| 历史决策（已作废） | 「Assembler（装配）… **实现直接写在消费者编辑器内**（2026-12-05 起不再有独立的 `xxxxAssembler`）」 | ⚠️ **已反转并落定**：装配器是 CORE 无状态自由函数（现状见 `AssetPipeline.md` §2.4）。原文随旧管线文档删除，需要时用 git 回顾 |
| `SceneDataAndController.md` §十六 Step 4a | 「删实体转发，消费者直接用 `World`」 | ⚠️ **回退**（§二）：CRUD 收回到控制器；`NotifyWorldChanged()` 保留但改为内部调用 |
| `SceneDataAndController.md` §9.2 S4① | 「会话不持控制器」降级为**可选** | ⬆️ **提升为正式步骤**（§五 W4） |
| `SceneDataAndController.md` §一「三条硬约束」 | 数据不含控制器指针；控制器不持 per-session 状态；服务不持语义状态 | ✅ 全部保留：`SceneData` 是数据、控制器唯一实例但只持**指向活跃数据的指针**（不是 per-session 状态） |
| `World.md` | World 是 ECS 绝对源头、不提供业务语义 | ✅ 保留：控制器是"控制层"，World 仍是唯一数据源 |
| `../editor/documents/EditorDocumentModel.md` | 会话 = 文档；预览实体与场景实体同构 | ✅ 一致；本文改"会话持什么"（数据而非控制器+数据） |

---

## 十、相关文档

- `SceneDataAndController.md` — 数据/控制分离与 Step 0~5（本文回退其 4a、升级其 S4①）
- `AssetPipeline.md` — Loader/Orchestrator/Assembler 三角色（本文恢复独立 Assembler）
- `World.md` — World 是 ECS 绝对源头
- `SceneFileAndLoading.md` — 序列化四端（环境数据）
- `../editor/documents/EditorDocumentModel.md` — 会话/文档模型
- `../../.atomcode.md` 规则 23（四端一致性）、规则 3（AlwaysRun vs WithMessage）
