# 引擎 CORE 固定开销记录（Known Fixed Overhead）

> 2026-08-10 帧率排查结论存档——**下次优化/排查帧率时，先读本文档跳过已知固定开销，避免重复排查到引擎 CORE**。
>
> 排查背景：Editor 空场景稳定 60 帧、非空场景 40-43 FPS（引用化修复后 52-57 FPS）——逐层定位（Perf 细分 → TaskExecutor 三段 → 任务级 → DispatchSeg）确认以下引擎 CORE 固定开销。

---

## 一、固定开销清单（本次会话确认）

### 1. TaskFlow 调度固定开销（dispatch ~9.7-10.5ms/帧）

| 项 | 数值 | 位置 | 判定 |
|:--|:--|:--|:--|
| ExecutePhase 每 Phase 重建 TaskFlow 图 | 8 次 `clear()` + emplace + `run+wait` | TaskExecutor.cpp:87-150 | **已知固定开销**（与场景内容无关的调度成本） |
| PreRender（p=5）单 Phase | 9.0-9.8ms（maxP=5） | ExecutePhase run+wait | **非任务执行**（25 任务 <1ms）、非重建（sort/emplace <0.1ms）、非 Worker 等待（wait=0）——**TaskFlow 调度器开销** |
| SortByPhase 每 Phase 全量拓扑 | 8 次重复（Kahn O(V+E) 快，但重复） | TaskGraph.cpp:68-72 | 已知（非瓶颈——sort <0.1ms） |

- **已有日志**：`[TaskExecutor][Diag] ExecutePhase p={} sort/emplace/runWait`（每 Phase 独立节流 120 帧）+ `SlowestTask p={} '任务名' = {ms}`（任务级计时）
- **优化方向（未实施）**：TaskFlow 图缓存（方案 A）/ 单 TaskFlow 图 + Phase precede + 一次 run（方案 B）/ 弃 TaskFlow 自管线程池（方案 C）——详见 2026-08-10 讨论

### 2. TaskExecutor.cpp:83 另一处 run+wait

- **现象**：`SubmitGraph`（或类似函数，TaskExecutor.cpp:60-86 区域）也有 `m_executor.run(m_taskflow).wait()`——**每帧可能多次 TaskFlow 执行**（ExecutePhase × 8 + 该函数）
- **判定**：已知（未完全量化——若优化 TaskFlow 需一并排查）

### 3. EditorBuilderUpload 执行体（非空场景 CPU 开销）

| 段 | 修复前 | 修复后（2026-08-10 引用化） | 位置 |
|:--|:--|:--|:--|
| blockExpand（块展开拷贝 → 指针 push） | 5.4ms（9402 Entry 拷贝） | **1.05ms（23238 指针 push——City4）** | RenderSlotCache.cpp Dispatch 块展开段 |
| 执行体其他（SetLOD/Dispatch/水挂载） | ~2ms | ~8ms（dispatch 9ms 的剩余） | Editor.cpp EditorBuilderUpload |

- **已有日志**：`[EditorBuilderUpload][Diag] set/dispatch/water` + `[RenderSlotCache][Diag] DispatchSeg total/blockExpand/table/expandedMembers`
- **判定**：引用化后 blockExpand 已优化（指针引用——UE FMeshDrawCommand 模式）；剩余 ~8ms 在 Builder 消费/SetLOD 等——非空场景 CPU 组成

### 4. 空场景 60 帧 = DWM/Vsync 同步锁（非 system 开销）

- **现象**：空场景（无实体）稳定正好 60 帧——**非 system 计算开销**（空场景 system 快仍 60）
- **根因**：窗口化模式 **DWM 按 60Hz 合成**（即使 `enableVsync=false` → `Present(0,0)` 已生效，DWM 仍锁 60）——"正好 60"的 60Hz 同步特征
- **可控性**：`enableVsync` 已在 renderer.json 配置（Editor `false`、Game 未加默认 true——**Game 端如需不锁，Game/Config/renderer.json 加 `"enableVsync": false`**；全屏独占 Present 可绕过 DWM）
- **判定**：**已知同步锁，非 bug、非 CORE 计算开销**——下次排查帧率时跳过（编辑器 60 锁可接受，UE/Unity 编辑器同此）

### 5. 偶发 82-105ms 尖峰（资源 Purge 周期性）

- **现象**：每 ~60 帧一次 82-105ms（10-12 FPS）尖峰
- **根因**：`RenderTargetPool/DepthStencilPool::PurgeUnused`（Editor.cpp 每 60 帧触发）——资源回收同步
- **判定**：**已知周期性固定开销**——非帧率瓶颈（单帧尖峰，用户确认正常）

### 6. getComp 结论修正（Builder 侧重新解析）

- **现象**：`Opaque/SkinnedRenderItemBuilder` 消费桶时用 `registry.TryGetComponent<MeshComponent/TransformComponent>(entry.entity)` **重新解析**（OpaqueRenderItemBuilder.cpp:62-63 等）——**未用 Entry 缓存的组件指针**（Water 用 `entry.meshComp` 缓存指针——零 getComp）
- **修正**："TryGetComponent ~2.7μs/次 ×4 = getComp 占 BuildTyped 70%"结论**源于 Builder 重新解析**（非 Dispatch——Dispatch 已缓存指针到 Entry）
- **优化方向（未实施）**：Builder 统一改用 `entry.meshComp/entry.transformComp` 缓存指针（消除 Builder 侧 getComp）

### 7. RenderSlotCache 引用化已知项（2026-08-10）

- 桶存 `const Entry*`（指向 `m_blockExpanded` 缓存——**Rebuild 唯一修改路径**，IsDirty 驱动，指针稳定）；表分发段/DispatchAll 存 `&m_dispatchEntries.back()`（**已 reserve 预留——扩容失效已修**，2026-08-10 断言崩溃根因）
- **下次注意**：桶指针生命周期 = 本帧 Dispatch → Builder 消费（帧内安全）；m_blockExpanded 指针跨帧稳定（Rebuild 前）

---

## 二、下次排查帧率跳过指南

1. **先看 Perf 每帧**（`frame/imm/render/fsync/end/graph/update/phase/dispatch/main/wait/maxP` + `gpuBehind` + `tasks`）——`gpuBehind=0` = CPU 瓶颈、`dispatch` 大 = TaskFlow 固定开销（§一.1）、`maxP=5` = PreRender/EditorBuilderUpload（§一.3）；
2. **空场景 60 帧** → DWM/Vsync 同步锁（§一.4）——**不再排查 system**；
3. **偶发 ~100ms 尖峰** → 资源 Purge（§一.5）——**不再排查**；
4. **dispatch ~10ms** → TaskFlow 调度固定开销（§一.1/一.2）——**不再深入 CORE**（优化方向已记录）；
5. **blockExpand**（`DispatchSeg`）→ 已引用化（§一.3/一.7）——若仍大查 Builder 消费（§一.6 getComp）而非 Dispatch。

---

## 三、相关日志标记速查

> **2026-08-10 清理**：以下排查期诊断日志已移除（CORE 开销已确认并记录于 §一——TaskExecutor 三段
> `[TaskExecutor][Diag] ExecutePhase sort/emplace/runWait`、任务级 `SlowestTask`、执行体 `[EditorBuilderUpload][Diag] set/dispatch/water`、
> `[RenderSlotCache][Diag] DispatchSeg/Dispatch 汇总/IsDirty`）——**不再输出，避免不必要的帧率分析**；
> 仅保留每帧核心观察日志：

| 日志 | 含义 |
|:--|:--|
| `[Perf][Diag] frame=... gpuBehind=... dispatch=... maxP=...` | 帧时间/瓶颈/阶段细分（Editor.cpp 每帧，不节流） |

> 若需复现 §一 各项固定开销（TaskFlow 调度/EditorBuilderUpload/块展开），按 §一 记录的位置与数值参考
> （dispatch ~10ms = TaskFlow 固定开销、blockExpand 已引用化、空场景 60 = DWM 锁等），无需再加诊断日志。

---

## 八、日志噪声治理（2026-12-02）

> 依据：本文档已排除的固定开销模块（TaskFlow 调度 / DWM-Vsync 同步锁 / PurgeUnused 周期性尖峰），
> 以及日志实测的帧率/资源稳定结论——**稳定模块内部的高频日志不再保留**，只留健康度与异常。

### 8.1 已清理（实测最高频）

| 日志 | 单次运行条数 | 处理 |
|:--|:--|:--|
| `OpaqueIndirectCommand buffer is empty`（`EditorRenderPipelineSystems.cpp`） | **497** | **删除调用**（命令流为空是正常状态：无可见批次/首帧）；仅保留注释说明，需要时看 `[FrameHealth]` 的 `cmdList/rings` |
| `[BackgroundExecutor] COPY/DIRECT command list submitted`、`GPU submitted, pending fence`、`GPU work completed`、`Phase2: collected N GPU work items` | ~24×5 | **Debug → Trace**（例行提交路径，仅在 trace 级别可见） |

### 8.2 保留（诊断价值 > 噪声）

| 日志 | 频率 | 理由 |
|:--|:--|:--|
| `[FrameHealth]`（fps/cpuMs/postMs/endMs/gpuMs/fence delta/cmdList/srv/workers/phaseTasks/waitMs/phases/rings） | 1/120 | 帧率与资源的总健康度，是当前排查的唯一入口 |
| `[LoopHealth]`（total/pre/tick/tab/reclaim/gpuBehind） | 1/120 | 定位 Tick 之外的成本归属 |
| `[ShadowPass][Diag]` | 1/120 | 阴影 pass 参数（影图槽位/视口段偏移/命令数） |
| `[RingBuffer] Allocate 成功` | 1/240 或 ≥4MB | 资源地址/偏移对账 |
| `[RingBuffer] Allocate 失败` / `[FrameResourceManager] 分配失败/扩容失败/新段创建失败` / `[LightManager] 阴影图创建·释放` | **必报** | 异常与生命周期，绝不节流 |
| `[Editor][LoopHealth]`、`[CullingLayer][Diag]`（已 1/120）、`[HzbManager][Diag]`（≈1/58）、`[ShadowDiag]`（1/120） | 低频 | 剔除/HZB 链路自证 |

### 8.3 原则

1. **稳定模块不刷屏**：已排除帧率嫌疑且长期稳定的模块，例行日志一律降到 ≥1/120 或降级为 Trace；
2. **异常必报**：分配失败、资源创建/释放、越界/未对齐、视口容量超限 —— 不受节流；
3. **健康度集中**：每 120 帧一条 `[FrameHealth] + [LoopHealth]` 即足够定位，不再每个模块各刷一条。

---

## 九、2026-12-02 新增排除项（下次排查帧率先看这里）

> 本轮实测（Editor 980×546，帧 120→1440，fps 60.4→29.1）已**逐项排除**下列嫌疑，下次直接跳过。

| # | 排除项 | 实测证据 |
|:--|:--|:--|
| 1 | **GPU 侧**（工作量/占用） | `gpuMs` 0.93 → 1.63ms（在 34ms 帧时里几乎可忽略）→ GPU 不是瓶颈 |
| 2 | **命令列表池泄漏** | `cmdList acq/rel/out`：out **恒 11**（差值不增长）|
| 3 | **描述符堆泄漏** | `srvDef=99328/131072`、`srvEditor=99328/131072` **全程一字不变** |
| 4 | **帧资源段堆积/扩容** | `rings=[...:1x…KB]` 全部 **1 段**，无扩容、无销毁 |
| 5 | **任务规模/线程紧缩** | `tasks=25`、`phaseTasks=720`、`phaseCalls=360`、`workers=7` 全程恒定 |
| 6 | **剔除/光照/HZB/分配链路** | `readback visible=37 sumCounts=37 cmds=11` 稳定；无 `Allocate 失败` / `扩容失败` / `0x887A0005` |
| 7 | **Tick 外簿记**（缩略图/Tab/GPU 回收块） | `[LoopHealth]` 的 `pre=0.00 / tab=0.00 / reclaim=0.01ms`，`gpuBehind=0` |
| 8 | **Present / 同步排队** | `endMs` 0.55–0.61ms 平稳；`fence delta` 18→21 平稳 |

### 9.1 分析顺序（更新版）

1. 先读本文 §一/§九 排除清单 —— 已排除的一律跳过；
2. 看 `[FrameHealth]`：`cpuMs / postMs / endMs / gpuMs / preTickMs` 谁涨；
3. **`preTickMs` 拆解**（本轮新增）：`preMs=[graph/sync/ring/imm/fsync]`
   - `graph` = 消息处理 + 任务图构建 + 输入更新
   - `sync` = `DeviceContext::BeginFrame()`（三帧同步，**头号阻塞嫌疑**）
   - `ring` = `FrameResourceManager/TerrainManager::BeginFrame`（环段分配/回收）
   - `imm` = `ExecuteImmediate()`
   - `fsync` = `FrameSync()`（各 Manager 的 `AllocateUpload`）
4. 只有上面都不涨，才进模块级日志（此时才需要临时打开模块 Diag）。

### 9.2 当前未解现象（供下次继续）

帧时 34ms（29fps）时：`cpuMs≈4.9 + postMs≈2.3 + endMs≈0.6 ≈ 7.8ms`、`gpuMs≈1.6ms`，
**剩余 ≈24–26ms 落在 Tick 前缀段（本次之前完全未计量）**——已由 `preTickMs/preMs` 接住，
下次运行看哪一段占比最大即可定位（按现有线索，`sync` 段优先怀疑）。

---

## 十、2026-12-02 帧同步阻塞定位与修复（sync 11→23ms）

### 10.1 定位过程

新增 `preTickMs / preMs` 后，五段拆解直接指出阻塞点：

| frame | preTickMs | graph | **sync** | ring | imm | fsync |
|:--|:--|:--|:--|:--|:--|:--|
| 120 | 12.41 | 0.55 | **11.38** | 0.02 | ~0 | ~0 |
| 1080 | 23.97 | 0.70 | **22.90** | 0.03 | ~0 | ~0 |

`sync` = `D3D12DeviceContext::BeginFrame()`，占 `preTickMs` 的 **95%**，且随运行时间单调增长；
同期 `cpuMs` 2.6→6.6ms、`endMs` 0.6ms 平稳 → **不是计算、不是 Present**。

### 10.2 根因：管线深度被压成 1 帧

```cpp
// 修复前（CommandManager::BeginFrame）
uint32_t frameToWait = (m_currentFrame + m_frameCount - 1) % m_frameCount;   // ← 等"上一帧"的槽
```

`m_frameCount = 3`，但 `-1` 使等待目标变成"上一帧刚用过的槽" → **CPU 每帧都必须等 GPU 把上一帧整帧做完**，
管线深度从 3 帧退化为 **1 帧**。实测等待量 11→23ms 即"GPU 每帧耗时 − CPU 每帧耗时"。

### 10.3 修复

```cpp
// 修复后：等本帧即将复用的槽（该槽上次使用是 m_frameCount 帧之前 → 深度 = 3 帧）
const uint32_t frameToWait = m_currentFrame;
```

并加等待诊断（节流 120 帧；单次 >5ms 必报）：

```
[FrameSync][Diag] BeginFrame 等待: slot=… targetFence=… completedBefore=… waited=…ms
```

判据：`waited` 大且 `completedBefore` 远小于 `targetFence` → GPU 真落后；
`waited` 大但 `completedBefore ≥ targetFence` → 等待对象/信号点仍写错。

### 10.4 度量修正：`gpuMs` 是"每序号"不是"每帧"

`EndFrame` 用 `GetCurrentSequence()` 信号，而 `GetNextSequence()` 每帧被调用 ~21–22 次（各 allocator 释放），
所以 `fence` 每帧推进 ~21 个序号。原 `gpuMs = 经过时间 ÷ 推进量` 得到的是**每序号**耗时（≈1.5ms），
把每帧 34ms 的真实 GPU 节奏显示成 1.5ms —— 差了一个数量级。

现拆成三个字段：

| 字段 | 含义 |
|:--|:--|
| `gpuSeqMs` | 每**序号**耗时（原 `gpuMs`，保留对照） |
| `gpuFrameMs` | 采样间隔平均 = **GPU 每帧墙钟节奏**（采样每帧一次） |
| `gpuAdv` | 每帧推进的序号数（≈每帧 allocator 释放次数） |

判读：`gpuFrameMs ≈ 帧时` → **GPU 是瓶颈**（此时改等待对象不会提 fps，只是去掉 1 帧串行）；
`gpuFrameMs ≪ 帧时` → 等待另有来源，看 `preMs` 其余段与 `waitMs`。

### 10.5 下次运行关注

1. `[FrameSync][Diag]` 的 `waited` 是否从 11–23ms 明显下降（等待对象修正的直接证据）；
2. `[FrameHealth] gpuFrameMs / gpuSeqMs / gpuAdv`：确认是否 GPU-bound；
3. 若 `gpuFrameMs ≈ 帧时` 且随时间增长 → 转查 GPU 侧成本增长（HZB/SSR/TAA 链、显存压力、降频）。

---

## 十一、订正（2026-12-02 当日）：§10.2/§10.3 的"等待对象是 bug"结论作废

> **状态标记：§10.2 与 §10.3 作废（含"改为等本帧要复用的槽"的改动）。** 保留原文仅作历史。
> 原因：该改动**当日实测直接导致崩溃**，已回滚。

### 11.1 事实订正

```cpp
// 现行（= 原实现，**有意设计，不要改动**）
const uint32_t frameToWait = (m_currentFrame + m_frameCount - 1) % m_frameCount;
```

- 作用是**强制等待"上一帧"完成**——帧驱动时序的既定要求：帧资源/环段被复用时必须保证 GPU 已放过上一帧；
- **3 帧缓冲有没有都不是关键**，"强制等上一帧完成"才是必要的；
- 曾改为"等本帧要复用的槽"（把窗口放到 m_frameCount 帧）→ 上一帧仍在使用的资源被复用 → **崩溃**。
  已在代码处留 `★★ 已改回原实现，不要动 ★★` 警示注释。

### 11.2 仍然有效：§10.4 的度量修正

`gpuMs` 原为"经过时间 ÷ 序号推进量"，而 `GetNextSequence()` 每帧被调用 ~21–22 次（各 allocator 释放），
所以那是**每序号**耗时（≈1.5ms），不是 GPU 每帧节奏。现拆为 `gpuSeqMs` / `gpuFrameMs` / `gpuAdv` 三字段（有效，保留）。

### 11.3 仍未确定：等待量 11→23ms 为什么增长

用户判断（未验证）：可能不是"帧数扩大"，也可能是参数增长导致的等待帧数扩大。用**只观测不改行为**的新日志验证：

```
[FrameSync][Diag] BeginFrame 等待: frameCount={} slot={} targetFence={} completedBefore={} \
                  seqNow={} backlogSeq={} waited={:.2f}ms
```

| 观察 | 结论 |
|:--|:--|
| `completedBefore` 明显 < `targetFence` 且差距随运行时间扩大 | **GPU 真落后**（等待是被动的）→ 转查 GPU 侧成本增长：`gpuFrameMs` 是否 ≈ 帧时、HZB/SSR/TAA 链、显存压力、降频 |
| `frameCount` 恒定 3、`slot` 正常轮转，但 `backlogSeq` 增长 | 每帧提交的序号量在增长（allocator 释放次数增加）→ 查每帧 command list 数量/池 |
| `completedBefore` ≥ `targetFence` 却仍在等 | 等待对象/信号点确实写错（但当前实现未复现） |
| `waited` 增大而上述字段都平稳 | 等待的是 GPU 真实完成时间 → GPU-bound，CPU 侧优化无效 |

### 11.4 下次运行看两条

1. `[FrameSync][Diag] BeginFrame 等待 …` 的 `completedBefore / targetFence / backlogSeq / waited` 四值随时间的走势；
2. `[FrameHealth] gpuFrameMs / gpuSeqMs / gpuAdv` —— `gpuFrameMs ≈ 帧时` 即 GPU-bound 的判据。

---

## 十二、2026-12-02 日志定性结论：GPU-bound（sync 等待是被动的）

### 12.1 实测数据

| 时期 | fps | gpuSeqMs | **gpuFrameMs** | gpuAdv | 等待样本 |
|:--|:--|:--|:--|:--|:--|
| frame 120 | 72.0 | 0.79 | **14.01** | 17.9 | `targetFence=1 completedBefore=23 waited=0.00ms` |
| frame 1080 | 22.0 | 2.16 | **45.40** | 21.0 | `slot=2 targetFence=35191 completedBefore=35170 backlogSeq=0 waited=39.83ms` |

### 12.2 结论

- **`gpuFrameMs ≈ 帧时`**（45.40ms ≈ 22fps 的 45ms）→ **GPU 每帧耗时是帧时的主体**；
  从 14.01 → 45.40ms 涨了 **3.2 倍**，这就是 fps 60→22 的直接原因；
- **`backlogSeq = 0`**：等待目标与当前序号同步推进，没有"序号积压/等待帧数扩大"；
- `completedBefore ≈ targetFence − 21`（21 ≈ 一帧的序号量）→ GPU 恰好落后"一帧的提交量"，
  与"强制等上一帧完成"的管线语义一致 → **等待是被动的 GPU 落后，不是等待对象写错**；
- 因此：**§11.3 的三种假设里，"等待对象写错"与"序号积压"都被排除，剩 GPU 侧成本增长**。

### 12.3 下一步（若继续查 fps）

目标转向 GPU 侧每帧成本为何 14→45ms 增长，按嫌疑排序：
1. **降频**（功耗/温度）：外部工具看 GPU 时钟是否从中高降到低档；
2. **显存压力**：`rings` 段虽只有 1 段，但编辑器视口 RT/HZB/TAA/SSR 链的常驻占用是否逼近上限；
3. **GPU 隐式同步**：`DrawCommandsUAV` 的 `UNORDERED_ACCESS ⇄ INDIRECT_ARGUMENT` 往返与剔除 CS 的 UAV 写形成 hazard；
4. **HZB/SSR/TAA 链**分辨率或层数是否被意外放大（日志里 `mipCount=10`、`chains=2` 应恒定）。
