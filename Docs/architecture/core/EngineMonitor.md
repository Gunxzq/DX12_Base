# 引擎监控（EngineMonitor）— DebugUI 只读性能/资源监控

> 状态（2026-12-03）：**方案已按"声明式"重写，暂不实施**（用户定案：先确认设计，不动代码）。
> 定位：**引擎 CORE 的只读监控**，专为渲染/调度服务；**Editor 与 Game 测试环境都开启**；
> 不承载编辑器业务功能（资产/大纲/属性面板等归 Editor）。
> **设计原则（跟着 DebugUI 的声明式模型走）**：**各模块自己采集、自己声明、自己注册**，
> 监控层**不做中央数据收集**；本层只负责"把关心模块的内容**聚合到同一个窗口**（多子页）"。
> 缘起：此前性能数据靠日志（`[LoopHealth]` / `[FrameHealth]`，1/120 节流，见
> `../rendering/EngineCoreFixedOverhead.md`）——日志已清理，改为**内存态采样 + DebugUI 可视化**。

---

## 一、五个子页（子选项卡）

> **"阶段"的主口径 = `FrameDriver::Tick()` 内部的划分**（用户 2026-12-03 明确），
> 而不是只看渲染阶段；TaskPhase / RenderPhase 作为**明细档**同时保留。

| 子页 | 内容 | 数据来源（已核实） |
|:--|:--|:--|
| **1. Frame 概览** | FPS、帧时（瞬时 + EMA）、临时帧号、`taskCount`、活跃实体数、raw FPS/游戏时间；**240 帧帧时曲线**（含 60FPS 预算线与 min/max） | `GameTimer::GetRawDeltaTime()/GetGameTime()`；`FrameDriver::GetFrameStats()`；帧时由 `FrameDriver::Tick` 末尾 `OnFrameEnd(dt)` 提供 |
| **2. Systems 模块耗时** | 按 EMA 降序的系统表格（名称 / 本帧 ms / EMA ms / **占帧比 %**） | `TaskGraphBuilder` 的 `task.execute` 包装里 `steady_clock` 采样 → `RecordSystemNanos(id,name,ns)`（lock-free） |
| **3. Phases 阶段占比** | 三张表：**① Tick 分段（主口径）** ② TaskPhase ③ RenderPhase，均给出 last / EMA / 占帧比 % | Tick 分段：`Tick()` 内 8 个 `markStage(...)` 边界；TaskPhase：`ExecutePhase` 的 RAII 计时；RenderPhase：`ExecuteRenderPhase` 的 RAII 计时 |
| **4. Resources 资源 + 模块统计** | GPU 显存（tracked）、活跃 GPU 资源数、异步任务 pending；**下半部是"模块统计"表**（Group / Stat / Value）——GPU 活跃资源与 MB、异步 pending、命令池 6 项计数、几何/骨架/动画活跃数等 | `GpuResourceManager`；`BackgroundExecutor`；`CommandManager::GetPoolStats()`；`GeometryResourceManager/SkeletonManager/AnimationManager::GetActiveCount()`。**模块自注册**：`RegisterModuleStat(group, name, query)`（只读 getter，渲染层不需要 include imgui） |
| **5. Memory 分配器曲线** | **每个分配器各自一条曲线（name + 当前字节 + 120 帧历史曲线）**，按用户定案**不计算总和**（总和口径不可靠） | `GpuResourceManager`（一个源）+ `FrameResourceManager::CollectRingBufferStats()/GetRingBufferUsageBytes()`（每个 ring buffer 一个源，名字来自 `frame_resource.json` 的键名） |

**Tick 分段（8 段）**：`输入与消息` → `DAG 构建` → `帧资源 BeginFrame` → `Immediate+FrameSync`
→ `渲染 System 录制` → `渲染提交（各阶段）` → `逻辑更新（Early/Update/Late）` → `收尾（统计+限帧）`。

> GPU 时间戳（`FrameStats::gpuTime`）目前**没有任何地方填充**（本次核实），v1 不接；
> 需要时再加 `D3D12_QUERY_TYPE_TIMESTAMP`（独立后续项，不影响上面五页）。
> 命令池（Direct/Compute/Copy 的在用/总数）已可用 `CommandManager::GetPoolStats()`，但它只给**计数**不给字节，
> 因此暂不进 Memory 曲线（等能给出每元素尺寸时再接）。


## 二、只读语义与开销

- **只读**：只读计数器与统计，不改场景/资源/渲染状态；面板本身 `closable`，关闭后零 UI 开销。
- **采样开销**：
  - 每系统一次 `steady_clock::now()` 两次（约 25~50ns × 系统数，几十个系统 → **<3μs/帧**）；
  - 每帧一次 EMA 与环形写入（O(1)，无分配；历史缓冲初始化时一次性分配）；
  - UI 绘制仅在面板可见时发生（ImGui 常规开销）。
- **不写日志**：所有数据留在内存，避免 IO 抖动（这正是清理日志后的目标形态）。

## 三、接入方式（声明式：模块自注册 + 单一聚合窗口）

**不设中央数据采集器**。DebugUI 本身就是声明式面板系统（`RegisterPanel({name, group, drawFunc})`），
Game 端已有现成范例（`Game/Game/Game.cpp:250/278/291`）：

```cpp
DebugUIManager::Get().RegisterPanel(
    {.name = "Performance", .group = "Performance",
     .drawFunc = [this](float dt, uint32_t frame) {
         // 模块自己读自己的计数器并显示（不经过任何中间层）
         ImGui::Text("Raw FPS: %.1f", 1.0f / m_context->MainTimer->GetRawDeltaTime());
     }});
```

因此监控层要做的事只有两件：

1. **模块侧**：把"自己关心的数字"做成一个 `DrawXxxDebugSection()`（只读计数器），声明式注册；
   建议的归属与内容：

   | 模块 | 自注册内容 | 只读数据源（已核实） |
   |:--|:--|:--|
   | Scheduler | 帧时/帧号/任务数/活跃实体 + **按耗时降序的系统表** | `FrameDriver::GetFrameStats()`；系统耗时在 `TaskGraphBuilder` 的 `task.execute` 包装里自采（本模块自己的事） |
   | MainTimer | FPS（raw/有效 delta） | `GameTimer::GetRawDeltaTime()/GetDeltaTime()/GetGameTime()` |
   | GpuResourceManager | 显存总量、活跃资源数 | `GetTotalGpuMemoryUsage()/GetActiveCount()` |
   | CommandManager | 命令池（Direct/Compute/Copy 的 allocator / list 在用 vs 总数） | `GetPoolStats()` |
   | BackgroundExecutor | 异步任务 pending 数 | `GetPendingCount()` |
   | Renderer（可选） | 帧率曲线（最近 N 帧） | 由 Scheduler 侧自采后共享，或渲染侧自采 |

2. **聚合层（唯一需要新增的能力）**：把这些 section **收进同一个窗口的多子页**。
   `DebugUIManager` 现状（已核实）：`PanelConfig.group` **只驱动菜单栏分组**（`DrawMenuBar` 里按 group 建菜单），
   `DrawPanel` 仍是**每个 panel 一个独立 ImGui 窗口** → 所以"一个窗口 + 多子页"需要新增一个
   **容器面板**：注册一个 `name="Engine Monitor"` 的 panel，内部用 `ImGui::BeginTabBar/BeginTabItem`
   依次调用各模块注册进来的 section 回调。容器只做"排版与生命周期"，**不碰数据**。

```
Engine/DebugUI/DebugUIManager            ← 已有：RegisterPanel / group / 菜单栏
Engine/DebugUI/Monitor/MonitorHub.h/.cpp ← ✅ 已实施：section 注册表 + TabBar 容器 + 三个内置 section
Scheduler/TaskGraphBuilder.cpp           ← ✅ 已接入：System 执行处 RecordSystemNanos(id,name,ns)（lock-free）
Scheduler/FrameDriver.cpp                ← ✅ 已接入：Tick 末尾 OnFrameEnd(真实帧间隔)
Boot/Bootstrap.cpp                       ← ✅ 已接入：DebugUI 初始化后 MonitorHub::Initialize + RegisterPanel，
                                           并把 &MonitorHub 挂到 GameContext（与 CullingLayer 同款「引擎级单例 + 上下文指针」）
Boot/GameContext.h                       ← ✅ 新增成员 DebugUI::MonitorHub *MonitorHub（只读，Bootstrap 注入）
```

> **注册点只此一处**（Bootstrap）：Editor 与 Game 共用同一条路径，**Game 端不需要任何额外代码**；
> Editor 侧原本的本地注册已删除（`Editor.cpp` 不再引用 MonitorHub）。
> `RecordSystemNanos`/`OnFrameEnd` 在未初始化时立即返回，因此即使某端不初始化监控也零行为变化。

## 四、实施状态（v1 已落地并扩展，2026-12-03）

| 项 | 内容 | 状态 |
|:--|:--|:--|
| v1a | `MonitorHub`（TabBar 聚合）+ Frame / Systems / Resources 三个内置 section + 系统耗时与帧时采样 | **✅ 已实施** |
| v1b | **Phases 子页**：Tick 分段（主口径，8 段）+ TaskPhase + RenderPhase 三张占比表 | **✅ 已实施**（采样：`markStage` / `ExecutePhase` / `ExecuteRenderPhase`） |
| v1c | **Memory 子页**：每个分配器一条 120 帧曲线（`GPU (GpuResourceManager)` + 每个 `RingBuffer:<键名>`），**不做总和** | **✅ 已实施**（`FrameResourceManager::CollectRingBufferStats / GetRingBufferUsageBytes`） |
| v2 | GPU 时间戳（主 pass 起止） | 待定（`FrameStats::gpuTime` 目前**无填充**） |
| v3 | 导出快照（JSON/CSV，回归对比）+ 命令池按字节上报（需各池元素尺寸） | 待定 |

> 采样统一为**无锁原子累加 + 帧末 EMA**；内存曲线长度 120，帧时曲线长度 240，均固定容量、零每帧分配。

> 清理：暂停前按"中央采集器"思路写的 `Engine/DebugUI/Monitor/EngineMonitor.h`（无 .cpp、无引用、
> 不参与编译）已按声明式方向**删除**，避免与本文档的模型混淆。



## 五、与既有记录 + Game 端范例的关系

- `../rendering/EngineCoreFixedOverhead.md`：记录了旧日志式健康度（`[LoopHealth]/[FrameHealth]`，1/120）
  与"健康度集中，不再每模块各刷一条"的结论——本监控是它的**内存态继任者**（同样"集中"，但搬到 UI）；
- `../culling/PerViewResources.md` §210 提到用 `[LoopHealth]/[FrameHealth]` 的 `Dispatch` 相位耗时确认开销，
  v2 相位分解落地后这条改由监控面板提供（届时更新该引用）。
- **Game 端声明式范例**（`Game/Game/Game.cpp:250 / 278 / 291`）已经证明这条路可行：
  `Performance`（帧时/raw FPS/目标 FPS）、`ReflectionProbes`（活跃探针数/SRV 句柄）、`Picking`（命中结果）
  都是**模块自己在 `drawFunc` 里读自己的计数器**，注册一行搞定，没有任何中央层介入。
  本监控要做的只是给这类 section 一个**共同的容器窗口**（TabBar 多子页），并约定只读语义。

## 六、为什么不做"中央采集器"

- 中央采集需要在每帧从各模块拉数据（甚至跨线程加锁/加队列），既增加耦合也增加抖动风险；
- 声明式下，**看不看都只花"绘制时"的钱**：面板不可见 → `drawFunc` 不执行 → 零采样开销；
  这与"清理日志以省 IO"的初衷一致；
- 模块自治的代价只有一个：各模块要自己写几行 `ImGui::Text`/`PlotLines`——而 Game 端范例已证明这很轻。

