# 物理系统接入 & 缓存重算并行化 —— 可行性评估

> 日期：2026-12-03　状态：**评估结论（未实施）**
> 触发：①能否接入物理系统；②重计算能否并行（主要是"缓存的重新计算"）。
> 前置口径：画面暂时冻结；**场景多 Tab / 独立 World 方向已搁置**（保持单场景）；帧率 ≈30 不追求优化。

---

## 一、结论摘要

| 问题 | 结论 | 规模 |
|:--|:--|:--|
| 物理系统接入 | **可以，且起点比"从零引入"好得多**：**Jolt 5.5.0 已是 vcpkg 依赖并链接进 `DX12Core`**（`CMakeLists.txt:42` `find_package(Jolt CONFIG REQUIRED)`、`:140` `Jolt::Jolt`），安装树含 **`Physics/SoftBody`（非刚体）**；且 `Engine/Math/BoundingVolume.cpp` **已在用 JPH**（`JPH::AABox/Sphere/ConvexHullBuilder`，42 处） | 缺口只剩 `PhysicsWorld` + 固定步 + 组件层：**骨架 3~5 天**；可用 2~3 周 |
| 缓存重算并行 | **不建议做**：相关耗时**文档里已有实测**——块展开 5.4→**1.05ms**、FrameSync 实例合并+上传 **0.20~0.33ms**、BuildBillboard **0.2~0.3ms**；真正的 CPU 大头是 **TaskFlow dispatch 固定开销 9.7~10.5ms/帧** 与 **DispatchRec 每桶 COPY 5.7~6.7ms/帧**（`EngineCoreFixedOverhead.md` / `BlockBaking.md`） | 缓存并行 ≈ 0 收益；优化预算应投到 dispatch/COPY 那两项（即 P1-1/P1-2） |

---

## 二、物理接入

### 2.0 Jolt 现状（2026-12-03 核实）

| 项 | 事实 |
|:--|:--|
| 依赖 | vcpkg `joltphysics_5.5.0_x64-windows`；`CMakeLists.txt:42` `find_package(Jolt CONFIG REQUIRED)`，`:140` 链接 `Jolt::Jolt`（`DX12Core PUBLIC`） |
| 可用模块 | `Core / Math / Geometry / Physics{Bodies,Character,Collision,Constraints,Ragdoll,**SoftBody**}, Skeleton, Renderer` —— **非刚体（软体）在安装树里已可用** |
| 引擎侧现有使用 | 仅 `Engine/Math/BoundingVolume.cpp`（42 处 `JPH::`）：`AABox` / `Sphere` / `Vec3` / `ConvexHullBuilder` —— **包围盒的几何运算已经复用 Jolt**；对外仍暴露 `BoundingAABB{XMFLOAT3 min/max}` |
| 结论 | Jolt 不是"待引入的第三方"，而是**已在链上的数学/几何依赖**；物理接入 = 补 world/step/组件三块，不必再解决构建与许可 |

### 2.1 现状盘点（实测）

| 维度 | 现状 | 对物理的影响 |
|:--|:--|:--|
| 物理层 | **Jolt 5.5.0 已在依赖里并链接**（含 SoftBody），但**没有 `PhysicsWorld`、没有物理步、没有任何物理组件**（全仓无 RigidBody/Collider/CharacterController） | 只缺"世界 + 步 + 组件"三块，不是从零引入 |
| 帧阶段 | `TaskPhase`：EarlyUpdate / Update / LateUpdate / PreCulling / PostCulling / Render / PostRender（+ `SceneDataUpload` / `FrameSync`）；**没有 Physics 相位** | 需新增固定步阶段 |
| 定时器 | `GameTimer` 只有 `GetDeltaTime/GetRawDeltaTime/TimeScale`，**没有累加器** | 需 fixed-dt 累积（避免 dt 抖动导致穿模） |
| Transform | **扁平**：`position/rotation(quat)/scale/cullDistance`，没有运行时层级世界矩阵；`RelationshipComponent` 仅在 `SceneConstructor`/`EditorSceneManager` 构造期使用 | 物理体不能挂父子链；父级驱动（载具/挂点）需单独同步 |
| 组件目录 | Animation / Block / Camera / Grid / Light / Misc / Name / ReflectionProbe / Relationship / Render / Tags / Transform / Water | 新增 `Components/Physics.h` |
| 并行设施 | `TaskGraph`（`AddTask`/`AddDependency`）+ `BackgroundExecutor`（2 线程，包 `tf::Executor`，`SubmitGraph`/`Tick`） | 可承载 Jolt 的 JobSystem 或后台 step |
| 硬约束 | system 内**不分配内存**；渲染 system 只录制命令 | 物理步放专用阶段 + 临时体预分配池 |

### 2.2 选型对比

| 方案 | 许可 | 适配性 | 结论 |
|:--|:--|:--|:--|
| **Jolt Physics** | MIT | C++17、自带 JobSystem（可接管线程）、可关内部堆分配、静态几何/角色控制器成熟 | **推荐** |
| PhysX 5 | BSD-3 | 体积大、GPU 管线与自身集群体系重、集成成本高 | 不推荐（本引擎不需要 GPU 布料/破坏） |
| Bullet | zlib | 维护弱、性能与 API 落后 | 不推荐 |

### 2.3 接入步骤与成本

| # | 内容 | 成本 |
|:--|:--|:--|
| 1 | `Components/Physics.h`：`RigidBodyComponent`（动/静/kinematic + mass + damping）、`ColliderComponent`（box/sphere/capsule/convex + 局部偏移）、`CharacterControllerComponent`；四端（Desc/序列化/Constructor/Export） | 0.5 天 |
| 2 | `PhysicsWorld` 封装（Jolt：`RegisterTypes/Initialize/Step/Shutdown`），位置放 `Engine/Physics/`，**不依赖渲染层** | 1 天 |
| 3 | 固定步长：`GameTimer` 增 accumulator 或 FrameDriver 内固定 dt 循环（建议 `dt=1/60`，最多补 4 步） | 0.5 天 |
| 4 | 场景构造建体：`StaticComponent` → 静态盒/凸包；`RigidBody` → 动态体；维护 `BodyID ↔ Entity` 双向映射 | 1 天 |
| 5 | 同步写回：物理 → `TransformComponent`（**只写 position/rotation，scale 由场景持有**）；kinematic 体走 ECS → 物理 | 0.5 天 |
| 6 | 碰撞体简化：局部包围盒（`MeshComponent.localBounds`）→ box，可选子网格凸包；避免逐三角形（City 12k 实体扛不住） | 1 天 |
| 7 | 调试绘制：复用 `WireframeManager`（LINELIST）画碰撞体/接触点 | 0.5 天 |
| 8 | 编辑器面板 + 保存/加载闭环 + Game 端接线 | 1 天 |
| — | **骨架合计**（静态盒 + 单个动态体可跑） | **3~5 天** |
| — | 可用级（角色控制器 / 触发体 / 层级跟随 / 性能调优） | 再 1~2 周 |

### 2.4 风险与前置缺口

- **固定步 vs 渲染帧**：必须解耦（累积器 + 最多补几步），否则高速移动穿模；
- **无运行时层级**：`Relationship` 只在构造期用 → 载具/挂点类需求需要"父体驱动子体"的显式同步；
- **系统内不分配**：物理步必须在专用阶段执行，临时体/接触点缓冲预分配；
- **单场景基线**：多 Tab 已搁置 → 物理世界单实例，与当前一致（不需要 per-scene World 那套复杂度）；
- **确定性**：若未来要做回放/网络同步，需固定步 + 固定求解迭代数（Jolt 支持）。

---

## 三、缓存重算并行化

### 3.1 候选与现状（实测）

| 缓存 | 重建入口 | 规模 | 触发频率 |
|:--|:--|:--|:--|
| `RenderSlotCache` | `Rebuild(registry)`：`view<MeshComponent, RenderSlotComponent>` → `m_slotTable`，再按 `BlockComponent` 展开 `m_blockExpanded`（Entry 缓存组件指针） | City 万级条目；引用化后 block 展开 ~1ms | `MarkDirty()` 驱动（7 处调用点：实体 CRUD/网格变更/场景切换） |
| `SpatialHashGrid` | `Build(entries)`：两阶段（全量包围盒定范围 → 批量 Insert） | O(N)，N≈1.5 万实例实体（块级粗筛后条目更少） | 场景加载 / CRUD 置脏后重建 |
| Octree 粗筛 | `EditorOctreeCullingSystem`：`Clear()` + 构造 `buildEntries`（块实体 ≤5 + 散实体） | O(N) 主线程扫 `BlockComponent` | `IsDirty()` |
| `LODSystem` | 资产级 `LODMeshHandle → LODMesh` 表 | 与场景实体数无关 | 加载期 |

**关键判断（依据既有实测，不臆测）**：这些重建**不发生在稳态帧**，且已有文档量过它们的量级：

| 项 | 实测 | 出处 |
|:--|:--|:--|
| 块展开（`RenderSlotCache::DispatchSeg` blockExpand，引用化后） | **1.05ms**（23238 指针 push，City4；引用化前 5.4ms） | `EngineCoreFixedOverhead.md` §块展开 |
| FrameSync 实例合并 + 上传 | **0.20~0.33ms** | `BlockBaking.md` |
| BuildBillboard 桶消费 + 组装 | **0.2~0.3ms** | `BlockBaking.md` |
| FrameSync 分段 stg3（SetCullData+Apply） | 0.35~0.73ms（占 FrameSync 85~90%） | `BlockBaking.md` |
| **TaskFlow dispatch 固定开销** | **9.7~10.5ms/帧**（PreRender 单 Phase 9.0~9.8ms；任务执行 <1ms、sort <0.1ms、wait=0 → 调度器开销） | `EngineCoreFixedOverhead.md` §一.1 |
| **DispatchRec 每桶 COPY** | **5.7~6.7ms/帧**（`CopyBufferRegion` 1037 次，非零桶仅 ~113 → 89% 空桶浪费） | `BlockBaking.md` §问题背景 |
| 帧率基线 | City **60 FPS** / City4 **50 FPS**（2026-08-27 复测，帧率问题关闭）；非空场景 40-43 → 52-57 FPS（引用化后） | `README` S5 行 / `EngineCoreFixedOverhead.md` |
| GPU 侧 | `gpuMs` 0.93 → 1.63ms（34ms 帧中可忽略） | `EngineCoreFixedOverhead.md` §九 |

**由此得出的结论（推翻本文初稿的"先测量再并行"）**：缓存重建已在 **1ms 级**，并行它最多省 0.5ms；
真正的 CPU 大头是 **TaskFlow dispatch 固定开销 ~10ms** 与 **DispatchRec 逐桶 COPY ~6ms**。
所以要花力气的是那两项（`Priority_20261203.md` 的 P1-1/P1-2），不是缓存重算。

### 3.2 并行方案（确定性优先）

1. **分块**：`view` 候选列表切 K 段，每段写到**预分配的固定输出槽**（禁止共享容器 `push_back`/原子 append）；
2. **两阶段**：`m_slotTable` 全量就绪后才能展开块（块成员查表）→ 块展开阶段单独并行；
3. **确定性合并**：按段序拼接（等价稳定分段），保证 GPU 实例顺序与单线程一致；
4. **设施复用**：`TaskGraph` + `tf::Executor`（已有）；每 worker 预分配 scratch（遵守"系统内不分配"）；
5. **收益量级**：City 加载/CRUD 那一帧的这几个重建合计约 2~4ms → 2~4 线程理论省 1~3ms；稳态 0。

### 3.3 结论：**暂不并行缓存重建**

依据 3.1 的既有实测：块展开 1.05ms、FrameSync 0.2~0.33ms、BuildBillboard 0.2~0.3ms ——
并行这几项的上限收益 < 1ms，而并行化本身要引入"分块 + 预分配输出槽 + 确定性合并"的结构成本（2~3 天）。
`MonitorHub` 已具备 `RegisterModuleStat` 声明式统计能力，若将来这几个数字明显变大，再按 3.2 做即可。

**并行/优化的正确投向**（按既有统计，量级差一个数量级）：

| 目标 | 实测成本 | 已有方案 |
|:--|:--|:--|
| TaskFlow dispatch 固定开销 | **9.7~10.5ms/帧** | `EngineCoreFixedOverhead.md` §一.1 的方案 A（图缓存）/ B（单图 + precede）/ C（自管线程池）——**均未实施** |
| DispatchRec 逐桶 COPY | **5.7~6.7ms/帧**（89% 空桶） | `BlockBaking.md`：每桶独立缓冲 / 只对非零桶录制 |
| 任务图缓存（PSO/图结构复用） | — | `Priority_20261203.md` P1-1 |

---

## 四、建议顺序（2026-12-03 修正版）

1. **物理 spike（3~5 天）**：**Jolt 已在链上**，所以这一步是"补世界/步/组件"而不是"引库"——
   `PhysicsWorld`（Jolt `RegisterTypes/Initialize/Step`）+ 固定步 + 静态盒建体 + 一个动态体 + `WireframeManager` 调试绘制；
   顺带验证软体（`Physics/SoftBody` 已在安装树里）是否值得纳入。
2. **物理正式化（1~2 周）**：组件四端（Desc/序列化/Constructor/Export）、角色控制器、触发体、编辑器面板；
   注意 `Transform` 是扁平的（`Relationship` 仅构造期用）→ 父子/载具类需求要显式同步。
3. **缓存重算并行：暂不做**（3.1 实测已 <1ms 级）。要把并行/优化预算投到
   **TaskFlow dispatch 固定开销（9.7~10.5ms/帧）** 与 **DispatchRec 逐桶 COPY（5.7~6.7ms/帧，89% 空桶）**，
   即 `Priority_20261203.md` 的 P1-1 / P1-2。

> 一句话：**物理是能力增量（且库已就位）；缓存并行是伪需求（实测 <1ms）**。

---

## 五、旁证发现：资产浏览器与文件管理器同质化（2026-12-03）

两个面板**职责高度重叠**且都仍在注册表里：

| 面板 | 类 | 窗口名 / Dock ID | 视图 |
|:--|:--|:--|:--|
| 资产管理器 | `EditorAssetManager`（`Panels/AssetBrowser.*`） | `Asset Manager###AssetManager` | 资产分类 + 缩略图预览 + 拖拽 |
| 文件管理器 | `EditorFileManager`（`Panels/FileBrowser.*`） | `Content Browser###ContentBrowser`（语言包键 `content_browser`=「文件管理器」） | 文件夹视图 / 文件类型视图（VS2022 风格） |

- 两者都 `RegisterPanel` 注册（`Editor.cpp:517/518`）、都有 Dock 枚举（`DockWindowId::AssetManager` / `ContentBrowser`）；
- 用户已把"文件目录"的**选项卡入口先注释掉**（暂不使用该入口），代码本体保留；
- **2026-12-03 定案：只保留 `EditorAssetManager`（Asset Manager）**——`Editor.cpp` 中
  `RegisterPanel(&m_assetBrowser)` 已注释（代码、`EditorFileManager` 类与 `DockWindowId::ContentBrowser` 全部保留，
  需要时放开一行即可恢复）；`EditorFileManager` 仍在 `Editor` 里作为成员存在（`SetContentRoot` 照常调用，不绘制）。
- 结论：**同质化已按"单入口"收口**（保留 Asset Manager 的分类/缩略图/预览），文件管理器的文件夹视图与类型视图
  作为可复用实现保留，不再占 Dock。

> 本文档只记录现状与建议，**不改代码**（按用户口径：选项卡暂时搁置）。

---

## 六、物理接入首段（spike）落地记录（2026-12-03）

### 6.1 新增/改动文件

| 文件 | 内容 |
|:--|:--|
| `Engine/ECS/Core/Components/Physics.h`（新） | `BodyMotion{Static,Kinematic,Dynamic}`、`ColliderShape{Box,Sphere}`、`RigidBodyComponent`（motion/mass/friction/restitution/线性角阻尼/allowSleeping/useGravity/layer）、`ColliderComponent`（shape/halfExtents/radius/localOffset/layer/isTrigger）。**纯数据，不含 Jolt 类型** |
| `Engine/Physics/PhysicsWorld.h`（新） | 单例门面：`Initialize/Shutdown/IsReady/Step/SyncFromECS/SyncToECS/CollectDebugLines/GetBodyCount/GetStepCount`；**PIMPL**（Jolt 只在 .cpp 出现） |
| `Engine/Physics/PhysicsWorld.cpp`（新） | Jolt 5.5 初始化与步进（明细见 6.2） |
| `CMakeLists.txt` | `CORE_SOURCES` 增加 `${ENGINE_DIR}/Physics/*.cpp|*.h`（原 glob 未覆盖该目录） |
| `Editor/EditorLib/Core/Editor.cpp` | 每帧 Immediate 回调内（光源收集之前）挂接：`SyncFromECS → Step → SyncToECS` |
| `Game/Game/Game.cpp` | 同一套调用（Game 端每帧块，无 sceneId 过滤） |

### 6.2 已实现能力（对齐 Jolt 5.5 实际 API）

| 项 | 实现 |
|:--|:--|
| 初始化 | `RegisterDefaultAllocator` → `Factory::s_instance` → `RegisterTypes` → `TempAllocatorImpl(16MB)` → `JobSystemThreadPool(cMaxPhysicsJobs, cMaxPhysicsBarriers, 2)` |
| 层配置 | 2 对象层（0=静态/1=可动）× 2 broadphase 层；碰撞对：静态↔可动、可动↔可动（`ObjectLayerPairFilterTable::EnableCollision`） |
| 世界 | `PhysicsSystem::Init(maxBodies=8192, numBodyMutexes=0, maxBodyPairs=8192, maxContactConstraints=2048, ...)`；重力 `(0,-9.81,0)` |
| 固定步 | `Step(dt)` 内部累加，`1/60` 一步、**最多补 4 步**；`dt` 夹到 `[0, 0.25]`；补满即丢弃积压（防雪崩） |
| 建体 | 首次见到 `Transform+Collider` 实体时建体：Box（`BoxShape(halfExtents, 0.02f)`）/Sphere；`RigidBody` 提供摩擦/弹性/阻尼/休眠/gravityFactor/mass 覆盖（`CalculateInertia`）；Static→不激活、Dynamic→激活 |
| ECS → 物理 | `Kinematic` 体每帧 `SetPositionAndRotation`（ECS 是权威）；`Static` 只在建体时定位 |
| 物理 → ECS | 只写 `Dynamic` 体的 `position/rotation`（**scale 不动**，由场景持有） |
| 调试线 | `CollectDebugLines`：盒 12 条棱（按 transform 旋转）、球 3 个正交大圆；成对输出供 `WireframeManager`（LINELIST） |
| 隔离 | 头文件零 Jolt 依赖；ECS 层零 Jolt 依赖 |

### 6.3 当前为空转（没有实体带组件）

Editor 与 Game 的挂接点都在每帧执行，但**场景里没有任何实体带 `ColliderComponent`** →
`view<Transform, Collider>` 为空、`Step` 里 `Update` 无 body。因此本段改动**不改变现有画面与帧率**，
属于"接线就绪、可逐步启用"。

### 6.4 明确未做（下一段）

1. **四端序列化**：`sceneEnvironment`/实体的 `physics` 段尚未进 Desc/序列化/Constructor/Export → 目前只能代码/运行时添加组件；
2. **实体销毁不回收 body**：`BodyID` 只增不减（`unordered_map<Entity, BodyID>` 无删除路径）——需要接到实体销毁处；
3. **场景重建需 Reset**：切换/重载场景后旧静态体仍留在世界（当前单场景手动流程下影响有限）；
4. **角色控制器**（`CharacterVirtual`）、触发体回调（`ContactListener`）、关节、软体（`SoftBody` 可评估）；
5. 凸包/三角形碰撞（`ConvexHullBuilder` 已在 `Math/BoundingVolume.cpp` 可用）、碰撞体调试绘制开关接线到 `WireframeManager`；
6. 质量按形状密度（当前仅 mass 覆盖）、`localOffset` 写回语义（当前写回刚体中心，不回减偏移）。

### 6.5 人工编译验证清单

1. 全量编译通过（新增 `Engine/Physics/` 与 `Components/Physics.h`；CMake 已加 Physics glob，**需要重新 configure**）；
2. 启动编辑器：日志里无 Jolt 断言/崩溃；空场景帧率与改动前一致（挂接为空转）；
3. 在某个测试实体上手动加 `ColliderComponent`（Box）+ `RigidBodyComponent`（Dynamic，mass=1）：
   - 该实体应下落并在与其它 Collider 接触时停住；
   - `TransformComponent` 的位置每帧被写回（属性卡可见变化）；
4. 加一个 Static 大盒作为地面：动态盒应停在其上而不穿透；
5. 收尾：撤掉测试实体，确认帧率与画面回到基线。

---

## 七、最小物理测试场景（2026-12-03）

**文件**：`Content/Scenes/physics_test.scene.json`（程序化网格，**零外部资产依赖**）

| 实体 | 网格 | 碰撞体 | 物理 |
|:--|:--|:--|:--|
| `PhysicsGround` | `procedural://grid/40/40/8/8`（40×40 平面，位于 y=0） | Box `halfExtents=[20, 0.5, 20]`，中心 y=−0.5（顶面正好 y=0） | `motion="static"`，layer 0 |
| `FallingCube` | `procedural://cube`（1×1×1） | Box `halfExtents=[0.5,0.5,0.5]` | `motion="dynamic"`，mass=1，friction 0.5，useGravity |

用法：编辑器里加载该场景 → 立方体从 y=6 自由落体，约 1.1 秒后停在地面（y≈0.5）。
预期日志：`[Jolt]` 前缀不应出现任何告警；`PhysicsWorld::GetBodyCount()` 应为 **2**。

序列化字段（与四端一致，`components` 内）：

```json
"collider": { "shape": "box", "halfExtents": [0.5,0.5,0.5], "layer": 1, "isTrigger": false },
"physics":  { "motion": "dynamic", "mass": 1.0, "friction": 0.5, "restitution": 0.0,
              "linearDamping": 0.05, "angularDamping": 0.05, "allowSleeping": true,
              "useGravity": true, "layer": 1 }
```

- 只写 `collider` 不写 `physics` → 按**静态碰撞体**处理（地形/墙的直觉默认）；
- 只写 `physics` 不写 `collider` → 组件默认 Box `0.5³`（占位，正式场景应显式给 collider）；
- `motion` 取值：`static` / `kinematic` / `dynamic`。

## 八、Jolt 5.5 API 差异（本次编译失败的教训）

第一次编译报 `Factory::s_instance 不是成员` / `UnregisterDefaultAllocator 找不到`，原因是我按旧版记忆写了 API。**已按安装头 + 官方 HelloWorld 校正**：

| 项 | 错误写法（旧版记忆） | Jolt 5.5 正确写法 | 依据 |
|:--|:--|:--|:--|
| Factory 实例 | `JPH::Factory::s_instance` | **`JPH::Factory::sInstance`**（驼峰） | `Jolt/Core/Factory.h:40` |
| 分配器注销 | `JPH::UnregisterDefaultAllocator()` | **不存在**（只有 `RegisterDefaultAllocator()`，且可重复调用） | `Jolt/Core/Memory.h:35` |
| Trace 回调 | 不设置 | **必须设 `JPH::Trace`**（默认空指针，Jolt 报内部告警时直接空调用崩溃） | `Jolt/Core/IssueReporting.h:10-11`；HelloWorld 同样设置 |
| 层配置 | 手写三个 filter 类 | 可用 `BroadPhaseLayerInterfaceTable` + `ObjectLayerPairFilterTable` + `ObjectVsBroadPhaseLayerFilterTable`（等价且更短） | 头文件已提供 |

**做法约定**：Jolt 相关接口一律先查 `D:/Dev/vcpkg/installed/x64-windows/include/Jolt/` 的头，必要时拉官方
`HelloWorld/HelloWorld.cpp` 对照；不再凭记忆写第三方 API。（本次已按此修正，未再猜。）

## 九、验证清单（本轮新增部分）

1. 重新 configure + 全量编译（`Engine/Physics/` 走 CMake glob；已确认 `DX12_Core`/`DX12_Game`/`DX12EditorLib` 都能解析 `Physics/PhysicsWorld.h`）；
2. 编辑器加载 `Content/Scenes/physics_test.scene.json`：
   - 立方体**下落并停在地面**（属性卡里 `Transform.position.y` 由 6 收到 ≈0.5）；
   - 日志无 `[Jolt]` 告警、无崩溃；
3. 反例检查：把 `physics.motion` 改成 `"static"` → 立方体应停在 y=6 不动（证明组件真的被消费）；
4. 保存该场景再重载 → `physics`/`collider` 两块应原样回来（四端闭环）。

---

## 十、仿真开关（视口工具栏，2026-12-03 追加）

**位置**：场景视口左上角的 `ViewportToolbar`（`EditorViewportToolbar::DrawToolbar`），紧跟在 光标 / 平移 / 旋转
三个工具按钮之后。控件 ID 硬编码 `##physicsSimToggle`（规则 22：不取语言包文本当 ID），提示文案走
`toolbar_physics_pause` / `toolbar_physics_resume`（中英已补）。

**状态与外观**：

| 状态 | 图标 | 底色 | 点击行为 |
|:--|:--|:--|:--|
| 已暂停（**默认**，用户 2026-12-03 定案） | 播放三角（**自绘**） | 橙 | → 开始/继续仿真 |
| 运行中 | 暂停双竖条（**自绘**） | 绿 | → 暂停仿真 |

> 图标用 `ImDrawList` 自绘而非图标字体：`Content/Fonts/iconfont.ttf` 只合并了 **U+E600–U+EC17**
> （`DebugUIManager::MergeIconFont`），Material 的 `pause`(U+E034)/`play`(U+E037) 在范围外，
> 用字形会显示成空白/方块。

**暂停期间的语义**（对齐 UE / Unity 的 Simulate 开关，目的就是「摆位置时物理不抢」）：

| 路径 | 暂停时行为 |
|:--|:--|
| `PhysicsWorld::Step` | **不推进**，并清空累加器（恢复时不回补积压步，避免"点继续瞬间飞出去"） |
| `PhysicsWorld::SyncToECS` | **不回写** —— 手拖实体后不会被物理的旧位置覆盖（ECS 保持权威） |
| `PhysicsWorld::SyncFromECS` | 把 ECS 的 `Transform` 推给**所有已建体**（含 Dynamic，且重新 Activate）→ 摆好位置点继续，就从新位置开始 |

**不持久化**：这是运行时开关，不写进场景文件/配置（重开编辑器回到"运行中"）。

**验证清单**：

1. 加载 `physics_test`：**默认是暂停态 → 立方体停在 y=6 悬空**；点工具栏播放键后开始下落并停在地面；
2. 点暂停 → 拖动立方体到 y=8 →松开后**保持不动**（不被物理拽回）；
3. 点继续 → 立方体从 y=8 重新下落；
4. 暂停状态下切换中/英文 → 按钮 ID 不变、无 ImGui ID 冲突告警；
5. 恢复运行时帧率/画面与暂停前一致（暂停不产生额外开销）。

---

## 十一、立方体「1 帧有 1 帧无」根因与修复（2026-12-03，RenderDoc 确认）

**现象**：`physics_test` 里立方体在 RenderDoc 中**逐帧交替显隐**，其它不含物理的系统正常。

**根因（两条叠加）**

| # | 根因 | 证据/机制 |
|:--|:--|:--|
| ① | **ECS 写入阶段错位** | 物理原先挂在 `ExecuteImmediate()`。`FrameDriver::Tick` 顺序是 `ExecuteImmediate → FrameSync → 渲染阶段 → Update → SceneDataUpload → PreRender（构建器）→ FrameSync 任务段`。物理在 Immediate 写 Transform，比其它动态系统（Update 阶段写）**早一个阶段** → 实例数据/剔除数据与 Transform 的"年龄"出现奇偶差异 → 隔帧显隐 |
| ② | **静态烘焙与物理争权** | `SceneConstructor` 按 `entityMotionPolicy=="static"`（**默认**）给所有实体挂 `StaticComponent`；`OpaqueRenderItemBuilder`/`ShadowRenderItemBuilder` 在 `worldDirty==false` 时用 `cachedWorld`，剔除用 `cachedWorldBounds`（加载时烘焙）。物理每帧改写 `TransformComponent`，烘焙缓存不跟着更新 → **剔除包围盒停在旧位置**，与碰撞位置不一致（正是你 RenderDoc 的结论），再叠加 ① 就变成隔帧来回 |

**修复（四处，缺一不可）**

1. **移到指定同步点**：物理步进改为 `TaskPhase::Update` 的系统 `EditorPhysicsStep`
   （新文件 `Editor/EditorLib/Core/Systems/EditorPhysicsSystem.cpp`），在构建器之前执行、与其它 ECS 写入者同龄；
   `Editor.cpp` 的 Immediate 回调里不再调物理。
2. **烘焙缓存失效**：`PhysicsWorld::SyncToECS` 写回 Transform 后，若实体有 `StaticComponent` →
   `worldDirty = true; hasCachedWorldBounds = false`（渲染/剔除回落到实时矩阵）。
3. **物理实体不参与静态烘焙**：`SceneConstructor` 里 `physics.motion` 为 `dynamic`/`kinematic` 的实体
   **不挂** `StaticComponent`（从源头避免"烘焙包围盒 vs 碰撞位置"分叉）。
4. **粗筛同步**：`SyncToECS` 改为返回"真正改写过的实体数"；有步进且有改写 →
   `CullingLayer::SpatialIndex().MarkDirty()`（剔除/粗筛包围盒下一帧重建）。

另外两道写回防御（顺手补）：非有限值（NaN/Inf）跳过并告警一次；位姿未变（< 1e-5）不写 ——
避免静止/休眠体每帧写 Transform 驱动下游重算。

**RenderDoc 复核清单**

1. 相邻 2~3 帧：实例数应稳定（`physics_test` 恒 2），该实体的 world 矩阵逐帧连续（应只有下落/停止两种状态）；
2. 暂停态（默认）：物理步进次数为 0，画面与位置完全不变；
3. 阴影 pass 里立方体的投影与本体位置一致（不再一帧新一帧旧）；
4. 若仍有奇偶差异：对比 `CullData` 里的 `groupId` 与紧凑实例列表的 `StartInstanceLocation`，
   确认构建器输出的是同一帧数据（即"构建器 → FrameSync 上传 → 渲染消费"没有落到相邻 slot）。

---

## 十二、闪烁三轮：只读排查结论（2026-12-03，**代码未改动**）

**前提**：阶段时序本身是对的——物理已在 `TaskPhase::Update` 写 ECS（早于 `PreCulling`/`PreRender`），
上传语义也符合 §10.7（FrameSync 主线程回调只做 RingBuffer Allocate/SetCullData/SetFlatInstances）。
所以问题不在 "ECS 更新时间点"，而在**块级粗筛的包围盒来源**。

**证据链（三条，任一存在就足以出错）**

| # | 事实 | 位置 |
|:--|:--|:--|
| 1 | **Phase C 自动划块不区分动静**：`registry->view<TransformComponent>()` 把**所有**带 Transform 的实体按 `cellSize`（无 `blockConfig` 时默认 **500**）分组；块内 `grep StaticComponent\|RigidBodyComponent` = **0 处** | `EditorSceneManager.cpp:1268-1350` |
| 2 | **`clusterBounds` 是加载时静态量**：按成员网格包围盒 × 当时 Transform 合并，之后不再更新 | 同上（`g.bounds` 合并处） |
| 3 | **块成员被排除在空间索引之外**：`blockMembers` 命中即 `continue`，只有块实体以 `clusterBounds` 入格 | `EditorOctreeCullingSystem.cpp:70-96` |
| 4 | **块成员跳过逐实例视锥**：`if (!entry.blockComp && !FrustumCull(...))` / `if (!entry.blockComp) {…}` ——块成员完全不看实时 Transform | `OpaqueRenderItemBuilder.cpp:73,123` |

**结论（与 RenderDoc 的"1 帧有 1 帧无"对上）**

`physics_test` 里地面 + 立方体落在同一个 500 单元格 → 满足"≥2 成员"成块 → 立方体成为**块成员**：
- 它在空间格子里**没有自己的条目**，可见性完全由**块实体 + 加载期 `clusterBounds`** 决定；
- 物理把它从 y=6 拉到 y≈0.5 后，`clusterBounds` 不变 → **剔除包围盒与实际位置不一致**（正是你的判断），
  与早期 HZB（消费上一帧深度）叠加时容易逐帧翻转 → **隔帧显隐**；
- 其它不含物理的实体位置不动、与块的静态包围盒始终一致，所以表现正常。

**建议修复（等你确认，暂未实施）**

1. **Phase C 划块时排除物理驱动实体**（`RigidBodyComponent.motion ∈ {Dynamic, Kinematic}`）：
   它们不入块 → 正常入格 + 构建器对其实时 Transform 做逐实例视锥。块优化继续服务静态几何
   （即使将来"大部分实体物理化"，静态几何仍是块的主要收益对象，方案可扩展）。
2. 可选兜底：块 `clusterBounds` 在**成员被外部移动**（`StaticComponent.worldDirty` 置位/物理写回）时按需重建
   （成本 O(成员数)，只影响该块）。
3. 不建议的方案：给物理实体统一 `forceVisible`（用户已否决——物理化实体变多后粗筛形同虚设）。

---

## 十三、块的空间盒改造：从"内部变化感知"到"成员出入感知"（2026-12-03 实施）

### 13.1 问题回顾

`clusterBounds` 原先 = **成员包围盒的紧致合并**（加载时算定）。物理/外部移动成员后它会失效，
而块成员**不入空间格、且跳过逐实例视锥**（`OpaqueRenderItemBuilder.cpp:73,123`），
可见性完全依赖这个静态盒 → 成员一动就可能落到盒外（配合早期 HZB 表现为逐帧显隐）。

两条被否决的路线：**排除物理实体出块**（物理化是主形态，粗筛失效）· **按成员移动重建块盒**（每帧都重建）。

### 13.2 采用方案：块空间盒 = **cell 空间盒**

| 项 | 改造前 | 改造后 |
|:--|:--|:--|
| x/z 范围 | 成员包围盒紧致并集（随内容变化） | **cell 边界**（`cellX*cellSize … (cellX+1)*cellSize`），**与内容无关** |
| y 范围 | 成员并集 | 成员 Y 并集 **+ padding**（`max(8, cellSize*0.1)`；cell 只按 x/z 划分） |
| 成员在格内运动 | 可能越出盒 → 判定错误 | **零影响**：盒不变、无任何重建 |
| 成员跨出盒 | 无法感知 | **出界事件**：用成员世界包围盒保守扩张块盒 + 置脏空间索引（低频） |
| 每帧成本 | — | **O(本帧被移动实体数)**（一次 AABB 包含判定），不随场景规模增长 |

落地位置：
- `Block.h`：`clusterBounds` 语义改写 + 新增 `cellX/cellZ/cellSize` 与 `ContainsPoint()`（O(1) 判定）；
- `EditorSceneManager` Phase C：块盒按 cell 生成（x/z 边界 + y 并集 padding），
  并建立 **成员实体 → 块实体** 映射 `m_memberToBlock`（`GetBlockOfMember()` 查询）；
- `EditorPhysicsSystem`：`SyncToECS(registry, &movedEntities)` 拿到本帧被移动实体，
  逐个查所属块 → `ContainsPoint` 不通过才扩张块盒 + `SpatialIndex().MarkDirty()`（事件驱动）；
- `PhysicsWorld::SyncToECS`：新增可选输出参数 `outMovedEntities`（Game 端不传，行为不变）。

### 13.3 边界与后续优化（已记录，未实施）

1. **跨 cell 的成员迁移**：目前成员跨出 x/z 单元时走"块盒扩张"（保守、只增）。
   更精确的做法是迁移成员资格（旧块移除、新块加入，两个块各自重建展开/段数据）；
   因为 cell 已是静态空间，迁移事件天然稀疏，可作为第二步。
2. **精度回补**：块盒现在是 cell 粒度（比紧致盒松）。若实测粗筛保留过多，
   可在**成员资格变化的那一帧**重算一次紧致盒（事件驱动，运动本身不触发）。
3. **y 方向**：padding 取 `max(8, cellSize*0.1)`；若场景有超大垂直活动范围
   （飞行器/深坑），按出界事件扩张即可，无需改设计。

### 13.4 验证清单

1. `physics_test`：播放后立方体下落并停住，**不再逐帧显隐**；暂停/播放/拖动均正常；
2. RenderDoc 相邻帧：立方体命令的 `InstanceCount` 稳定为 1，块实体 `clusterBounds` 不含抖动；
3. 大场景（City）冒烟：帧率与改造前持平（块盒变松只影响粗筛保留量，应无显著变化）；
4. 边界用例：把立方体拖到相邻 cell → 应触发一次块盒扩张（日志/可视），**不掉帧、不消失**；
5. 保存/重载场景：`clusterBounds` 与 cell 元数据由 Phase C 重算，行为一致。

---

## 十四、闪烁最终归因：**不是物理，是早期 HZB 自遮挡**（2026-12-03）

**决定性证据**：仿真**暂停**（物理完全不推进、`SyncToECS` 直接返回）时**仍然闪烁** → 物理/ECS 时序被排除；
其它（不含物理的）系统也正常 → 说明与"谁写 Transform"无关。

**真因**：朴素两趟 HZB（早期 HZB = **上一帧**深度链）在**相等深度**上判剔除：
静止小物体的上一帧深度就是它自己 → `objNear == hzbOccluder` 命中旧判定 `<=` → 本帧被剔 →
本帧 HZB 里没有它 → 下一帧又可见 → **稳定 2 帧振荡**（RenderDoc：1 帧有 1 帧无）。
物体投影越小（1~2 像素、4 个采样落在同一像素）越容易触发。

**修复**：`Shaders/InstanceCulling.cs.hlsl` 的 `HZBOcclusionTest` 改为"**明显更远才剔除**"：

```hlsl
const float kOcclusionBias = max(1e-5f, hzbOccluder * 1e-4f); // Reversed-Z：相对 bias + 绝对下限
if (objNear < hzbOccluder - kOcclusionBias) return true;      // 相等/差一 ULP 一律保留
```

方向安全（bias 让遮挡面更远 → 只更保守、不增加漏画）。详见 `../culling/S5_HZBOcclusion.md` 附录。

**对本文前几节的影响**：§十一/§十二/§十三 的物理侧改动（Update 同步点、静态烘焙排除、块空间盒改 cell 盒）
**不是**这次闪烁的解药，但它们各自仍是对的架构改进，予以保留：

- 物理写 ECS 放在 `TaskPhase::Update`（指定同步点）——符合 `RenderPipelineSpecification.md` §10.7；
- 物理驱动实体不参与静态烘焙——避免"烘焙包围盒 vs 实时位置"分叉；
- 块空间盒改 cell 盒 + 成员出入感知——成员格内运动零重建，长期更稳（尤其物理化内容变多时）。

**验证**：静止小物体长时间不闪；相邻帧 `InstanceCount` 恒定；被大遮挡物挡住的物体仍被正确剔除。

---

## 十五、city 物理自动挂载（2026-12-03 实施）

> ⚠️ **状态：已撤销（2026-12-03 同日，用户定案）** —— 引擎**不做**"自动挂载碰撞体"的决策，
> 也不在 `SceneConstructor` 里内置排除规则（树/水/公告牌）。挂不挂物理、挂什么形状，
> 属于**开发者在场景数据里自行决定**的事情。本节保留为历史记录（统计口径仍有参考价值），
> 现行方案见 **§十六（数据侧 `collider.fit = "mesh"`）**。

### 15.1 规则（Engine 侧，`SceneConstructor::ConstructEntity`）

场景 JSON **未显式声明** `physics`/`collider` 的网格实体 → 自动挂：

| 组件 | 内容 |
|:--|:--|
| `ColliderComponent` | `Box`；半尺寸 = `meshComp.localBounds` 半尺寸 × `|scale|`（下限 0.01）；`localOffset` = 包围盒中心 × scale 后再按实体四元数旋转（与 `PhysicsWorld` 建体口径 `position + localOffset` + 刚体旋转一致） |
| `RigidBodyComponent` | `motion = Static`、`layer = 0`（静态层）、`useGravity = false` |

- **显式声明优先**：只要 desc 里有 `physics` 或 `collider`，一律不自动挂（`physics_test` 场景不受影响）；
- Engine 侧实现 → **Game 端同样生效**，无需两处维护。

### 15.2 排除表

| 类别 | 判据（不区分大小写） | city 中的量 |
|:--|:--|:--|
| 树 | 几何名或实体名含 `tree` | 3767（geometry: `tree`/`tree2`/`tree5`） |
| 水 | 带 `water` 组件，或名字含 `water` | 4（`WaterBlock`） |
| 公告牌 | 带 `billboard` 组件 | 0（city 无） |
| 无网格 | 无 mesh（如 `Sun` 光） | 1 |

其余（`gaitou` 街灯 1274 / `buildingHigh` 413 / `HiRoadWall` 336 / `mapChip` 253 / `fence` 232 /
`mapKABE` 178 / `bill` 153 / `HiRoad` 112 / `mapParts` 71 / `mountain` 23 / `bridge` 3 …）全部挂静态体。

### 15.3 不需要"特地规划地面"

city 的**地面芯片**（`mapChip*` / `mapParts` 等）本身就是网格实体，按同一规则自动获得静态碰撞体，
天然充当地面；额外再铺一层地面平面反而会与地形几何重复、并引入"浮空/穿插"风险。
（同理，任何场景只要有地面几何就无需专门加地面体。）

### 15.4 预期与限制

- **体数量**：city 约 6854 实体 → 排除树/水/空后 ≈ **3.0k 个静态体**；静态体在 Jolt 里近乎零持续成本，
  只在建体时一次性付出（`SyncFromECS` 首次遍历即建完）；
- **形状精度**：整体 AABB 盒（多子网格建筑 = 一个盒），对碰撞与角色阻挡足够；
  后续若要贴形，可换 `ConvexHullBuilder`（`Math/BoundingVolume.cpp` 已在用）或按子网格拆多体；
- **暂不做**：树的细长碰撞（树干胶囊）、水的体积碰撞、动态体（可推/可破坏）、触发器；
- **暂不做**：按 `StaticComponent`/block 成员跳过（当前静态不动的实体都无害）。

### 15.5 验证清单

1. 加载 `City.scene.json`：日志无 `[Jolt]` 告警，帧率与改造前持平（首次建体可能有一帧尖峰）；
2. `PhysicsWorld::GetBodyCount()` ≈ 3.0k（可临时打印或断点确认）；
3. 临时放一个动态盒到某栋楼上方/地面：应落在楼顶或地面上（不穿地、不穿楼）；
4. 抽查树/水实体：应**没有** `ColliderComponent`（树可穿过、水无碰撞）；
5. 保存场景再重载：显式 `physics`/`collider` 场景（如 `physics_test`）行为不变。

---

## 十六、数据侧方案：`collider.fit = "mesh"`（2026-12-03 定案）

### 16.1 引擎只做"数据说什么就做什么"

- `SceneConstructor` **不再**自动挂载任何物理组件，也**不再**内置树/水排除规则（§十五 已撤销）；
- `ColliderDesc` 新增字段 **`fit`**（可缺省，向后兼容）：

| 值 | 语义 |
|:--|:--|
| `""`（缺省） | 用 JSON 里的 `halfExtents` / `radius` 明文数值 |
| `"mesh"` | 由该实体网格的 `localBounds` **推导**半尺寸与局部中心（含 `abs(scale)` 与四元数旋转补偿） |

好处：批量挂碰撞体不必在场景里写死数字，同时"挂不挂 / 挂什么形状"完全由**数据**决定。

### 16.2 city 数据变更（本次直接改文件）

`Content/City/Scenes/City.scene.json`（自动备份 `City.scene.json.bak`）：

| 项 | 数值 |
|:--|:--|
| 实体总数 | 6854 |
| 新增 `collider{shape:"box", fit:"mesh", layer:0}` + `physics{motion:"static", layer:0}` | **3082** |
| 跳过（树：几何名/实体名含 `tree`） | 3767 |
| 跳过（水：`water` 组件或名字含 `water`） | 4 |
| 跳过（无网格，如 `Sun` 光源） | 1 |
| 错挂（树/水实体带 collider） | **0** |

工具：**`Tools/add_scene_physics.mjs`**（可复用到其它场景：`node Tools/add_scene_physics.mjs <场景路径>`，
自动写 `.bak` 备份 + 输出统计；默认路径为 city）。

### 16.3 后续要改什么就改数据

- 想让树也有物理：给对应实体加 `components.collider`（如 `{"shape":"sphere","fit":"mesh"}`），无需改引擎；
- 想让某栋楼贴形：换形状类型（后续接 `ConvexHullBuilder`，`Math/BoundingVolume.cpp` 已在用）；
- 想让某物可推/可破坏：`physics.motion = "dynamic"` + `mass`。

### 16.4 验证

1. 加载 `City.scene.json`：`PhysicsWorld::GetBodyCount()` ≈ **3082**；
2. 动态盒落到楼顶/地面不穿透；
3. 树/水可穿过（无碰撞体）；
4. 编辑器保存再重载：`collider.fit` 原样往返（`to_json` 仅在非空时写 `fit`，缺省实体不会被写出多余字段）。

---

## 十七、角色机体进 city：KD 落体验证（2026-12-03）

### 17.1 数据变更（`Content/City/Scenes/City.scene.json`，备份 `.bak2`）

| 项 | 内容 |
|:--|:--|
| 网格依赖 | `dependencies.meshes.kd03 = "Models/KD-03/kd-03.dxmesh"`（文件在 `Content/Models/KD-03/`） |
| 材质 | `mat_kd03_0..7`（8 个，从 `async_test.scene.json` 原样复制） |
| 实体 | `KD03_City`：`mesh{kd03, 8 材质, 投影/收影}` + `transform{pos=(1500, 25, -1590)}` + **`collider{box, fit:"mesh", layer:1}`** + **`physics{dynamic, mass:80, friction:0.6, useGravity:true, layer:1}`** |

- 落点选在**城市中心**：地面芯片质心 (1500.9, −1587.4) → 地面芯片 **`mapChip03_4201` (1500, 0, −1590)** 上方 25m（该点 80m 内有 57 栋楼）；
  （注：内容包围盒的几何中心 (937.5, −952.5) 落在空地，所以"中心"取**地面芯片质心**，不是包围盒中心）；
- 层语义：静态内容 `layer=0`、可动 `layer=1`（碰撞对 0↔1、1↔1 已启用）→ KD 只会被静态几何挡住，不与其他静态体互推；
- city 现在共 **3083 个碰撞体**：3082 静态 + **1 动态（KD）**。

### 17.2 相机：现在需要手动飞过去

- city 里**没有相机实体**；`CameraComponent` 目前只被 Outliner/属性卡/Gizmo 使用，**不驱动主相机**；
- 主相机默认 `position=(0,0,0)`、`rotation=(0,0,0)`（朝 −Z），而 city 内容在 **x∈[0,1875]、z∈[−1905,0]**，原点附近没有地面 →
  开局看不到 KD，需要在编辑器里飞到落点；
- 建议机位：**position ≈ (1500, 8, −1535)**，看向 **(1500, 3, −1590)**（约 55m 外，能同时看到 KD 与楼群）。

> 后续「city 需要游戏相机 / 相机挂角色 / 控制器转移」属于**游戏逻辑**额外部分：
> 要么加一个真正消费 `CameraComponent` 的 system（当前没有），要么在运行时相机控制器里接管。
> **2026-12-03 定案：目前以公告牌版本为正式版，骨骼/状态机/脚本等"多余的部分"暂不改动**；
> 待需要时再与游戏相机、角色控制器一起推进。

### 17.3 验证清单

1. 加载 `City.scene.json`：日志出现 KD 实体构建（`mesh geometry='kd03' found in geoMap`），无 `[Jolt]` 告警；
2. `PhysicsWorld::GetBodyCount()` = **3083**（3082 静态 + KD 动态）；
3. 飞到 (1500, 8, −1535) 看向 (1500, 3, −1590)：点工具栏播放键 → **KD 从 y=25 自由落体，落到地面停住**（约 2.2s，不穿地）；
4. 触地后不抖动、不下沉（接触求解稳定）；暂停后拖动 KD 到空中 → 继续 → 再次下落；
5. 保存场景再重载：`collider.fit` / `physics` 原样往返。

---

## 十八、物理组件卡 + 地面碰撞对齐 + 公告牌正式版数据（2026-12-03）

### 18.1 物理 ECS 组件卡（可调碰撞体）

| 项 | 内容 |
|:--|:--|
| 新增文件 | `Editor/EditorLib/Properties/Editors/PhysicsEditor.cpp`：`RegisterColliderEditor()` / `RegisterRigidBodyEditor()` |
| 注册 | `ComponentEditorRegistrations.h` 声明 + `Editor.cpp` 在 `RegisterMeshEditor` 之后调用（19 个语言键，中英 0 缺失） |
| 碰撞体卡 | 形状(Box/Sphere)、半尺寸/半径、局部偏移、对象层、触发体 |
| 刚体卡 | 运动类型(Static/Kinematic/Dynamic)、质量、摩擦、弹性、线/角阻尼、受重力、允许休眠、对象层 |
| **生效链路** | 改任一字段 → 组件 `dirty = true` → `PhysicsWorld::SyncFromECS` **预扫描**销毁旧体（先收集再删除，避免遍历中改容器）→ 同帧走"首次出现"分支按新字段重建 → **next frame 生效** |

### 18.2 地面碰撞体"比地面低一点"：取证与修复

直接读 `.dxmesh` 头（`DxMeshHeader.boundsMin/Max`）实测：

| 网格 | Y 范围 | 顶面 |
|:--|:--|:--|
| `mapChip03` | [0.000, 0.047] | **0.047** |
| `mapParts00` | [-2.000, 0.000] | **0.000** |
| `kd-03` | [-1.306, 0.429] | 脚底 −1.306（身高 1.735m） |

结论：`fit:"mesh"` 的盒**顶面 = 网格 max.y（精确对齐）**，公式没问题；"低一点"来自**地面由多块芯片叠成、顶面高度不同**（0 vs 0.047）——站在较低芯片的碰撞体上就会视觉下陷。

修复（数据可声明，引擎不猜）：

- `ColliderDesc` 新增 **`fitBiasY`**（米，缺省 0，`to_json` 非零才写）：`fit:"mesh"` 时把盒在**世界 Y** 上抬这个量；
- 公告牌正式版数据：**71 个 `mapParts*` 地面芯片**统一 `fitBiasY = 0.047`，把盒顶抬到 `mapChip03` 的统一地面高度。

### 18.3 公告牌正式版城市数据（`City.scene.billboard.json`，备份 `.bak`）

| 项 | 数值 |
|:--|:--|
| 实体总数 | 6855（6854 + KD） |
| 新增 `collider{box, fit:"mesh"}` + `physics{static}` | **3082**（其中 71 个地面芯片带 `fitBiasY`） |
| 跳过（公告牌=树，无实体几何） | 3767 |
| 跳过（水） | 4 |
| 跳过（无网格，Sun） | 1 |
| 错挂（树/水带 collider） | **0** |
| KD | `KD03_City` 在 **(1500, 25, −1590)**（城市中心地面芯片正上方），`dynamic` + `box fit:"mesh"` |

> 注：旧的 `City.scene.json` 已由用户替换为公告牌版本（目录里只剩 `City.scene.billboard.json`），
> 本节的改动**只针对公告牌版本**，符合"只需处理公告牌版本"的口径。

### 18.4 骨骼 / 状态机 / 脚本：优先级排序（结论：骨骼 → 状态机 → 脚本）

| 顺序 | 项目 | 为什么排这里 | 现状与工作量 |
|:--:|:--|:--|:--|
| **1** | **骨骼 + 蒙皮渲染** | 动画的**地基**：没有蒙皮渲染，状态机只能推动整体位移，脚本也只能改 Transform，很快撞天花板 | 资产齐（`kd-03.bone` / `kd-03.dxmesh`（stride=64 蒙皮顶点）/ `KD-03.character` 内含 stand/walk/jump/land/fly_* clips）；引擎已有 `SkeletonLoader`/`CharacterLoader`/`AnimLoader`/`AnimationManager`/`SkinnedRenderItemBuilder`，**缺 ECS 组件与渲染接线**。约 3~5 天 |
| **2** | **状态机（数据驱动）** | 有了"能播 clip"才有意义；状态→clip→过渡条件做成 **JSON 状态图**，新增状态**不用重编译** | 需要骨架+动画播放先就绪；解释器 + 数据格式约 2~4 天 |
| **3** | **脚本** | 脚本是**编排者**：消费骨骼/状态机/物理。先做脚本 = 只能驱 Transform，价值低 | 1~2 周（VM 接入 + 绑定 + 热重载）；建议受限 API，只暴露"意图/输入"，不把死逻辑搬进脚本 |

"避免重编译"的三层现状：

- **数据层（已具备）**：场景 JSON（`physics`/`collider`/`fitBiasY`/材质/依赖）、`renderer.json`、`frame_resource.json`、语言包 —— 改这些**无需重编译**；
- **状态机层（建议下一步）**：JSON 状态图（state → clip + 过渡条件/参数），同样免编译；
- **脚本层（最后）**：嵌入式 VM（Lua/Wren/AngelScript 之一）或"数据驱动行为表"，热重载；**前提是骨骼/状态机已稳**。

> 现状口径：**公告牌版本为正式版** → 骨骼/状态机/脚本三者**暂缓**，先巩固物理与数据管线。

### 18.5 验证清单

1. 重编译后选中任意实体：属性卡出现 **Collider** / **Rigid Body** 分组，改半尺寸/质量 → 下一帧刚体重建（KD 下落高度或落地位置随之变化）；
2. 加载 `City.scene.billboard.json`：`GetBodyCount()` = **3083**（3082 静态 + KD）；
3. 飞到 (1500, 8, −1525) 看向 (1500, 3, −1590)：播放后 KD 落地**不再视觉下陷**（mapParts 芯片顶面已抬到 0.047）；
4. 树（公告牌）/水可穿过；建筑/地面挡住 KD；
5. 保存再重载：`fit` / `fitBiasY` / `physics` 原样往返。
