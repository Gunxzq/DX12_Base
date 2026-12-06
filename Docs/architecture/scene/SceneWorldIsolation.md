# 每场景独立 World/Registry —— 实施设计（定稿）

> 日期：2026-12-03　状态：**已回退（同日）→ 2026-12-05 重新落地**
>
> ⚠️ **口径延伸（2026-12-05，仅标注、原文保留）**：本文落地的「每会话成对创建 `World` + `SceneManager`」中，
> **前半（每会话独立 `World`）继续有效**；后半（会话持有 `SceneManager` 实例）**降级为可选优化**——
> 只要控制器确实无状态，会话多持一个指针不构成架构问题，优先保证"服务/控制器无状态"。
> 详见 `SceneDataAndController.md` §一（推论 C）、§9.2（S4）。
>
> **现状（2026-12-05，以代码为准）**：每会话独立 `World` + `SceneManager` 已由
> `EditorDocs::SessionRegistry::CreateSession` 成对创建，`Activate` 只切换 `GameContext::SceneMgr` 引用
> （33 处消费者自动跟随）；实体级 `SceneTagComponent` 与所有 sceneId 过滤已随之退役
> （隔离契约见 `AssetPipeline.md` §三）。本文的设计记录与"回归教训"仍有效，历史"已回退"仅指当时那一版实施。
>
> **回退注记（2026-12-03）**：按本文实现的"每场景独立 World/Registry"在实机暴露三项回归——
> ①多出一个默认场景 Tab；②切换后渲染不出任何内容；③多次切换闪退。
> 已回退到**单 World + `SceneTagComponent` 场景过滤**基线：`OnSceneConstructReady` 恢复"活跃 Registry、
> 无匹配 Tab 即丢弃"；`ApplyTabState` 不再 `SetWorld` 重绑/清缓存（**仅保留 B1 的 `fog`/`weather`/`hdr`
> 写回与恢复**）；新建 Tab / `CloseTab` / `NewScene` 不再创建或销毁 World；导出三处 `sceneId` 过滤已恢复。
> `SceneManager::SetWorld` 与三个辅助函数（`EnsureWorldForScene`/`DestroySceneWorld`/`ResetEcsDerivedCaches`）
> 保留实现但**零调用点**，头/源注释已标注"未接入，勿在验证前接回"。
> 结论：该方向长期仍成立，但必须**分阶段推进并逐步验证**（先只改"构造写入哪个 Registry"，不碰 Tab 与切换协议）。
> 依据：`SceneIsolation.md` 的评估结论 + 用户定案「每场景独立 World/Registry，ECS 派生缓存重建即可，长期必要」。

---

## 一、目标不变式

> **一个场景 = 一个 `World`（含一个 `Registry`）+ 一份场景级运行时状态；切换场景 = 换指针 + 重建派生缓存，不做实体过滤。**

由此：
- `SceneTagComponent.sceneId` 从"隔离手段"降级为"来源标记"（用于生成器/预制体溯源与旧文件兼容）；
- 保存/导出**不再按 sceneId 过滤**——当前 `Registry` 里只有当前场景的实体，天然正确；
- `SceneSnapshot` 已补 `fog/weather/hdr`（B1，2026-12-03 已实施），构成 per-tab 的完整"场景级数据"。

## 二、归属模型

| 对象 | 归属 | 说明 |
|:--|:--|:--|
| `ECS::World` | **Editor** 按 sceneId 持有 `std::unique_ptr<ECS::World>` | 开 Tab 创建、关 Tab 释放；Game 端仍是单个 World（`Bootstrap` 创建） |
| `Scene::SceneManager` | **每场景一个实例**（Editor 持有 map；`GameContext::SceneMgr` 指向活跃实例） | 其场景态（`m_renderScene` / `m_environment` / blockConfig / 空间索引句柄）天然 per-scene |
| `EditorSceneManager` | 单例式（不变） | 只负责 Tab 管理、快照、加载/保存 IO，**不再承载单例式场景运行时态** |
| 全局渲染管理器 | 引擎单例（Light/Fog/Weather/Water/DeviceContext） | 始终代表"活跃场景"的现场；切换时经 `SceneSnapshot` 写回/恢复（B1 已实现） |

## 三、切换协议（`ApplyTabState` 目标形态）

```
1) Capture 旧场景：场景级环境参数（fog/weather/hdr，B1 已做）+ 相机/选中/光源描述（已有）
2) 释放/切换 World：
     m_context->SceneMgr = m_sceneManagers[newSceneId].get();   // per-scene 实例
     // SceneManager 内部 registry 即新 World 的 Registry
3) 重建 ECS 派生缓存（用户定案：直接重建）：
     RenderSlotCache  → 清空并按新 registry 重扫
     LODSystem        → 清空 LOD 句柄表
     SpatialHashGrid  → Clear + 按新场景重建（含 blockConfig/worldConfig）
     CulledSet        → reset（上一场景的可见集全部失效）
     VisibleRaycaster → Initialize(newRegistry)（它缓存裸指针）
4) Restore 新场景：skybox / environment / lights / fog / weather / hdr（B1 已做）
```

**注意（切换期间的合法性）**：步骤 2~4 之间不允许任何系统读取实体——应在 `FrameDriver` 的
`SceneDataUpload`/`FrameSync` 同步点之间完成切换（与"ECS 数据更新要在指定同步点"的约定一致）。

## 四、异步任务的解析规则

| 环节 | 规则 |
|:--|:--|
| 提交 | payload 里**必带 sceneId**（现有 `scene_construct_<sceneId>` 键已具备） |
| 完成 | `World *w = GetWorldForScene(payload.sceneId)`；`w == nullptr`（Tab 已关）→ **丢弃结果**，并释放任务持有的 GPU 句柄 |
| 组装 | `SceneConstructor` 用 **payload 的 sceneId 对应的 registry**，禁止使用"当前活跃"的 registry/sceneId |

## 五、实施步骤（文件级）

| # | 步骤 | 主要文件 | 状态 |
|:--|:--|:--|:--|
| 1 | 快照补全 `fog/weather/hdr` + 切换写回/恢复 | `EditorSceneManager.h/.cpp` | ✅ 已实施（2026-12-03） |
| 2 | `SceneManager` 支持重绑 World（`SetWorld`/`Initialize(world)` 幂等） | `Engine/Scene/SceneManager.h/.cpp` | ⏳ |
| 3 | Editor 持有 `map<sceneId, unique_ptr<World>>` + 每场景 `SceneManager` 实例 | `EditorSceneManager.*`、`Editor.*`、`Bootstrap.*`、`GameContext.h` | ⏳ |
| 4 | 切换协议落地：换 `m_context->SceneMgr` + 清空/重建 5 处 ECS 缓存 | `EditorSceneManager.cpp`、`RenderSlotCache`、`LODSystem`、`CullingLayer`、`VisibleRaycaster` | ⏳ |
| 5 | 异步任务按 payload sceneId 解析（迟到丢弃） | `Background/TerrainLoadTask`、`GeometryProceduralTask`、`SceneConstructor` | ⏳ |
| 6 | 保存/导出去掉 sceneId 过滤（当前 Registry 即当前场景），tag 降为来源标记 | `EditorSceneManager.cpp`（3 处过滤） | ⏳ |
| 7 | 验证 + 文档收尾 | 本文档、`SceneIsolation.md` | ⏳ |

## 六、风险与回归清单

| 风险 | 缓解 |
|:--|:--|
| 切换后旧 `Registry*` 静默生效 | 所有缓存裸指针（`VisibleRaycaster::m_registry` 等）在步骤 3 强制重建；加调试断言：系统首次访问时校验 registry != null |
| `RenderSlotCache`/`LODSystem` 按 entity 键（跨 World 同值不同义） | 切换即整体清空，禁止"复用上一场景条目" |
| 异步迟到写入已关闭场景 | payload sceneId 解析 + 空指针丢弃 + 资源释放日志 |
| 空间索引/剔除结果残留 | `SpatialHashGrid::Clear` + `CulledSet::Reset` 纳入切换协议并断言为空 |
| Game 端零影响 | Game 仍单 World；`Bootstrap` 路径不变，只新增 Editor 侧多 World 容器 |

**回归项**：单 Tab 保存/加载等价（文件内容不变）→ 双 Tab 切换（雾/天气/HDR/光源不串）→ 双 Tab 分别保存（互不污染）→ 关闭 Tab 后异步任务迟到（无泄漏、无报错）→ City/City4 冒烟（帧率不低于现状）。

---

## 七、实施状态（2026-12-03 当日落地）

| 步骤 | 落点 | 状态 |
|:--|:--|:--|
| 1 快照补全 | `SceneSnapshot` + `ApplySceneEnv/CaptureSceneEnv` + `ApplyTabState` 写回/恢复 + `OnSceneConstructReady` 缓存 | ✅ |
| 2 World 重绑 | `SceneManager::SetWorld(world)`（允许初始化后重绑：重置 state、重建 RenderScene） | ✅ |
| 3 World 归属 | `EditorSceneManager::m_sceneWorlds`（`map<sceneId, unique_ptr<World>>`）+ `EnsureWorldForScene` / `DestroySceneWorld`；**开 Tab 创建**（`SwitchScene` 新建分支）、**切 Tab 重绑**（`ApplyTabState` 0b）、**关 Tab 释放**（`CloseTab`） | ✅ |
| 4 切换协议 | `ApplyTabState` 0c：`RenderSlotCache::Clear()` + `CullingLayer::SpatialIndex().Clear()/MarkDirty()` + `VisibleRaycaster::Initialize(newRegistry)`；场景级管理器状态由 B1 的 Clear→Restore 负责 | ✅ |
| 5 异步路由 | `OnSceneConstructReady` 按**文件路径匹配 Tab** → `EnsureWorldForScene(tab.sceneId)->GetRegistry()` 作为构造目标；**无匹配 Tab 即丢弃**（迟到结果）；不再使用"当前活跃 Registry" | ✅ |
| 6 过滤退化 | 导出三处 `sceneId` 过滤全部移除；首个站点同时把 `view<NameComponent, SceneTagComponent>` 改为 `view<NameComponent>`（此前"无 tag 实体"会被整批漏掉）；`SceneTagComponent` 仅作来源标记 | ✅ |
| 7 验证 | 见下方清单（需人工跑） | ⏳ |

### 遗留说明

- `LODSystem`：持**资产级** `LODMeshHandle→LODMesh` 表（非 entity 键），切换无需清理；
- `CulledSet`：按帧重建的可见集，切换时下一帧自然覆盖；
- `SceneManager` 仍是**单实例**（按场景重绑 World），`m_renderScene` 随重绑重建——若将来需要"两 Tab 同帧并行渲染"，再升级为每场景一个 `SceneManager` 实例。

### 验证清单（人工）

1. 单场景打开/保存/重载 → 文件内容与改动前一致（雾/天气/HDR/环境光不漂移）；
2. 打开 A、B 两个场景切 Tab：A 的雾/天气/HDR/天空盒/光源在 B 中**不出现**，切回 A 仍正确；
3. 在 B 中保存 → 文件里雾/天气/HDR 是 B 的值（不再写 A 的值）；
4. 后台加载场景 A（未切换过去）时，实体落在 A 自己的 World（切到 A 能看到，B 不受影响）；
5. 关闭 A 的 Tab 后，A 的异步任务迟到 → 日志出现 `No matching tab ... discarding`，无崩溃/无泄漏；
6. City/City4 冒烟：帧率不低于现状（≈30 口径不优化），阴影/剔除正常。
