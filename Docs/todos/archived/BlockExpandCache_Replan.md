> **状态（2026-12-05 文档整理）：✅ 已实施完成，本文件归档保留为历史（不再作为待办）。**

# 块展开缓存重新规划（BlockExpand Cache Replan）

> 日期：2026-08-10
> 背景：RenderSlotCache 引用化改造（桶存 `const Entry*` 指针——2026-08-10）后，
> 帧率显著提升（blockExpand 5.4ms → 1.05ms，40-43 → 52-57 FPS），但**块展开缓存失效**——
> 运行期块展开内容未正确生效（现象待复现确认）。用户定案：**本次不修，后续重新规划处理**。
> 关联：`Docs/architecture/culling/CullingBlueprint.md` §4.3（集群/区块职责分离定案）、
> `Docs/architecture/culling/CullingPipeline.md` 补充 A（块展开归剔除层）、
> `Docs/architecture/rendering/EngineCoreFixedOverhead.md` §一.3/§一.7（引用化/缓存生命周期）、
> `Docs/architecture/rendering/RenderPipelineSpecification.md`（渲染管线规范）、
> 2026-08-10 引用化改造（RenderSlotCache.cpp Bucket 指针化 + m_dispatchEntries reserve）

> **状态（2026-12-01 查证）：✅ 已实施完成，本文档保留为历史记录。**
> - 代码现状：`RenderSlotCache::Rebuild` 仍以 `view<BlockComponent>` 构建 `m_blockExpanded`，
>   Dispatch 命中块实体时按 `shaderType` 分桶 push 缓存 Entry 指针（`RenderSlotCache.cpp:24-84`）——
>   §二 描述的"失效现象"已不存在，全仓也无相关 TODO/告警残留；
> - 帧率：2026-08-11 日志实证 City 53-60 / City4 39-51；后续 **2026-08-27 复测 City 稳定 60 /
>   City4 稳定 50 FPS**（`S5_HZBOcclusion.md` §七），大场景帧率不再是问题；
> - §五 最后一项"人工编译最终确认"：以 2026-08-27 的稳定运行结果视为达成，该项关闭。
> - **实现细节（2026-12-01 复核补充，避免后人误读"增量/仅静态"）**：
>   · **触发**：`EditorRenderBuilderSystems.cpp:63-64` `if (cache->IsDirty()) cache->Rebuild(*registry);`
>     ——由 `MarkDirty()` 驱动（实体 CRUD、`MeshEditor` 改网格、场景切换），**不是每帧**；
>   · **粒度**：`Rebuild` 是**整体重建**（`m_slotTable` + `m_blockExpanded` 全量清空重建），**非增量**；
>   · **成员资格**：**没有"仅静态物体"过滤**——Phase C 用 `view<TransformComponent>` 分组，动态实体
>     （如水面）同样是块成员；`StaticComponent` 只是被缓存进 `Entry.staticComp`，供 Builder 判断
>     是否复用 `cachedWorld` 矩阵（`OpaqueRenderItemBuilder.cpp:119/187/237`）；
>   · **每帧成本**：Dispatch 命中块实体后按 `shaderType` push 已缓存 Entry 指针——零拷贝、零组件查询。

---

## 一、现状（失效前的工作）

- **引用化改造**（2026-08-10）：桶 `std::vector<Entry>` → `std::vector<const Entry*>`——
  - 块展开段：`push_back(&e)`（指向 `m_blockExpanded` 缓存 Entry 指针——消除 9402 成员拷贝）；
  - 表分发段/DispatchAll：`m_dispatchEntries`（临时容器）存 Entry，桶存 `&m_dispatchEntries.back()`；
  - `m_dispatchEntries.reserve(...)`（块展开成员 + 余量——消除 push 扩容指针失效——断言修复）；
  - Builder 5 处解引用（Opaque×2/Skinned×2/Water×1——`for (const Entry *entryPtr : bucket)`）。
- **m_blockExpanded 生命周期**：仅 Rebuild 修改（`clear` + `move` 构建——IsDirty 驱动，IsDirty=0 时驻留稳定）。

## 二、失效现象（待复现确认）

- **现象**：运行时块展开缓存未正确生效（具体表现待复现——空桶/错乱绘制/内容缺失？用户反馈"块展开缓存失效了"）。
- **待确认**：是引用化（指针/容器）引入的缺陷，还是 m_blockExpanded 内容本身的更新问题（Rebuild 触发/块成员变化）。

## 三、职责定案（2026-08-11 终版：块 = ECS 组件 + 展开缓存归渲染管线侧 + 不预展开）

> **核心定案（参考大型引擎 UE FMeshDrawCommand CachedMeshDrawCommands + 用户定案）**：
> 展开/绘制命令缓存（块→成员 Entry）归属**渲染管线侧**——UE 在 AddToScene（变更时）预构建
> 绘制命令驻留、每帧只选命令；本项目对应 `RenderSlotCache::m_blockExpanded`（Rebuild
> `view<BlockComponent>` 构建驻留、Dispatch 每帧引用）。块 = **ECS 组件（区块组件）**，
> **不预展开**（CulledSet 块条目只引用 blockIndex，成员 ID 驻留块组件，避免每帧拷贝浪费）。

| 维度 | RenderSlotCache（保留） | 块展开（归渲染侧，非剔除层） |
|:--|:--|:--|
| 职责 | **材质槽分桶**（m_slotTable + m_buckets，每帧分发） | **块→成员 Entry 展开缓存**（m_blockExpanded，Rebuild view<BlockComponent> 构建） |
| 生命周期 | 缓存表 CRUD 驱动重建 | Rebuild（变更驱动）构建驻留、每帧引用（对齐 UE CachedMeshDrawCommands） |
| 归属 | 渲染管线（消费者） | **渲染管线侧**（RenderSlotCache）——历史"归剔除层"定案因预展开拷贝浪费废弃 |
| 块形态 | 不感知 | **块 = ECS 组件（区块组件，非集群）**：memberEntities + clusterBounds + SceneTagComponent，块实体入格 |
| CulledSet | 消费块条目（简洁引用 {blockIndex, clusterBounds, sceneId}） | **不预展开**：块条目只引用 blockIndex（≤5 条），成员 ID 驻留块组件 |

**关联定案**（`CullingBlueprint.md §4.3` / `CullingPipeline.md` 补充 A）：
- **集群（BlockComponent，forceVisible）≠ 区块（空间划分块）**——两个正交概念；
- 集群 = 内容逻辑分组 + forceVisible（对抗远近裁剪面，UE bAlwaysVisible / HLOD Cluster），**不一定会使用**，场景构建器不生产；
- 区块 = 空间划分剔除块（对抗实体数量级），**块实体 + 块组件（ECS 组件）**，空间索引构建时按 `blockConfig` 分组生成，块实体入格（clusterBounds 大包围盒）；
- **查询效率**（City4 超大地图）：块实体入格 → 查询按格子粗筛命中块 = **O(命中格子数) 非 O(总块数)**；Dispatch 展开 `m_blockExpanded[blockIndex]` 数组下标 O(1)。

## 四、重新规划方向（2026-08-11 终版）

1. **块 = ECS 组件（区块组件，非集群）**：
   - 块实体持 `memberEntities`（块中成员 ID 集合）+ `clusterBounds` + SceneTagComponent；
   - 好处：RenderSlotCache::Rebuild 直接 view<BlockComponent> 构建展开缓存（零注入，去 Editor 手动同步）；
     生命周期统一（随场景 CRUD → MarkDirty，随 SceneTagComponent 销毁）；任意 system 可 TryGetComponent 查块归属。
2. **展开缓存归渲染管线侧**（对齐 UE FMeshDrawCommand）：RenderSlotCache::m_blockExpanded
   （blockIndex → 成员分桶 Entry 列表），Rebuild 构建驻留、Dispatch 每帧引用——恢复引用化收益
   （blockExpand 5.4ms → 1.05ms / 40-43 → 52-57 FPS）。
3. **不预展开（简洁引用）**：CulledSet 块条目 = {blockIndex, clusterBounds, sceneId}（≤5 条，不携带
   成员 ID）——预展开每帧 124KB×3 阶段拷贝（Query→Merge→Cull）而 Builder 并行消费桶不读 CulledSet，
   拷贝纯浪费；块成员 ID 驻留块组件，CulledSet 只引用。
4. **查询效率**：块实体入格（clusterBounds 大包围盒）→ 查询 O(命中格子数) 非 O(总块数)——City4
   超大地图数千块也不退化；Dispatch 数组下标 O(1)。
5. **不应急修**（用户明确"后续会重新规划处理"）——按终版设计整体实施，避免打补丁。

## 五、后续步骤（2026-08-11 终版实施清单）

- [x] **调研大型引擎归属**（✅ 2026-08-11）：UE FMeshDrawCommand CachedMeshDrawCommands——展开/绘制命令缓存归渲染管线侧（AddToScene 预构建、每帧引用）；
- [x] **设计定案**（✅ 2026-08-11）：块 = ECS 组件（区块组件，非集群）+ 展开缓存归渲染管线侧 + 不预展开（简洁引用）+ 查询效率 O(命中格)；
- [x] **实施：块实体 + 块组件**（✅ 2026-08-11）：`EditorSceneManager` Phase C 创建块实体（TransformComponent + BlockComponent{memberEntities, clusterBounds} + SceneTagComponent）；
- [x] **实施：RenderSlotCache::m_blockExpanded**（✅ 2026-08-11）：Rebuild `view<BlockComponent>` 构建（组件指针 + blockComp 固化），Dispatch push 缓存指针零拷贝零 getComp；
- [x] **实施：CulledSet 简洁引用**（✅ 2026-08-11）：块条目 = 块实体 ID（不预展开成员），SpatialHashGrid 查询命中块实体输出块条目（O(命中格)）；
- [x] **编译修复**（✅ 2026-08-11）：OpaqueRenderItemBuilder.cpp 两处 `fromBlock` → `blockComp`（恢复后 Entry 用 blockComp 指针）；
- [x] 验证（帧率恢复 53-60 FPS ✅ 2026-08-11 日志实证 + City4 大图查询效率 39-51 FPS ✅ 日志实证；
      **2026-12-01 关闭**：代码仍在正常工作 + 2026-08-27 复测 City 60 / City4 50 FPS 稳定，无需再等编译确认）。

> **2026-08-11 终版实施完成**：块 ECS 终版落地（10 文件恢复 + 1 处编译修复），日志实证
> City 53-60 FPS / City4 39-51 FPS（coarse 2-5 块、readback ~950 可见）。快照见
> `Docs/snapshots/BlockECS_FrameStep_Snapshot_20260811.md`。
