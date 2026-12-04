# 块 ECS 终版 + 单帧步进 + City4 剔除评估快照（2026-08-11）

> 状态：📌 快照（块展开缓存重新规划终版落地 + 单帧步进调试功能 + City4 剔除性能评估）
> 关联：`Docs/architecture/culling/CullingBlueprint.md` §4.2/§4.3（集群/区块职责分离终版）、
> `Docs/architecture/culling/CullingPipeline.md`（块展开归属定案）、
> `Docs/todos/BlockExpandCache_Replan.md`（重新规划实施清单）、
> `Docs/architecture/core/SingleFrameStep.md`（单帧步进设计）、
> `Docs/bugs/BugFix_L2c_InstanceCulling_ContentCorruption.md`（移动闪烁排查）、
> `Docs/architecture/core/SnapshotSystem.md` L3（命令序列/录制功能）

---

## 一、块展开缓存重新规划终版落地（2026-08-11）

### 1.1 背景演进（暂存区 → 历次改造 → 终版）

| 阶段 | 形态 | 性能 |
|:--|:--|:--|
| 暂存区基线 | 块实体（BlockComponent）+ `RenderSlotCache::m_blockExpanded`（展开缓存归渲染侧）+ CulledSet 块实体 ID | 52-57 FPS |
| 历次改造（8-10~8-11） | ①块展开迁剔除层（SpatialHashGrid::SetBlocks）→ 帧率回退 15-18；②CulledSet 携带成员 ID 预展开 → 每帧拷贝浪费；③blockIndex 简洁引用 → 方向反复 | 差 |
| **终版（2026-08-11）** | **恢复块 ECS 形态 + 职责明确**（块=ECS组件、展开缓存归渲染侧、不预展开、查询 O(命中格)） | **53-60 FPS（City）/ 39-51 FPS（City4）** |

### 1.2 终版设计定案（CullingBlueprint.md §4.3）

1. **块 = ECS 组件（区块组件，非集群）**：块实体持 `memberEntities`（块中成员 ID 集合）+
   `clusterBounds` + SceneTagComponent；好处：Rebuild 直接 `view<BlockComponent>` 构建展开缓存
   （零注入）、生命周期统一（CRUD → MarkDirty → 销毁）、任意 system 可 TryGetComponent 查块归属；
2. **展开缓存归渲染管线侧**（对齐 UE FMeshDrawCommand CachedMeshDrawCommands——AddToScene 预构建
   驻留、每帧引用）：`RenderSlotCache::m_blockExpanded`，Rebuild 构建、Dispatch push 指针零拷贝零 getComp；
3. **不预展开（简洁引用）**：CulledSet 块条目 = 块实体 ID（≤5 条），不携带成员 ID——预展开每帧
   124KB×3 阶段拷贝是纯浪费（Builder 并行消费桶不读 CulledSet）；
4. **查询效率 O(命中格)**：块实体入格（clusterBounds 大包围盒），City4 超大地图数千块不退化；
5. **集群 ≠ 区块**：集群（forceVisible 对抗远近裁剪面）与区块（空间划分）正交可叠加；
   **集群成员构成** = 大型 + 块边界"围一层"（成员数 < 块成员数，压力比块小）。

### 1.3 代码落地（10 文件恢复终版 + 1 处编译修复）

- 恢复：RenderSlotCache.h/.cpp、CulledSet.h、SpatialHashGrid.h/.cpp、CullingSystem.cpp、
  VisibleRaycaster.cpp、Editor.cpp、EditorSceneManager.h/.cpp（git restore 到暂存区终版形态）；
- 编译修复：OpaqueRenderItemBuilder.cpp 两处 `fromBlock` → `blockComp`（恢复后 Entry 用 blockComp 指针）；
- 静态验证：语法解析/括号平衡/残留一致性全部通过。

## 二、性能验证（引擎日志实证，2026-08-11）

### 2.1 City（53-60 FPS）

SegDiag 帧间隔推算：2221→2581 区间 **53-60 FPS**（接近 DWM/Vsync 锁）——终版恢复生效。

### 2.2 City4（39-51 FPS，超大地图 15489 实体）

| 指标 | 实测 | 评估 |
|:--|:--|:--|
| 场景加载 | 15489 实体 <5s | ✅ |
| 块级粗筛 | `merged coarse=2~5`（15489 → ≤5 块，-99.97%） | ✅ O(命中格) |
| 相机静止 | `coarse=0 candidates=0`（复用 coarse） | ✅ |
| Builder 桶条目 | `bucketEntries=12276~18162/chunk`（×4 并行） | 可见块成员全展开 |
| L2 GPU 剔除 | `readback total=924~1029`（~6% 视锥内） | ✅ |
| 帧率 | **39-51 FPS** | City4 实例 2× City，合理 |

### 2.3 块平衡点分析（用户洞察）

- 块粒度应匹配**可见实体密度**：密集区细（cellSize 250）、空旷区粗（500+）；
- 当前 City4 cellSize 500 均匀推导 → 5 块、每块 3000-4600 实体 → 粗筛命中 2-5 块 = 12000-18000
  实体全进候选（靠 L2 GPU 剔到 ~950）——密集区块粒度偏粗；
- **暂不细化**（用户定案），后续如需可做自适应块粒度。

### 2.4 128MB 集显定位

- 显存占用估算 ~25-55MB（几何 ~0.2-1MB + 实例 2.5MB + 纹理 5MB + 剔除缓冲 2-5MB + RT 15-40MB）
  → **远低于 128MB，显存充裕**；
- 真正瓶颈：集显 GPU 计算吞吐（L2 剔除 15489 实例/帧、ExecuteIndirect）——块细化可同时缓解
  CPU 与 GPU 负担。

## 三、单帧步进调试功能（2026-08-11）

### 3.1 目的

解决移动闪烁/绘制错乱"**拿不到错误帧**"瓶颈（BugFix_L2c §四：抽样盲区/无运行时证据/低频偶发）。

### 3.2 功能（SingleFrameStep.md §2.1-2.5）

| 功能 | 实现 |
|:--|:--|
| 暂停/恢复 | `m_framePaused`——主循环跳过 FrameDriver::Tick（画面冻结），仍 ProcessMessages + BackgroundExecutor |
| 步进一帧 | `m_stepOneFrame`（消费式自动回暂停） |
| ImGui 控制 | Pause/Resume + Step 1 Frame + Cam Replay + Dump Frame State + 帧号/步进计数/命令缓冲状态 |
| 错误帧转储 | 帧号/可见实例/非零桶数/coarse/candidates → 日志 |
| **无输入步进** | `CameraCommandRecorder` 记录相机增量命令（环形 1024 帧）→ 暂停步进时按帧重演 → 相机移动 → 触发错乱 |

### 3.3 命令序列与录制功能紧密联系（用户补充，SingleFrameStep §2.5 + SnapshotSystem L3）

- 录制（OperationRecorder / CameraCommandRecorder）产出**命令序列**——回放与对比的共同载体；
- 录制 ↔ 命令序列 ↔ 回放一体三态；单帧步进重演与游戏进程回放是同一模式的两个实例。

## 四、遗留与下一步

- [ ] 人工编译验证（项目规则 AI 不编译）——终版基线 + 单帧步进功能；
- [ ] 用 Cam Replay 复现移动闪烁 → 步进到错误帧 → Dump Frame State → 定案根因
  （BugFix_L2c 疑点 A/B/C：旧状态异常 vs 桶归属帧间错位）；
- [ ] bindless 推进（§六.3 处理计划：GPUInstanceData 段重设计 + 显式清零/版本戳，消除旧状态异常）；
- [ ] 块平衡点调优（密集区细粒度，暂缓）。

---

## 五、参考

- `Docs/architecture/culling/CullingBlueprint.md` §4.2/§4.3（集群/区块职责分离终版 + 查询效率分析）
- `Docs/architecture/culling/CullingPipeline.md`（块展开归属：渲染管线侧）
- `Docs/architecture/core/SingleFrameStep.md`（单帧步进 + 无输入步进 + 命令序列联系）
- `Docs/architecture/core/SnapshotSystem.md` L3（OperationRecorder 命令序列/录制）
- `Docs/todos/BlockExpandCache_Replan.md`（重新规划实施清单）
- `Docs/bugs/BugFix_L2c_InstanceCulling_ContentCorruption.md`（移动闪烁排查链）
