# 场景 ECS 隔离评估：从 `sceneId` 过滤到独立隔离

> **状态注记（2026-12-03 更新）**：本评估之后用户定案采用 **A（每场景独立 World/Registry）**，
> B1 快照补全与 A 的主体（World 归属 / 切换协议 / 异步路由 / 过滤退化）**已实施**，
> 实施设计与落点见 **`SceneWorldIsolation.md`**；本文保留为评估与成因记录。
>
> **回退注记（2026-12-03 同日）**：A 的实现在实机暴露回归（多出默认场景 Tab / 切换后无内容 / 多次切换闪退），
> 已回退到"单 World + `sceneId` 过滤"基线；**B1（快照补三字段 + 切换写回/恢复）保留**。
> 当前阶段聚焦单场景内容，本方向暂时搁置，重试须分阶段验证（见 `SceneWorldIsolation.md` 顶部注记）。

> 日期：2026-12-03　状态：**评估结论（未实施）**
> 触发问题：多 Tab 场景共存时，**切换与保存会导致内容混在一起**。
> 关联：`SceneManager.md`（已记录"场景生命周期缺失：只加载一次、从不卸载、无切换/过渡/叠加"）、
> `EntityTemplates.md`（`SceneTagComponent` 按 `sceneId` 标记、Builder 按 sceneId 过滤）、
> `SceneFileAndLoading.md §6.3`（场景卸载的资源释放归属）。

---

## 一、现状机制（实测）

| 维度 | 现状 |
|:--|:--|
| ECS 载体 | **单个 `World`**（Bootstrap 创建），`World` 自持 `unique_ptr<Registry>`（`World.cpp:19`）；`SceneManager` 只持有**非拥有**指针 `ECS::World *m_world`（`SceneManager.h:172`） |
| 多场景共存 | 多 Tab 实体**同库共存**，靠 `SceneTagComponent{sceneId}` 区分；`sceneId` 在代码中 **85 处**（`EditorSceneManager` 20 / `SpatialHashGrid` 14 / `SceneConstructor` 10 / `OutlinerPanel` 7 / `EditorOctreeCullingSystem` 7 / `CulledSet` 6 …） |
| 切换语义 | `ApplyTabState`：清空 skybox / LightManager / environment / 水体环境贴图 → 用 `SceneSnapshot` 重建（天空盒、环境、光源、相机） |
| 保存语义 | `ExportToDescription` 按 `activeSceneId` 过滤实体（3 处），场景级数据**从全局管理器读取**（雾/天气/HDR 见下） |
| 空间索引 | `SpatialHashGrid` 条目带 `sceneId`（双轨：空间位置 + 场景归属），剔除结果 `CulledSet` 同样带 sceneId |

## 二、"内容混在一起"的四类成因（按严重程度）

### 成因 1：场景级单例数据**没有进快照**（最严重 —— 会写坏场景文件）

`SceneSnapshot`（`EditorSceneManager.h:136`）的字段只有：`skybox / environment / dependencies / materials /
baseURL / blockConfig / worldConfig / entityDescs / lightDescs / 相机` —— **没有 `fog` / `weather` / `hdr`**。

而 `FogManager` / `WeatherManager` / `DeviceContext`（HDR 曝光/泛光）都是**全局唯一**：

- 切 Tab 时它们**不会被恢复**（`ApplyTabState` 只 clear/restore 天空盒、环境、光源、环境光）→ 在 Tab B 里看到的是 Tab A 的雾/天气/HDR；
- 保存时 `ExportToDescription` 又是**从全局管理器回写**（`FogManager::GetParams()`、`WeatherManager::GetRainParams()`、
  `DeviceContext::GetHdr*()`）→ **保存 Tab A 会把 Tab B 的雾/天气/HDR 写进 A 的文件**。

这条是"保存后内容混了"的主因，且是**静默数据损坏**。

### 成因 2：未打标签实体的处理**不一致**

保存路径的 3 处过滤语义不同：

| 位置 | 语义 |
|:--|:--|
| `EditorSceneManager.cpp:499` | `tag.sceneId != active` → skip（严格） |
| `:719` | `!tag \|\| tag->sceneId != active` → skip（**无标签被排除**） |
| `:753` | `tag && tag->sceneId != active` → skip（**无标签被包含** ← 与 719 相反） |

灯光收集（`Editor.cpp`）同样是 `if (tag && tag->sceneId != activeSceneId) continue;`（无标签 → 计入所有场景）。
**无标签实体**（异步构建尚未完成、程序化生成、默认场景实体等）因此会漏进/错进当前场景 → 保存即混。

### 成因 3：单 Registry 共享 —— 任何遗漏点都是"混"

85 处 `sceneId` 过滤靠人工维持一致，新增一条读取路径若忘记过滤就会被污染。这是"过滤式隔离"的固有成本。

### 成因 4：异步构造的迟到写入

场景构建走 `SharedDataStore`（键 `scene_construct_<sceneId>`）→ `OnSceneConstructReady` 组装实体。
若完成回调里用的是**当时的活跃 sceneId** 而非任务 payload 的 sceneId，切换后到达的结果会打错标签。

## 三、方案对比：独立隔离（A）vs 分区贯彻（B）

### A. 每场景独立 `World`/`Registry`（"真隔离"）

**可行性：技术可行，但成本与风险都高。**

- 可行点：`World` 自持 `unique_ptr<Registry>`，可多实例；`SceneManager::m_world` 本就是非拥有指针，切换时换指针即可。
- **实测耦合点（都要改）**：
  | 耦合 | 位置 | 影响 |
  |:--|:--|:--|
  | 空间索引按 (entity, sceneId) 双轨 | `SpatialHashGrid` / `CulledSet` | 需按 World 隔离或清空重建（14 处） |
  | 缓存裸指针 | `VisibleRaycaster::m_registry`（`VisibleRaycaster.h:90`） | 切换后仍指旧 Registry → 静默错用 |
  | 按 entity 键的缓存 | `RenderSlotCache`、`LODSystem` | entity ID 在另一 Registry 中同值但语义不同 → 命中错数据 |
  | 异步任务 | 构造/加载任务持有 Registry* 或 SharedDataStore 键 | 迟到结果需按 sceneId 丢弃或原子切换 |
  | 场景级单例 | `LightManager`/`FogManager`/`WeatherManager`/`DeviceContext`/描述符堆分区 | **换 Registry 不解决**，仍需快照化 |
- **成本**：3~5 天（含全量审计 + 回归）；**风险**：切换后旧指针生效属静默错误，难定位。
- **收益**：两 Tab 可并行渲染且零共享（真正需要的场景：同一帧同时显示两个关卡做对比）。

### B. 分区贯彻 + 场景级数据快照（务实版"独立隔离"）

| 步骤 | 内容 | 成本 |
|:--|:--|:--|
| **B1** | `SceneSnapshot` 增 `fog`/`weather`/`hdr` 三个字段；`ApplyTabState` 按 lights 同款 clear→restore；**导出改为"先按 Tab 快照写回，再从快照导出"**，不再直接读全局管理器 | ~0.5 天 |
| **B2** | 统一实体过滤 helper（`IsEntityInActiveScene(reg, ent)`），替换保存 3 处 + 灯光收集 + 构建器入口；**明确无标签实体的语义**（建议：视为当前场景并告警一次，或按创建路径彻底禁止） | ~0.5 天 |
| **B3** | 异步构造完成时用 payload 的 `sceneId` 打 tag（不读活跃值）；关闭 Tab 时销毁该 `sceneId` 的全部实体（`SceneTagComponent` 文档已声明该语义，需确认实现） | ~0.5 天 |

- **成本**：约 1~1.5 天；**风险**：低（都是收紧语义 + 快照化，不改 Registry 归属）；
- **收益**：直接消除"切场景串味"与"保存写坏"两个症状。

## 四、优先级结论

1. **B1 最高**（数据损坏级）：不改就会继续把 A 场景的雾/天气/HDR 写进 B 的存档；
2. **B2 次之**（一致性命中）：三处过滤语义自相矛盾，属明确缺陷；
3. **B3 再次**（异步迟到与关闭清理）；
4. **A 最低**：仅在"必须两 Tab 同帧并行、且零共享"时启动；启动前置条件为 B1~B3 已完成
   （否则换了 Registry 也照样串味），并把上表五个耦合点逐项"按 World 键化"。

> 一句话：**先做 B（1~1.5 天，治愈症状），A 作为需要并行编辑时的后续演进，不作为当前优先级。**
> 帧率侧按你的口径（≈30 即不优化）与本议题无关，不构成取舍依据。
