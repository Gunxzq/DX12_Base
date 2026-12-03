# HZB 链模型定案（语义无关的 HZB 资源管理）

> 状态：✅ **定案（2026-11-30）并已实施（2026-12-01 清理：删除已被取代的遍历尝试记录与冗余索引）**
> 范围：`Engine/Renderer/Effects/Hzb/`、`Shaders/HzbBuild.cs.hlsl`、SSR 侧绑定与遍历
> 前置：`Docs/architecture/rendering/ReversedZMigration.md`（Reversed-Z 已落地，归约语义随之翻转）
> 关联：`Docs/architecture/culling/S5_HZBOcclusion.md`（两趟 HZB、跨帧消费）、
> `Docs/architecture/culling/S7_ShadowCulling.md`（HZB 数组 + 每视口 `hzbIndex`）、
> `Docs/todos/SSR_Roadmap_20261130.md` 阶段 B（本定案取代其笼统描述）、
> `Docs/todos/SSR_Todo.md`（P2 接触阴影 = 本帧 HZB 第二消费者）

---

## 一、背景：Reversed-Z 把归约语义翻了过来

Reversed-Z 下 `近 = 1、远 = 0`，因此"数值越大越近"：

| 查询形态 | 需要的量 | 归约（Reversed-Z） | 现状 |
|---|---|---|---|
| "物体是否整体在遮挡物之后"（一次性保守判定，如遮挡剔除） | 区域**最远**面 | `min` | ✅ `HzbBuild.cs.hlsl` 已改 min |
| "沿射线前进，何时碰到东西"（步进，如 SSR/SSGI/接触阴影） | 区域**最近**面 | **`max`** | ✅ 已接入（`SsrManager` 持有 `Nearest(max)` 链） |

结论：**Reversed-Z 没有把两条链合并，只是把两者角色对调**。剔除要 `min`（最远面）、
射线步进要 `max`（最近面），二者是不可互相替代的两种归约。

> 注意阵营归属不看"谁保守"，看**查询形态**：屏幕空间/接触阴影与 SSR 同样是沿射线步进，
> 因此属于 `max` 阵营（`SSR_Todo.md` P2 已写"接触阴影 = 本帧 HZB 第二消费者，对齐 SSR 语义"）。

另一个**生命周期**反例（决定"不能共用同一份资源"）：剔除链**故意消费上一帧 HZB**
（两趟方案，`S5_HZBOcclusion.md §1.2`），而 SSR 必须消费**本帧** HZB——共享同一资源必然冲突。

---

## 二、决策一：HZB 管理器语义无关，不引入 `type`

**不采用** `HzbType { Culling, SSR, Shadow }` 这类枚举——那会把"用途"焊进 HZB 的语义，
新增用途就要改管理器，且管理器被迫知道上层怎么用。

**采用**：管理器只描述"一条 HZB 链的形状"，不知道谁在消费。用途留在上层的薄封装里。

> 该"上层"的实体化即 **`ViewRegistry`（多视口层 / 多视口管理器）**：负责视口登记（含 `sliceCount`/`depthSourceId`/HZB 链选择）、
> 每视口资源租约与调度。设计与职责边界见 `../culling/PerViewResources.md` §〇。

| 元数据字段 | 含义 | 谁决定 |
|---|---|---|
| `reduction`（Min / Max） | 选择构建 shader 变体 | 上层 |
| `format`（R32_FLOAT / R16_FLOAT） | 精度与显存 | 上层 |
| `resolution`（全 / 半 …） | 源分辨率（mip 数由管理器推导） | 上层 |
| `sliceCount` | 数组层数（= 视口数，当前 1） | 上层 |
| `cadence`（EveryFrame / OnDemand） | 重建触发方式 | 上层策略，管理器执行 |
| `rounding`（隐含） | R16 量化朝哪边偏 | **由 `reduction` 推导**，不暴露 |

管理器对外只有：`CreateChain(desc) → id`、`RequestBuild(id)`、`GetArraySRV(id)`、
`GetMipUAV(id, mip, slice)`、`OnResize`、`ReleaseChain(id)`。
**不提供** `GetOcclusionHZB()` / `GetSsrHZB()` 之类带语义的入口。

---

## 三、决策二：始终数组，对外是"单元素数组"

**每个链元素一律按 `Texture2DArray`（`ArraySize = N，N ≥ 1`）分配**，当前 N = 1；
shader 一律声明 `Texture2DArray` + slice 索引，单视口时 `slice = 0`。

理由：

1. **声明统一**：剔除 CS 已是 `Texture2DArray` + `Load(int4(x, y, hzbIndex, mip))`
   （`InstanceCulling.cs.hlsl:189-192`，`hzbIndex` 由 `ViewFrustumData` 下发）；
   SSR 目前是 `Texture2D gHzb : register(t3)`（`SSR.hlsl:26`）。统一后，
   将来给 SSR 加"按视口"能力零改动。
2. **D3D12 视图规则**：`TEXTURE2D` SRV 只对单层资源合法；N > 1 后必须走数组视图。
   现在就统一，避免同时维护两套声明与两套取 SRV 路径。
3. **现状已是"视图先行"**：资源 `DepthOrArraySize = 1`（`HzbManager.cpp:105`）、
   数组视图 `ArraySize = 1`（`:161`），注释也写了"将来按视口数扩容"（`HzbManager.h:45`）。
   本决策只是把它从"特例"变成"统一形态"。

### 3.1 分辨率差异靠 **mip**，不靠 slice

同一数组内所有 slice 必须同尺寸/同 mip 数（D3D12 硬性约束）。因此"不同分辨率的消费者"**不能靠 slice 区分**，
只能共享一条**全分辨率 + 完整 mip 链**，按需取层级：

| 消费者 | 采样层级（全分辨率链） |
|---|---|
| SSGI（全分辨率） | mip 0 |
| **SSR（分层 DDA）** | **按屏幕跨度动态选 `startMip`**（cell ≈ 射线屏幕长度 / 48，并受"≤ 射线长度"与 `maxMip` 钳制） |
| 体积云/雾（1/4） | mip 2 |

SSR **不固定**取某一层：`startMip` 由屏幕跨度导出，格内精判一律落在 mip0（见 §8.19）。

### 3.2 UAV 槽位布局

按 **`mip × slice` 二维连续区域**分配（当前 slice=0 时等价于现有的"每 mip 一个 UAV"，
`m_mipUAVs` / `m_uavBaseSlot` 模式）。扩容只改 N，不改布局算法。

---

## 四、决策三：频率与格式解耦；构建可合并但不强制

| | CullingChain | RayTraceChain |
|---|---|---|
| reduction | Min（最远面） | **Max（最近面）** |
| format | R32_FLOAT | R32_FLOAT 起步（R16 待实测后单开一轮） |
| resolution | 全分辨率 | 全分辨率 + 完整 mip 链 |
| sliceCount | 视口数（当前 1） | 同 |
| cadence（**仅元数据**，见 §4.2） | 声明为 OnDemand | 声明为 EveryFrame |
| 消费者 | 遮挡剔除 | SSR、SSGI、接触阴影、体积雾 |

**关于"不合并构建 pass 是否增加剔除开销"——不增加，分清两笔账：**

| 开销 | 是否受链数影响 |
|---|---|
| 实例剔除 CS dispatch（按 视口 × 段 派发） | **不受影响**，链数不改变派发次数 |
| HZB 构建 CS（全屏 mip 链归约） | 受影响，但这是"深度图归约"，不是剔除 |

**可选优化（不破坏解耦）**：同一 pass 读一次源、写两个 UAV，但各自独立 dirty 标志——
某帧只有 `RayTraceChain` 需要重建时跳过另一条的输出。合并只是省重复源读取的技巧，
**不是把频率绑死**；默认各自调度。

### 4.2 构建触发：dirty 机制，与 cadence 解耦（2026-11-30 定案）

频率必须拆成三层，不能用一个字段承担：

| 概念 | 内容 | 归属 |
|---|---|---|
| **形状** | reduction / format / resolution / slices | 链描述（数据） |
| **频率声明** | "这条链期望多久建一次" | **元数据**：UI 展示、日志、未来数据驱动字段；**不参与判定** |
| **构建触发** | 本帧是否真的录命令 | 外部调用点（唯一权威）+ 管理器 dirty 机制 |

机制（对齐 `LightManager` 的 `m_lightDirty` + 外部每帧 `UpdateAndUpload` 模式，`LightManager.cpp:179-197`）：

```cpp
// 外部职责（功能）：只声明"深度可能变化"，不做构建决策
void MarkDirty(HzbChainId id);

// 外部职责（时机）：每帧调用一次，内部遍历所有链按 cadence + dirty 批量构建
//（与 LightManager::UpdateAndUpload 同构）
void UpdateAndBuild(CommandList&, ID3D12Resource* depthRes,
                    D3D12_GPU_DESCRIPTOR_HANDLE depthSRV);
bool HasPendingBuild() const;   // 无待建链 → 外部连命令列表都不取

// 单链原语（内部复用；外部特殊场景可直接用）
void Build(CommandList&, HzbChainId id, ...);
```

**构建决策的唯一位置 = `NeedsBuild()`**（外部不再决定"建不建"）：

| cadence（策略声明） | 判定 |
|---|---|
| `EveryFrame` | 每帧构建（射线链：SSR 每帧需要新 HZB，无法复用） |
| `OnDemand` | 仅 `dirty` 时构建（剔除链：静止复用上一帧 —— 正是两趟语义） |

- 外部只做两件事：可能变化时 `MarkDirty` + 每帧调一次 `UpdateAndBuild`。
- 管理器**不知道"为什么脏"**——语义仍无关；dirty 是它能合法知道的资源级事实。
- 静止帧（只剩 OnDemand 链）不录任何命令，连命令列表都不取。
- **禁止双权威**：不得再出现"外部显式请求 + 内部闸门"两套逻辑并存——那会退化成
  "外部忘了请求 → 链永久不建"的静默失效（与 `Content/Renderers/opaque.renderer.json` 里
  长期被解析器忽略的 `depthFunc` 属同类病：**字段存在、语义不在**）。
- 链创建后 `dirty = true`：保证首帧必建一次（不建则 HZB 全远值 0 → 只做视锥剔除，正确但失去遮挡收益）。

**"该建"的判据属于消费者，且判据是"深度内容是否变化"，不是"相机是否运动"**：
动态实体、地形形变、程序化内容都会改深度。静态场景（如 City，`entityMotionPolicy=static`）下
主相机 `ViewProj` 变化是**充分条件**；一旦接入动态实体，必须把实体变化也纳入 `MarkDirty`。

### 4.3 职责边界：谁录命令、谁提交

| 环节 | 归属 |
|---|---|
| 命令列表创建、提交（`SubmitRenderCommand(RenderPhase::HZB_Build)`）、分配器回收 | **外部**（HZB_Build 阶段的 Render 系统） |
| 逐 mip 的 `ResourceBarrier` / `SetPipelineState` / `SetComputeRootDescriptorTable` / `Dispatch` 录制 | **内部**（`HzbRenderer::Execute`） |
| 入口/出口对称屏障 | 内部（与录制同处，保证"未构建"的早退发生在任何屏障之前） |
| 远值内容填充（创建/重建时一次性） | **内部**，且会自建 cmd + `Flush` 同步——这是唯一"管理器内部提交命令"的例外，仅发生在资源创建期 |

即：**外部管时机与提交，内部管 DX12 命令封装**。管理器不持有命令列表、不提交帧内构建。

### 4.4 多链在同一帧的时序（2026-11-30 补充）
- **同一 `HZB_Build` 阶段、同一命令列表内逐链录制**：每条链各自做 `COMMON→UAV→COMMON` 对称屏障，
  重复过渡同一深度源也合法（后续可把深度屏障提到链循环外，纯优化，当前 1 链无收益）。
- **射线链**（EveryFrame）在同一阶段构建，下游 `RenderPhase::SSR`（Lighting 之后）采样 → 本帧数据，时序正确。
- **剔除链**消费**上一帧** HZB（阶段一派发早于 HZB_Build）→ 静止复用 / 移动重建都不会产生跨帧错位。
- 因此 `HasPendingBuild()` 只要存在 EveryFrame 链就恒真：静止时仍会取命令列表，这是 SSR 的必要开销。

### 4.5 链 ↔ 深度源：创建时显式绑定（2026-11-30，多视口修正）

**问题**：`UpdateAndBuild(cmd, depthRes, depthSRV)` 只接受**一个**深度源。一旦多视口成立
（主相机深度 / 各阴影视口的深度），不同链必须从**不同**深度源构建，单源批量更新就错了。
HZB 元数据（reduction/format/slices）里也没有任何字段说明"这条链吃哪份深度"。

**修正**：把深度源升级为**显式绑定 + 每帧源表**。

```cpp
struct HzbDepthSource {
    ID3D12Resource *resource = nullptr;            // 屏障用
    D3D12_GPU_DESCRIPTOR_HANDLE srv = {};          // 采样源（HzbBuild 的 t0）
    bool valid = false;                            // 本帧该源是否可用（资源丢失/未就绪 → false）
};
inline constexpr uint32_t kMaxHzbDepthSources = 8;
inline constexpr uint32_t kDefaultHzbDepthSource = 0;

struct HzbChainDesc {
    // ... reduction / format / width / height / sliceCount / cadence ...
    uint32_t depthSourceId = kDefaultHzbDepthSource;  // 创建时声明：本链吃哪个深度源
};

void UpdateAndBuild(CommandList&, const HzbDepthSource *sources, uint32_t sourceCount);
bool HasPendingBuild(const HzbDepthSource *sources, uint32_t sourceCount) const;
void Build(CommandList&, HzbChainId id, const HzbDepthSource &source);   // 单链原语
```

- **创建时明确**：`depthSourceId` 越界在 `CreateChain` 即报错，不再等到构建期靠参数猜。
- **每帧源表由上层组装**：知道视口/池的一层负责把 `DepthStencilHandle`/视口深度解析成表项；
  HZB 管理器只按 id 取用，**不依赖 `DepthStencilPool`/具体视口**，语义仍无关。
- **依赖资源丢失 = 自动安全降级**：`UpdateAndBuild` 对每条链先解析源，
  `sourceId 越界` 或 `sources[id].valid == false` → **跳过该链、保留 dirty、节流告警**，
  等源恢复后下一帧自动补建。不允许"源缺失时消费 dirty"（否则链永久停在旧内容）。
- 与数组的关系：**同一数组内 slice 必须同尺寸/格式**，所以"不同分辨率的视口"不能塞进同一链的
  slice，而应各自成链、各绑自己的深度源（`depthSourceId` 区分）。`sliceCount` 只用于
  **同尺寸多视口**（例如未来同分辨率的多个光源视口）。

**关于句柄系统**（回答"我们有句柄系统可用吗"）：

| 需求 | 现有机制 | 是否用于 HZB |
|---|---|---|
| 资源引用 + fence 延迟释放 | `GpuResourceHandle` + `GpuResourceManager::Release(handle, completedFence)` | **暂不用**：深度源由视口/池持有，HZB 只在帧内临时使用（不跨帧持有指针） |
| 深度缓冲生命周期 | `DepthStencilPool::Allocate/Release`（`DepthStencilHandle`） | **由上层解析成 `HzbDepthSource`**，管理器不碰池 |
| HZB 链本身跨系统共享 | （未来）`HzbChainHandle`（index+generation、AddRef/Release） | 见 §9.1：等第二个消费者出现再升级 |

即：HZB 对深度的引用是**帧内借用**（指针 + 描述符句柄，每帧重新给），因此不需要引入引用计数；
一旦出现"跨帧持有 HZB 链"的消费者，升级的是**链**的句柄（§9.1），而不是深度源。

---

## 五、决策四：R16 的量化方向由 reduction 推导

若把射线链切到 `R16_FLOAT`，构建期舍入必须**保守**：

| 链 | 保守方向 | 舍错方向的后果 |
|---|---|---|
| Min（最远面） | 朝**更远**（reversed 下更小）取整 | 误剔（本该可见被剔掉） |
| Max（最近面） | 朝**更近**（reversed 下更大）取整 | 跳过判定过度自信 → 漏反射 |

这条也说明"两条链打包成 RG 一张纹理"不合适：两个通道需要**相反的舍入策略**。

> 格式与 shader 声明的关系（纠正早前的说法）：**不需要做格式转换**。
> D3D12 的 SRV 格式强转要求 TYPELESS 同族，`R16_FLOAT → R32_FLOAT` 不合法；
> 但 HLSL 声明 `Texture2DArray<float>` 本就能读 R16_FLOAT 与 R32_FLOAT，
> SRV 用资源原生格式即可，shader 零改动。

---

## 六、决策五：消费者只拿元数据引用，语义留在上层

```cpp
struct HzbRef {
    HzbChainId chainId;   // 不透明 id（不是枚举语义）
    uint32_t   slice;     // = 视口索引
    uint32_t   mipCount;  // 该链可用层级数
};
```

- `HzbRef` 随 `ViewFrustumData` / Pass 参数下发；现有 `hzbIndex = 0xFFFFFFFF`（无 HZB）与
  `hzbMipCount = 0`（禁用）的**消费侧哨兵语义保持不变**（`Frustum.h:20-21`）。
- 上层各自写薄封装，例如：
  - 剔除层：`cullingHzb = CreateChain({Min, R32, 全分辨率, 视口数, OnDemand})`
  - SSR 层：`traceHzb = CreateChain({Max, R32, 全分辨率, 视口数, EveryFrame})`
- 语义名字只出现在这两处封装，管理器完全不知道"剔除/SSR"。

---

## 七、风险与对策

| 风险 | 后果 | 对策 |
|---|---|---|
| 消费者绑错链（把 Min 链给 SSR） | 画面"能跑但语义错"，极难查 | `HzbRef.chainId` 校验 + 强类型 getter；SSR 只接受 Max 链 |
| 槽位按 链 × mip × slice 膨胀 | 描述符预算与扩容复杂 | 每链一段连续槽位（沿用 `m_uavBaseSlot` 模式，扩到链维度） |
| OnResize 漏建某条链 | 尺寸错位/崩溃 | 统一 `RebuildAll()` 内部链循环（规则 9：尺寸未变不重建） |
| 单链/数组两套声明并存 | 将来扩容要改多处 | 本定案：**始终数组**，从源头消除 |
| 消费者漏标 dirty | 链永久不建（静默失效，画面只做视锥剔除） | 链创建即 dirty；`cadence` 不参与判定（避免"以为配了就有人建"）；日志可打印各链构建次数 |
| 把"构建合并"当成"频率合并" | 想降频时被另一条链卡住 | dirty 标志独立；合并只是可选优化 |

---

## 八、实施步骤（每步可独立验证）

| # | 内容 | 验证 |
|---|---|---|
| 1 | `HzbManager` 重构为"链容器 + 链描述"：`CullingChain` 行为与语义**完全不变**（纯结构重构） | 画面与日志（`readback: visible/sumCounts`）与重构前逐帧一致 |
| 2 | 资源统一为数组形态（`ArraySize = N`，N 当前 1），shader 侧统一 `Texture2DArray` | RenderDoc 看 SRV 维度为 Texture2DArray、slice 0 有内容 |
| 3 | 新增 `RayTraceChain`（`Nearest = max` / R32 / 全分辨率 / EveryFrame），构建 shader 支持 `gReduction` | ✅ **已实施**：`HzbBuild.cs.hlsl` 按 `gReduction`（0=Min / 1=Max）执行；链由 `SsrManager::Initialize` 创建并持有（`m_hzbChainId`），`Shutdown` 归还。链内容为**深度图原样 NDC 值**（构建端不做深度线性化，消费端比较时 `LinearizeNdc`） |
| 4 | SSR 绑定射线链并重写 `TraceReflection` | ✅ **已实施（2026-12-01）**：分层 DDA——粗层按 cell 边界整格空域跳过（`dFar < cellNearest`，NDC 存 + `LinearizeNdc` 比较）、mip0 逐 texel 精判 + 二分 + 厚度/背面校验（见 §8.19）。严格多级下探（部分空格走中间层）为**可选项**，当前未做 |

> 步骤 3 之后不要再回到"SSR 采样剔除链"的写法：两条链的归约方向互斥，
> 混用只会得到"看似正常但反射内容系统性偏移"的结果。

---

### 8.4 Hi-Z DDA 范式与判据来源（✅ 2026-11-30）

> 注（2026-12-01）：本节记录**判据与范式来源**；现行实现见 §8.19（cell 边界 DDA + 逐像素精判），
> 不用下表的 `dir3.z` 每像素近似，也不保留升层/降层那套状态机。

按 FidelityFX SSSR / Flax 的 Hierarchical Z 遍历范式归纳：

| 环节 | 规则 |
|---|---|
| 射线状态 | `float3 S = (uv.xy, ndcZ)`；方向 `dir3` 归一化到"1 像素"（uv 较大轴 = 1px，z 同步带每像素增量） |
| 升层（安全） | 在 `nextS` 处采该层 HZB（Max 归约 = cell 最近面）：`nextS.z > cellNearest` → 射线在整个 cell 之前 → `S = nextS; mip = min(mip+1, 5)` |
| 降层（碰撞） | 否则若 `mip > 0` → **原地** `--mip`（位置不变），用更细网格重测 |
| 命中（mip0 碰撞） | 在 `[S(未穿越), nextS(已穿越)]` 之间二分 7 次；校验 `0 <= sceneHit - hit.z < 1.3·|dir3.z|` |
| 假阳性/过深穿透 | `S = nextS` 并**升一层**继续（否则会在遮挡区以 1px 爬完剩余行程） |
| 上限 | `kMaxMip = 5`（32px）、`kMaxSteps = 96`、出屏即 break |

**依赖与限制**：

- 必须使用 **Max 归约**的 HZB（Reversed-Z 下 = 最近面），即已有的 `Hzb_Max_Nearest` 射线链；
  用剔除链（Min = 最远面）会永远判"安全"，整条射线跳过所有几何。
- `dir3.z` 沿像素线性插值是近似：mip 越大误差越大 → 上限 5；若出现"穿透细物体"，
  先把 `kMaxMip` 降到 4，再考虑把 `dir3.z` 改为按每步重新投影求真实 NDC 深度。
- 方向无关的保守判据是关键：`rayFarthest` 必须取两端**更远**者，不能只取出口——否则朝相机的反射会被误判为"安全"。

**两个方向性假定（2026-11-30 定位）**：相机朝向不同时命中率差异巨大，根因是两处隐含的"方向"假定：

| 假定 | 问题 | 处理 |
|---|---|---|
| 保守判据只取出口 `nextS.z` | 隐含"沿射线深度单调变近"，**只在射线远离相机时成立**；朝相机的反射会被误判为"安全"而越过真实几何 | 改为 `rayFarthest = min(S.z, nextS.z)`（reversed 下取更远端点），方向无关 |
| 屏幕投影退化（`dirMaxAbs ≈ 0`） | 正对平面 / 反射沿视线时，射线在屏幕上几乎不动，屏幕空间没有可用信息 | 明确返回 miss（不可在该像素自判命中：起点就在反射面上，会照出自己） |

> 修正 `min` 之后若仍出现"掠射命中少、正对命中多"，属**部分物理合理**：掠射时反射射线很快射向天空/屏幕外，
> 屏幕空间内本就没有可反射的内容（会回退天空盒）。区分方法：看反射图里**连近处几何的倒影是否也没有**——
> 完全没有 → 仍是算法问题；只有远端缺失 → 屏幕空间固有边界。

### 8.18 三引擎源码对照：深度推进方式与 Hi-Z 碰撞规则（✅ 2026-11-30）

直接读源码核对两个争议点（Godot 4 `screen_space_reflection.glsl`、Unity HDRP
`ScreenSpaceReflections.compute`、AMD FidelityFX `ffx-sssr/ffx_sssr.h`，加上此前的 Flax `SSR.hlsl`）：

**问题①：屏幕空间里是否对 z 做 `1/w` 透视校正插值？**

| 引擎 | 关键源码 | 结论 |
|---|---|---|
| Godot 4 | `screen_ray_dir /= abs(screen_ray_dir.z);` → `cur_screen_pos = screen_pos + screen_ray_dir * t;`，并注释 *"Z is either -1.0 or 1.0 so we don't need to do a divide."* | **线性推进 (uv, z)**，无校正 |
| Unity HDRP | `rayOrigin = float3(positionSS + 0.5, deviceDepth); rayDir = reflPosSS - rayOrigin; … rayPos = rayOrigin + t * rayDir;` | **线性推进 (uv, deviceDepth)**，无校正 |
| FidelityFX SSSR | `position = origin + current_t * direction;` / `t = boundary_planes * inv_direction - origin * inv_direction;` | **线性推进**，无校正 |
| Flax | `currOffset += rayStep`（float3 = uv + ndcZ），配 `depthDiffError = 1.3·|rayStep.z|` | **线性推进**，用误差带吸收非线性 |

⇒ **四份实现无一在屏幕空间对 `z_ndc` 做 `1/w` 校正**：它们直接在 `z_ndc` 上线性推进，用误差带吸收非线性。
本项目现行实现（§8.19）走另一条等价路径——`uv` 屏幕线性 + `rayZ = 1/lerp(1/w0, 1/w1, t)` 的**透视正确深度插值**，
因此不再需要那个 A/B 开关（`kSsrUsePerspCorrectZ` 已随重写移除）。

**问题②：Hi-Z 碰撞时是否原地降层？**

| 引擎 | 规则 |
|---|---|
| HDRP | 注释写明三条：撞 cell **墙** → 升层并前进；撞**下方 floor** → 降层并前进；撞**上方 floor** → 降层且**不前进**（`t` 保持）；随后 `mipLevel += (hitFloor || belowFloor || rayTowardsEye) ? -1 : 1;` |
| Godot | `mip_offset = hit ? -1 : +1`；**mip0 处容差校验失败时 `mip_offset = 0`（冻结 mip，防反复升降振荡）** |
| FidelityFX | `current_mip += skipped_tile ? 1 : -1;`（跳过→升层，否则降层；位置由 `AdvanceRay` 的重交点决定） |

⇒ "碰撞时位置不动、只降层"是 HDRP 的一条分支（撞上方 floor），并非所有情况都原地；
Godot/FidelityFX 在碰撞时仍会把 `t` 推进到 cell 边界交点。**本项目重开 HZB 时应照抄这两条**：
① 降层分支里区分"是否允许前进"；② mip0 容差失败冻结 mip。

**两个额外收获（可直接迁移）**：

1. **HDRP 关于 max-only HZB 的警告**（源码注释）：*"both rays towards the eye, and tracing behind
   objects has linear rather than logarithmic complexity! This is due to the fact that we only store
   the maximum value of depth, and not the min-max."*
   → 与我们 §8.4 用 `min(S.z, nextS.z)` 做方向无关判据的结论互相印证：朝相机的射线在只存 max
   的 HZB 上会退化，必须按方向处理。
2. **HDRP 的厚度仿射化**：`bounds.w = bounds.z * _SsrThicknessScale + _SsrThicknessBias;`
   （注释给出由"相对线性厚度"到 device depth 的推导：`b = d/(1+ε) - n/(f-n)·ε/(1+ε)`）
   → 一次 `mad` 即得命中下界，避免每个候选做 `LinearDepth` 反投影（我们在命中校验里做了 2 次
   `invViewProj`）。**待办**：把 `near/far` 加进 `cbSSR`，然后按此式改造厚度判定（需 C++ 侧配合，
   非本次改动）。

### 8.19 现行实现：分层 DDA（✅ 2026-12-01）

`TraceReflection` 已由"世界空间等距步进"改为**分层 DDA**：两个 DDA 互不干扰——粗层负责空域跳过，
mip0 负责命中精度。

| 环节 | 公式 / 做法 |
|---|---|
| 起点 | `worldPos + N·0.15m + R·0.02m`（沿**法线**偏置做自相交防护） |
| 屏幕坐标 | `uv = (ndc.x·0.5+0.5, 0.5 − ndc.y·0.5)` —— **必须翻转 Y**（D3D NDC Y 向上 / 纹理 V 向下，见 `Docs/bugs/BugFix_HZB_NDC_UV_YFlip.md`） |
| 终点 | 依次尝试 1000/200/40/8 m，取第一个 `w > 0` 且未极端出屏的 |
| 参数化 | `uv(t) = uvStart + Δuv·t`；`rayZ(t) = 1/lerp(1/wStart, 1/wEnd, t)`——屏幕上线性的是 `1/w` |
| 粗层跳跃 | `DdaCellExit` 在 `startMip` 网格上取"该步正好跨到 cell 边界"的 `[tCur, tExit]`；`dFar = max(rayZ(tCur), rayZ(tExit))` 与 `LinearizeNdc(HZB[cell])`（`Max` = cell 内最近面）比，`dFar < cellNearest·0.999` ⇒ 整格无交点，一次跨过去 |
| 跳过后的基准 | 跳过条件本身就证明"射线在该格所有表面前方" ⇒ `prevDelta = −1`、`tPrevSample = tCur` **免费标定**，故不存在"跳过区后第一格漏检"（旧版 `hasPrev` 清空的缺陷） |
| 非空粗格 | 记住该格（`denseCell`），内部改按 mip0 逐 texel 前进（1 像素/步）；每 `kDenseRetryPx` 个 texel 重试一次粗层，掠过几何后自动恢复整格跳过 |
| 穿越判据 | `delta = rayZ − LinearizeNdc(sceneNdc)` 由**负变正**（米制：`>0` = 射线已在表面之后） |
| 命中细化 | 在 `[tPrevSample, tExit]` 内 t 空间二分 5 次；厚度校验 `max(0.5m, 2%·sceneZ)` + 背面剔除 `dot(N_hit, R) > 0` 拒绝 |
| 天空 | `sceneNdc ≤ 0.001` → 本 texel 无交点，标定基准后前进 |
| 上限 | `kMaxSteps = 128`；出屏即 break |

**为什么对 `1/w` 而不是对 `w` 插值**：屏幕上线性的是 `1/w`。若直接对 `w` 线性插值，中段误差极大——
例如 `w` 从 2m 到 50m，`t=0.5` 处真值 `1/(0.5/2+0.5/50) = 3.85m`，而线性插值给 **26m**，
射线在 3D 里会被拉成曲线。`rayZ = 1/lerp(1/w0, 1/w1, t)` 才是正确的视空间深度插值。

**为什么 HZB 存 NDC 而不是线性深度**：NDC 远处精度不足只影响"拿 NDC 直接做距离比较"，
不影响"以 NDC 存储 + 极值降采样"；后者省掉构建期逐像素变换，也避免线性化与降采样的顺序耦合。
线性化统一在**比较那一刻**由 `LinearizeNdc` 完成（场景深度与 HZB 采样值过同一函数，才同度量）。

---

## 九、句柄化与数据驱动（设计储备）

### 9.1 链句柄化（暂不实施）

当前 `HzbChainId` 是管理器内部数组下标（id 0 保留 = 无效）。若出现**跨系统共享同一条链且生命周期不同**的需求，
应升级为句柄（对齐 `GpuResourceManager::Release(handle, completedFenceValue)` 的 fence 延迟释放，规则 11）：

| 项 | 形态 |
|---|---|
| 类型 | `HzbChainHandle { uint32_t index; uint32_t generation; }`（generation 防 ABA） |
| 引用 | `AddRef(handle)` / `Release(handle, completedFence)` |
| 释放 | fence 回调统一回收（与 `GpuResourceHandle` 一致） |

**触发条件（满足其一才做）**：① 第二个消费者出现且共享同一条链（如 SSR + 接触阴影共用射线链）；
② 消费者生命周期短于管理器（面板/探针/临时后处理各自持有并释放）。
当前 1 链 1 消费者、生命周期 = 整个运行期，`id` 足够；提前句柄化只增加 AddRef/Release 与释放时序，
出错表现为随机花屏/设备移除（无日志、最难查）。升级成本几乎为零：`CreateChain` 已是通用入口，
只需把返回类型从 id 换成 handle，内部数组结构不变。

### 9.2 数据驱动 HZB（设计储备）

可配置：`reduction / format / resolution / slices / cadence`（声明式、可枚举、无接线）。
**必须留在代码**：接线——谁消费哪条链、取哪个 mip、何时 `MarkDirty`。

三条护栏（前车之鉴：`Content/Renderers/opaque.renderer.json` 的 `depthFunc` 曾长期被解析器忽略）：

1. 配置字段必须真被消费；
2. 无消费者的链必须告警（否则静默占显存）；
3. **"是否构建"不能交给配置**（会出现"配了 OnDemand 但没人触发"的静默失效）。

启动条件：出现第二个消费者，或需要"免编译调参"时再做。
