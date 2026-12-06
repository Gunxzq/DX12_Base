# 独立视口独立资源（Per-View Independent Resources）设计

> 状态：2026-12-02 设计稿（**未实施 → ✅ 2026-12-03 已实施**：每视口独立缓冲（`ViewRegistry` 的
> `DrawCommandsUAV_V{v}` / `CompactInstanceData_V{v}`）+ 每视口一次 dispatch（A1）已是唯一路径，
> 共享段代码已删除；阴影侧另有独立构建器段 `ShadowRenderItemBuilder`）。用户定案：阴影**保留间接绘制**，但放弃"共用同一命令资源的不同段"，
> 改为**每个视口各自拥有独立资源**。
> 关联：`S7_ShadowCulling.md`（数据模型与 A1 定案修订、Step 2 待实施）、`ThreePassCompact.md`（三阶段数据流）、
> `ShadowRender_Rollback_Snapshot_20261102.md:58-60`（共用段的三个实测坑）、`PerViewResources.md`（本文）。

---

## 〇、多视口层（ViewRegistry / 多视口管理器）

### 0.1 现状：能力散落三处，缺一个归口

文档里**没有**名为"多视口管理器"的实体；相关能力分散在：

| 出处 | 已有的内容 |
|:--|:--|
| `S7_ShadowCulling.md`（29 处） | `gViewMask` 32 位掩码 + `ViewFrustumData` 每视口数组 + `CullParams` 瘦身 + **A1：每视口一次 dispatch** |
| `S5_HZBOcclusion.md:166` | `hzbIndex` / `hzbMipCount` **每视口**的 HZB 元数据（`0xFFFFFFFF` = 无视口） |
| `HzbChainModel.md` / `HzbManager.h:46,64,66` | `sliceCount`（"数组层数 = 视口数，当前 1"）、`depthSourceId`，并明确写着 **"每帧由上层（知道视口/池的一层）解析后填表"** |
| `ThreePassCompact.md` | 三阶段的输入输出语义 |

代码散点：`CullingLayer::SetFrustum(key, camera[, hzbIndex, hzbMipCount])`（key 0 = 主视口、1..N = 光源，`viewBit = 1u << key`）、
`SpatialHashGrid::kMaxCachedFrustums = 1 + 8`、`CullingPassContext`（`viewCount/batchCount/cullDataCount` + 命令段/紧凑段地址）、
编辑器在 `EditorOctreeCullingSystem` 里逐光源注册视锥。

⇒ 缺的正是"**谁负责把视口登记、每视口资源、剔除调度、消费对接统一起来**"这一层——
`HzbManager` 注释里那句「上层（知道视口/池的一层）」指的就是它，但它一直没有实体。

### 0.2 职责边界

**做**：
1. **视口登记与身份**：`role`(main / shadow / ssr / probe) + `index` + `bit` + 相机或光源 VP + HZB 链/`depthSourceId`；
   `viewBit = 1u << viewIndex` 为**唯一来源**；
2. **每视口资源租约**：向 `FrameResourceManager` 申请 `DrawCommands_v / GroupCounts_v / Offsets_v / Atomic_v / CompactInstanceList_v` 与描述符槽
   （与 §二/§三 的"独立资源"一一对应）；
3. **调度**：遍历**活跃**视口，每个视口调用一次剔除三阶段（A1）；未活跃视口**不分配、不调度、不消费**；
4. **消费端查询**：`GetViewResources(index)`（命令/紧凑地址、`batchCount`、`instanceCount`）、`GetViewHZB(index)`（SRV + slice + mips）；
5. **诊断**：每视口一条健康度日志（cmds / inst / 两个地址 / 段号 / `viewBit`）。

**不做**：不产出 PSO/根签名（渲染器职责）；不拥有 GPU 资源生命周期（`GpuResourceManager`/池职责）；不实现剔除算法（`CullingLayer` 职责）。

### 0.3 API 草案

```cpp
struct ViewDesc {
    ViewRole role;            // main / shadow / ssr / probe
    uint32_t hzbChainId;      // 关联 HZB 链（HzbManager），0xFFFFFFFF = 无
    uint32_t depthSourceId;   // 该视口吃哪个深度源（多视口区分）
    Camera   camera;          // 主视口/探针；阴影用 lightIndex + VP
    uint32_t lightIndex;      // 仅 shadow 视口有效
};

struct ViewResources {
    D3D12_GPU_VIRTUAL_ADDRESS cmdAddr;      // 本视口 DrawCommands 段
    D3D12_GPU_VIRTUAL_ADDRESS compactAddr;  // 本视口紧凑实例段
    uint32_t batchCount;                    // 每视口命令数
    uint32_t instanceCount;                 // 每视口实例上限（紧凑段步长）
    uint32_t viewBit;                       // 1u << viewIndex
};

class ViewRegistry {   // 多视口层（多视口管理器）
public:
    uint32_t RegisterView(const ViewDesc &desc);          // 返回 viewIndex（bit = 1<<index）
    void     UnregisterView(uint32_t viewIndex);
    void     UpdateView(uint32_t viewIndex, const Camera &camera);  // 每帧刷新矩阵/视锥
    void     BeginFrame(uint64_t nextFence);              // 为活跃视口申请各自资源段
    ViewResources GetResources(uint32_t viewIndex) const;  // 消费端用
    HzbViewBinding GetHZB(uint32_t viewIndex) const;       // SRV + slice + mipCount
    void     DispatchCulling(Renderer::CommandList &cmd);  // 每视口一次（A1）
    uint32_t ViewCount() const;
    uint32_t MaxViews() const;                             // = 资源集上限
};
```

### 0.4 与既有组件的分层关系

```
FrameResourceManager（内存与段生命周期）
        ▲ 依据活跃视口申请每视口段
ViewRegistry（多视口层：视口表 + 资源租约 + 调度 + 诊断）      ← 本文的归口载体
        │ 每视口一次 dispatch（A1）
CullingLayer（facade：SetFrustum / Upload / DispatchCulling，均按视口参数）
        │ 三阶段
CullingRenderer + CullingResourceManager（执行 + 缓冲/UAV 槽）
        │ 每视口输出
消费端：主视口 Opaque / 阴影 ShadowRenderer / SSR / HZB —— 各自 GetResources(viewIndex)
```

### 0.5 不变量

1. `viewBit = 1u << viewIndex` 唯一来源（`SpatialHashGrid` 分配），消费端不得自行推断；
2. 只有**活跃**视口才分配/调度/消费；
3. 每视口资源**互不别名**（地址区间不相交，诊断日志可核）；
4. HZB 链 `sliceCount ≥ 活跃视口数`，`depthSourceId` 由本层填（对应 `HzbManager.h:46` 的约定）。

### 0.6 与本文其余章节的关系

§一~§九 描述"每视口独立资源"的**数据模型与流程细节**；本节是这些细节的**归口与调度者**。
迁移 M1 起就把上述职责放进 `ViewRegistry`；M3 完成后 `CullingLayer` 只剩"给定视口执行三阶段"。

---

## 一、目标与原则

1. **一个视口 = 一套命令/计数/紧凑资源**：视口 v 拥有自己的 `DrawCommands`、`gGroupCounts/Offsets/Atomic`、`CompactInstanceList`；
2. **禁止跨视口共用同一资源的偏移段**——共用段的三个已知坑（`NumElements` 只按单视口申请 → 写入被静默丢弃；
   段容量只按单视口 → 越界打穿相邻段 → TDR；未扣 `FirstElement` → `#345`）在新结构下**结构性消失**；
3. **每视口一次 dispatch（A1）**：沿用 `S7` 2026-11-02 定案修订——一个 dispatch 只服务一个视口，
   索引里不再出现 `视口 × 批` 的乘法；
4. **共享只保留"输入侧"**：`CullData`、`gVisibleList`（带掩码，一条/实例）、`gVisibleCount`、`ViewFrustumData[]` 仍共享；
   输出侧（计数/命令/紧凑）全部按视口独立。

## 二、数据模型

| 资源 | 归属 | 元素数 | 索引约定 |
|:--|:--|:--|:--|
| `CullData` | 共享 | 实例数 | 每实例一条（`groupId`=段内命令索引） |
| `gVisibleList` | 共享 | 实例数 × `uint3` | `(groupId, srcSlot, viewMask)`；仍一条/实例（跨视口去重） |
| `gVisibleCount` | 共享 | 1 | 阶段三遍历上限 |
| `ViewFrustumData[]` | 共享 | `maxViewCount` | `planes[6] / viewProj / lightPosRange / hzbIndex / hzbMipCount / viewBit` |
| `DrawCommands_v` | **每视口** | `batchCount` × 56B | `[cmd]`（**无 v×B**） |
| `GroupCounts_v/Offsets_v/Atomic_v` | **每视口** | `batchCount` | `[cmd]`（**无 v×B**） |
| `CompactInstanceList_v` | **每视口** | `instanceCount` × 160B | `[slot]`（**无 v×N**，步长问题消失） |

> 关键差别：共享版里"每视口步长 = 实例上限 N"这个隐式约定不再存在，`startInst` 就是本视口紧凑列表的**相对下标**。

## 三、资源生命周期

1. **配置**：`frame_resource.json` 增加每视口条目
   `DrawCommandsUAV_V0..Vn`、`CompactInstanceData_V0..Vn`（上限 `kMaxViewResources`，建议先 2：主视口 + 阴影视口）；
   每条目容量 = **单视口**用量（不再 ×V）。
2. **每帧分配**：`EditorRenderBuilderSystems` 为每个**活跃视口**分别 `Allocate` 自己的条目，
   把地址写入对应的 `CullingPassContext[v]`；未使用视口不分配（省环空间）。
3. **命令模板拷贝**：`CullingRenderer::BeginFrame` 只给**本视口**拷它自己的模板（无拷贝循环）。
4. **描述符**：每视口独立 UAV/SRV 槽位（`UploadSRVs` 按视口调用，`NumElements` = 单视口元素数）——
   不再有"×V 后 NumElements 与段容量对不上"的风险面。
5. **回收**：沿用现有 fence 延迟回收（段/资源生命周期不变）。

## 四、CS 改造（每视口一次 dispatch）

| 阶段 | 现状（共享段） | 新做法（每视口独立） |
|:--|:--|:--|
| 一：剔除+计数 | 循环 `gViewCount` 个视口，按掩码位 `InterlockedAdd(gGroupCounts[v*B+cmd])` | **单视口**：只判定 `CullParams.viewIndex` 这一个视口；`InterlockedAdd(gGroupCounts[cmd])`；掩码仍写进 `gVisibleList[].z`（供阶段三过滤） |
| 二：前缀和 | 视口外层循环 + `v*B` 索引 | 只对本视口的 `batchCount` 做前缀和（`[cmd]`） |
| 三：紧凑+回填 | 按掩码逐位写多个视口区段 | 只处理掩码**含本视口位**的条目：`slot = offsets[cmd] + 组内原子`；`startInst = offsets[cmd]`（相对下标） |

`CullParams` 需增加 `viewIndex`（现有 `CullParamsPad0[2]` 可容纳前 4B）——**四端同步**：
HLSL cbuffer 字段 / C++ `CullParams` 结构 / `CreateBuffer` 尺寸（保持 32B）/ memcpy 大小。

## 五、CPU 侧

| 位置 | 改动 |
|:--|:--|
| `CullingPassContext` | 由"单份 + viewCount/batchCount"改为**每视口一份**：`viewCtx[viewIndex]`（含 drawCommandsUAVAddr/Res、compactAddr/Res、batchCount、cullDataCount、viewBit） |
| `CullingLayer::Upload` | 增加 `viewIndex`（或按视口分别 Upload）；不再钳制 `gViewCount` 到 `kMaxCullingViews` |
| `CullingLayer::DispatchCulling` | 增加 `viewIndex`：写 `CullParams.viewIndex` 后 dispatch 三阶段 |
| `EditorRenderCullingSystem` | 主视口 dispatch（view 0）+ 逐光源 dispatch（view 1..N），各自绑定自己的资源集 |
| 消费端 | 主视口 `ExecuteIndirect` 用自己的命令缓冲（`FirstElement=0`）；阴影 pass 用阴影视口的命令缓冲与紧凑列表（同样 `FirstElement=0`） |

## 六、不变量与校验（编码期强制）

1. 视口 v 的 dispatch 必须**先于**其消费端录制（同帧顺序：Dispatch 相位 → 消费相位）；
2. 每视口的 `NumElements` 必须**等于**该视口段的元素数（`drawCommandsCount` / `instanceCount`），
   且 `FirstElement` 由段地址 − 资源基址算出后**从 NumElements 中扣除**（`#345` 教训）；
3. 视口索引**单一来源**：`viewBit = 1u << key`（`SpatialHashGrid`），`viewIndex = firstbitlow(viewBit)`；
   消费端不得自行推断；
4. 未活跃视口不分配、不 dispatch、不消费（日志打出"跳过原因"）。

## 七、分阶段迁移（每阶段可独立验证）

| 阶段 | 内容 | 验收 |
|:--|:--|:--|
| **M1** | 加每视口条目与 `CullingPassContext[v]`；`Upload/DispatchCulling` 带 `viewIndex`；CS 支持"单视口模式"（开关 `kPerViewDispatch`） | 单视口模式与现状输出**逐字节一致**（回读 `visible/sumCounts/cmds` 对比） |

> **M1 实施状态（2026-12-02）**：A/B/C 已完成，D 的编译级验证已通过，**运行级"逐字节一致"验收待人工编译后回读对比**。
>
> | 子项 | 内容 |
> |:--|:--|
> | M1-A | 新增 `Engine/Renderer/ViewLayer/ViewRegistry.h`（header-only，148 行）：`ViewRole` / `ViewDesc`(role,key,hzbChainId,hzbSlice,depthSourceId,lightIndex,active) / `ViewResources`(cmdAddr,compactAddr,batchCount,instanceCount,viewBit,ringSegment) + 登记表 + `RegisterView/UnregisterView/SetActive/GetViewBit/ActiveViewCount/SetResources/GetResources/Clear`；`kMaxViews = 1+8` 与 `kMaxCachedFrustums` 对齐 |
> | M1-B | `CullParams` 增 `viewIndex`（复用原 `CullParamsPad0[2]` 前 4B，**仍 32B**）；三个 CS 的 cbuffer 同步改 `gCullingViewIndex`（同偏移 24-27）；四端一致（结构 / 三 CS / 缓冲尺寸 32B / memcpy `sizeof`） |
> | M1-C | `CullingPassContext` 增 `viewIndex`（默认 `0xFFFFFFFF`）与 `viewBit`；`CullingLayer::SetCullingViewIndex()` + `m_pendingViewIndex`，`Upload` 写 `effectiveParams.viewIndex` |
> | M1-D | `fxc /T cs_5_1`：三阶段 CS **全部通过**；32B 布局核算 `8 + 6×4 = 32` ✔ |
>
> **行为不变保证**：`viewIndex` 默认 `0xFFFFFFFF`（全部视口），CS 侧尚未消费该值 → 输出与改造前逐字节一致；
> M2 起才由 `ViewRegistry` 每视口设具体值并切到独立缓冲。

> **M2 第一步实施状态（2026-12-02）**：`ViewRegistry` 已接线，**仅登记、不改数据流**——
> `EditorOctreeCullingSystem` 在 `SetFrustum(0, …)` 后登记 **Main 视口**（key=0，含 `hzbSlice`/`depthSourceId`），
> 在 `SetFrustum(1, lightFrustum)` 后登记 **Shadow 视口**（key=1，`lightIndex=0`，`hzbSlice=0xFFFFFFFF` 表示阴影无视口 HZB），
> `ClearFrustum(1)` 时配对 `UnregisterView(1)`。剔除三阶段仍由 `CullingLayer` 走原路径（三条调用未改）。
> 下一步 M2 主体：每视口帧资源条目 `DrawCommandsUAV_V{v}`/`CompactInstanceData_V{v}` + `ViewRegistry::SetResources` 填充 + 阴影改消费自己的资源集。

> **M2 增量（2026-12-02，资源登记已落地）**：`EditorRenderCullingSystem` 在 `DispatchCulling` 之后，
> 用 `CullingLayer::CurrentCtx()` 把**每视口实际地址/容量**算出来写进登记表——
> view0（主视口）= 基址；view1（阴影视口）= 基址 + `batchCount×56B` / `cullDataCount×160B`；
> `SetResources` 同时回填 `batchCount`/`instanceCount`（守卫 `ctx.viewCount > 1`）。
> **绘制路径未变**（仍共享段），登记表此后可作为诊断与 M2 主体（阴影改消费自己的资源）的查询入口。
| **M2** | 阴影消费自己的命令缓冲/紧凑列表（不再算 `viewCmdOff`/`compactViewAddr` 偏移） | 阴影形状与直绘模式一致；不再出现跨视口越界 |
| **M3** | 删除共享段代码：`kMaxCullingViews`、`v*B`/`v*N` 索引、`BeginFrame` 拷贝循环、`kShadowUseIndirectDraw` 的段消费分支 | `kMaxCullingViews` 从代码与文档中消失 |

## 八、风险与对策

| 风险 | 对策 |
|:--|:--|
| 描述符/分条目数量 ×V | 上限 `kMaxViewResources` 显式声明；超限一次性 Error 并跳过该视口（不静默） |
| `frame_resource.json` 条目遗漏 | `FrameResourceManager` 的 `WarnMissingNameOnce` 已有"打印已注册条目清单"；M1 阶段先用日志确认条目齐备 |
| 每视口多一次 dispatch | 视口数 ≤ 3（主视口 + 1~2 光源）时开销可忽略；用 `[LoopHealth]/[FrameHealth]` 的 `Dispatch` 相位耗时确认 |
| 视口索引错配 | 只允许 `viewBit → viewIndex` 唯一映射；断言 `1u << viewIndex == viewBit` |
| 历史三个坑复发 | 新结构下 **无共用段**，`NumElements` 按单视口申请，`FirstElement` 仅来自段地址 → 结构性消除 |

## 九、日志与验收

- 每视口一条（节流 120 帧）：
  `[ViewRes] view={} bit={} cmds={} inst={} cmdBuf=0x{:X} compactBuf=0x{:X} seg={} `
- 验收标准：
  1. 主视口与阴影各自命令流地址**互不相同**（日志可见）；
  2. 长跑 10 分钟无 `0x887A0005` / 无 `#345` / 无越界日志；
  3. 阴影形状与直绘模式一致，且 `[ShadowPass][Diag]` 不再输出 `viewCmdOff`（改为视口自己的基址）。

---

## 十、M2 阻塞点与前置关系（2026-12-02 实测）

### 10.1 已完成（可编译、行为不变）

| 层 | 内容 | 验证 |
|:--|:--|:--|
| CS 阶段一/二/三 | 新增**每视口模式**分支：`gCullingViewIndex != 0xFFFFFFFF` 时，阶段一只统计含本视口位的实例并写 `gGroupCounts[cmd]`；阶段二只对 `[cmd]` 前缀和；阶段三只处理含本位条目并写 `[slot]`、`startInst = offsets[cmd]` | `fxc /T cs_5_1` 三个 CS **全部通过**；旧共享段路径完整保留 |
| `CullingLayer` | `SetCullingViewIndex()` → 写入 `CullParams.viewIndex` 与上下文 `viewIndex/viewBit` | 默认 `0xFFFFFFFF` = 旧行为 |
| `ViewRegistry` | 视口登记（Main/Shadow）+ 每视口资源描述登记（当前从共享段基址算出） | 仅登记，不改绘制 |

### 10.2 阻塞点：**光源视口的剔除 dispatch 入口已不存在**

每视口独立缓冲要真正生效，必须满足：**每个视口各有一次 dispatch**。
但当前 `CullingLayer` 只暴露：

```cpp
void DispatchCulling(Renderer::CommandList &cmd, D3D12_GPU_DESCRIPTOR_HANDLE hzbSRV = {},
                     ID3D12Resource *hzbRes = nullptr);
```

- 没有 `cullTask`（0=主视口 / 1=光源视口）；
- 没有光源 6 平面与 `lightIndex` 注入；
- `CullingRenderer.cpp` 里也没有任何 `gCullTask` 的写入点（CS 侧分支还在，但无人设置）。

历史上那段逐光源 dispatch 调用（11 个实参的 `DispatchCulling(cmd, lightPlanes, {}, {}, nullptr, viewProj, …)`）在
2026-08-18「无桶流程重构」时随整块注释一起停用，**API 本身就退化了**（`editor` 侧那段如今位于注释块内）。

当前"阴影视口输出"是靠**单次 dispatch 的掩码循环**产生的（阶段一循环 `gViewFrustums[1]` 并置位 viewBit=2），
因此它的数据天生落在**共享缓冲的 view1 区段**——这正是要放弃的形态。

### 10.3 前置工作（必须先做，才能启用独立缓冲）

1. **复活光源视口 dispatch**：`CullingLayer` 增回 `SetCullTask`/`SetLightPlanes`/`SetLightIndex`（或 `DispatchCulling` 重载）；
   `CullingRenderer::DispatchInstanceCulling` 把 `gCullTask`/`gLightIndex`/`gPlanes` 写进 CB；CS 的 `gCullTask==1` 分支恢复消费；
2. **每视口帧资源条目**：`frame_resource.json` 增 `DrawCommandsUAV_V{0,1}` / `CompactInstanceData_V{0,1}`（容量 = 单视口用量），
   builder 按活跃视口逐个 `Allocate` 并 `ViewRegistry::SetResources(v, …)`；
3. **逐视口 dispatch**：编辑器在 `Dispatch` 相位对每个活跃视口各调一次（主视口用 0 号锥 + view0 资源；阴影视口用光源锥 + view1 资源）；
4. **消费端切换**：阴影 pass 直接用 `ViewRegistry::GetResources(1)` 的 `cmdAddr/compactAddr`，删掉 `viewCmdOff`/`compactViewAddr` 手算偏移。

### 10.4 顺序建议

`10.3-1` 是**唯一硬前置**：没有它，`10.3-2/3/4` 做完也没有数据来源。
建议按 1 → 2 → 3 → 4 推进，每步都用 `[CullingLayer][Diag] readback`（`visible/sumCounts/cmds`）做逐字节对照。

---

## 十一、订正（2026-12-02 当日）：§10.2 的"cullTask 是硬前置"结论**有误**

> 状态标记：**§10.2 / §10.3-1 作废**（保留原文仅作历史）。实测代码后确认前提不成立。

### 11.1 事实：`CSMain` 根本不读 `gCullTask`

`Shaders/InstanceCulling.cs.hlsl` 的 `CSMain` 只做一件事——**遍历 `gViewFrustums[v]`**：

```hlsl
for (uint v = 0; v < gViewCount; ++v) {
    ViewFrustumData viewData = gViewFrustums[v];
    if ((viewData.viewBit != 1u) && !inst.castsShadow) continue;   // 非主视口只收投影体
    bool visible = FrustumCullSphere(center, radius, viewData.planes);
    if (visible && viewData.hzbIndex != 0xFFFFFFFF) visible = !HZBOcclusionTest(inst, viewData);
    if (visible) aggregatedMask |= viewData.viewBit;
}
```

- 并没有 `if (gCullTask == 0/1/2)` 的分支（注释仍写着，代码已无）；
- **"阴影视口"就是多视口循环里的 `gViewFrustums[1]`**（`viewBit=2`、`hzbIndex=0xFFFFFFFF`），
  光源视锥由 `EditorOctreeCullingSystem` 用 `SetFrustum(1, lightFrustum)` 注册；
- 因此**不需要复活 `cullTask`**也能得到阴影视口的剔除结果（这也是当前 view1 段数据来源）。

### 11.2 真正的 M2 剩余工作（修正版）

| # | 工作 | 说明 |
|:--|:--|:--|
| 1 | **每视口帧资源条目** | `frame_resource.json` 增 `DrawCommandsUAV_V{0,1}` / `CompactInstanceData_V{0,1}`（容量 = 单视口用量） |
| 2 | **逐视口 dispatch** | 对每个活跃视口：`SetCullingViewIndex(v)` + 绑定该视口的命令/紧凑地址 + `Upload` + `DispatchCulling`；CS 已支持（`gCullingViewIndex != 0xFFFFFFFF` 分支写 `[cmd]`/`[slot]`） |
| 3 | **每视口模板拷贝** | `CullingRenderer::BeginFrame` 现在把单视口模板拷进"同一资源的多段"；改为**每视口各自拷贝到自己的资源**（或把拷贝移到 `Upload` 前后按视口做） |
| 4 | **消费端切换** | 阴影 pass 直接用 `ViewRegistry::GetResources(1)` 的 `cmdAddr/compactAddr`，删掉 `viewCmdOff`/`compactViewAddr` 手算偏移 |

### 11.3 为什么"逐视口 dispatch"能省掉 cullTask

`gCullingViewIndex` 生效后：阶段一只统计**含本视口位**的实例（掩码仍由循环全视口算出，无额外成本）、
阶段二只对 `[cmd]` 前缀和、阶段三只处理含本位条目并写 `[slot]` —— 输出天然落在**该视口自己的缓冲**里，
不需要 `cullTask` 区分任务，也不需要 `v*B`/`v*N` 分段。

---

## 十二、M2 实施状态（2026-12-02）：四块全部落地，由 `kPerViewResources` 一处开关控制

### 12.1 已完成

| 子项 | 位置 | 内容 |
|:--|:--|:--|
| **M2-1** 每视口条目 | `Editor/Config/frame_resource.json` | 新增 `DrawCommandsUAV_V0/V1`（各 16MB）、`CompactInstanceData_V0/V1`（各 8MB），对齐/状态/上限与原条目一致 |
| **M2-2** 按视口分配 + 登记 | `EditorRenderBuilderSystems.cpp` | `if constexpr (kPerViewResources)`：按 `ActiveViewCount()` 逐个 `Allocate` 并 `ViewRegistry::SetResources(v, …)`（batchCount/instanceCount 一并填） |
| **M2-3** 逐视口 dispatch + 每视口模板拷贝 | `EditorRenderCullingSystem.cpp`、`CullingRenderer.cpp` | 每视口 `SetCullingViewIndex(v)` + 绑定该视口的命令/紧凑地址 + `Upload` + `DispatchCulling`（仅主视口带 HZB），末尾复位 `0xFFFFFFFF`；`BeginFrame` 的模板拷贝按模式取 **1 段**（每视口）或 `kMaxCullingViews` 段（共享） |
| **M2-4** 消费端切换 | `EditorRenderCullingSystem.cpp`（阴影诊断系统） | 每视口模式用 `FrameResourceManager::GetBufferResource("DrawCommandsUAV_V1")` + `ViewRegistry(1).compactAddr`、段偏移归零；共享模式仍手算 `viewCmdOff/compactViewAddr`；守卫改为模式感知 |

### 12.2 全仓唯一开关

```cpp
// Engine/Renderer/ViewLayer/ViewRegistry.h
inline constexpr bool kPerViewResources = false;   // ← 置 true 即切到每视口独立资源
```

默认 **false**，因此当前编译产物行为与改造前一致（共享段）。

### 12.3 启用清单（按序检查）

1. `frame_resource.json` 含四个 `_V{0,1}` 条目 —— Editor 已有；Game 端启用时需同样添加；
2. `ViewRegistry` 已登记 Main/Shadow 视口及其资源（`ActiveViewCount() > 0`）；
3. 切换后 `[ShadowDirectDiag] 间接模式(独立视口资源)：ExecuteIndirect cmds=… segOff=… viewCmdOff=0`；
4. 长跑验证：无 `0x887A0005`、无越界/未对齐日志、阴影形状与共享段模式一致。

### 12.4 内存与回退

- **过渡期内存 +48MB**（四个新条目 16+16+8+8），因为共享段路径仍按满容量保留；
  删除共享段（`kMaxCullingViews`、`v*B`/`v*N` 索引、`BeginFrame` 多段拷贝）后可回落；
- 回退：把 `kPerViewResources` 置回 `false` 即回到共享段（新增条目不影响运行，只占显存）。

---

## 十三、每视口资源实例化清单（对齐大型引擎）+ 描述符槽修复（2026-12-02）

### 13.1 大型引擎怎么做

| 引擎 | 多视口做法 |
|:--|:--|
| UE | 每个视口一套 `FViewInfo` + 自己的 `FMeshDrawCommand` 数组；绘制命令按视口分别生成，**不共享同一缓冲的偏移段** |
| Unity SRP | 每个相机一份 `CommandBuffer`（`context.ExecuteCommandBuffer`），资源/RT 也按相机持有 |

共同点：**per-view 资源配 per-view 描述符、per-view 上下文**。三类管理器（帧资源、描述符、剔除上下文）
在设计之初都是"单视口"假设，现在必须逐项实例化。

### 13.2 清单（本工程）

| 资源 | 归属 | 处理 |
|:--|:--|:--|
| `DrawCommandsUAV_V{v}` / `CompactInstanceData_V{v}` | **每视口** | ✅ 已独立（M2-1/2） |
| `drawCommandsUAV` / `compactInstanceData` **描述符槽** | **每视口** | ✅ **本轮修复**：单值 → `[kMaxCullingViews]` 数组，`SetViewSlotIndex()` 切换 |
| `CullingPassContext` | **每视口（理想）** | ⏭ 暂由 `OverrideContextOutput()` 在逐视口循环后把上下文指回 view0 替代；等出现"同帧需同时读两个视口输出"的消费者时再改数组 |
| `CullData` / `CullSegTable` / `BatchSegTable` / `ViewFrustumData[]` | 共享输入 | 保持单份（各视口同源） |
| `GroupCounts/Offsets/Atomic` / `VisibleList` / `VisibleCount` | 共享 scratch | 保持单份（地址每帧不变，**重建描述符是幂等的**，无覆盖风险）；逐视口使用时前后清零 |
| 命令模板（upload `DrawCommands`） | 共享 | 每视口各拷一次到自己的缓冲 |

### 13.3 本轮修复的根因（"首帧正常、之后空白"）

**描述符是 CPU 立即写入、GPU 执行时才读取。**
逐视口循环是 `Upload(v0)→Dispatch(v0)→Upload(v1)→Dispatch(v1)`，而 `UploadSRVs` 原先只写**同一个** UAV 槽：
提交前槽里已是 `_V1` 的地址 → GPU 执行 view0 的三个 dispatch 时读到的也是 `_V1`。
结果两个视口都往 `_V1` 写，`_V0` 只剩模板（`instanceCount` 从未回填）→ 主视口读到 0 → 空白；
首帧"正确"是因为模板/上一轮残留值恰好可用。

### 13.4 验证要点（重编后）

1. RenderDoc 每个 dispatch 的 UAV 表：view0 三连应绑 `DrawCommandsUAV_V0`/`CompactInstanceData_V0`，view1 三连绑 `_V1`；
2. `[CullingLayer][Diag] readback` 的 `visible/sumCounts` 两个视口都应非 0；
3. `[ShadowDirectDiag] 间接模式(独立视口资源)` 正常打印，且材质与共享段模式一致。

### 13.5 每视口上下文已落地（2026-12-02 补充，替代 §13.2 里"⏭ 暂由 OverrideContextOutput 替代"）

| 项 | 实现 |
|:--|:--|
| 快照存储 | `CullingLayer::m_viewCtx`（`std::array<CullingPassContext, kMaxCullingViews>`）；`Upload` 末尾按 `m_pendingViewIndex` 写入对应槽位 |
| 查询 | `GetContext(viewIndex)` —— 消费端按视口取，不再依赖"最后一次 Upload 的 ctx" |
| 复位 | `SetCurrentContextToView(0)`: 逐视口循环结束后把 `m_currentCtx` 指回主视口快照（替代原先手工改 3 个字段的 `OverrideContextOutput`，该方法保留备用） |
| 共享段模式 | 只写 0 号快照 → 行为与改造前一致 |

至此"per-view 资源 + per-view 描述符 + per-view 上下文"三件齐备，对应 §13.2 清单中所有"每视口"项。

**仍然保持共享的（有意）**：`CullData`/`CullSegTable`/`BatchSegTable`/`ViewFrustumData[]`（输入同源）、
`GroupCounts`/`GroupOffsets`/`GroupAtomic`/`VisibleList`/`VisibleCount`（scratch，地址每帧不变、重建幂等、逐视口前后清零）。

---

## 十四、2026-12-02 卡死根因与修复（每视口缓冲被消费但未写入）

### 14.1 日志证据

最新运行（21:58:45）尾部：

```
[CullingLayer][Diag] readback: view=0 bit=0x1 visible=36 sumCounts=36 cmds=11   ← 只有 view0
[CullingRenderer][Diag] BeginFrame: 已绑定 CBV_SRV_UAV 堆 tag=1                ← 每帧仅 1 次
[FrameSync][Diag] BeginFrame 等待 … waited=65.24ms                            ← 随后卡死
```

- **只有 `view=0` 的回读**、`BeginFrame` 每帧只出现一次 → **逐视口循环只执行了 view0**；
- 无 D3D12 报错、无 `Editor shutdown` → 不是断言/异常，而是 **GPU 卡死**（等待不再返回）。

### 14.2 机制

1. Builder 侧按 `ActiveViewCount()` 分配每视口缓冲（时序上可能只有 1）→ `DrawCommandsUAV_V1` 缺失或未登记；
2. 调度循环对"资源为 0"的视口**静默 `continue`** → view1 从未 dispatch；
3. 但阴影消费端仍用 `ViewRegistry(1)` 里**上一帧残留的非零地址**去 `ExecuteIndirect(maxCount=11)`；
4. `_V1` 里只有**模板拷贝**（`instanceCount` 等参数从未回填）→ GPU 按模板里的垃圾参数持续取 VB/IB → **卡死**。

### 14.3 修复（三处，最小改动）

| # | 位置 | 改动 |
|:--|:--|:--|
| 1 | `EditorRenderBuilderSystems` | 分配循环由 `ActiveViewCount()` 改为 **`kMaxCullingViews`（全量）**：两个视口的缓冲每帧都存在；同时 `ViewRegistry::ResetFrameWritten()` 清本帧写入标记 |
| 2 | `EditorRenderCullingSystem`（调度循环） | 资源缺失**不再静默跳过**：打一次性 Error 日志（含 `v`/`cmd`/`compact` 地址）；每次 dispatch 成功后 `MarkFrameWritten(v)` |
| 3 | `EditorRenderCullingSystem`（阴影消费端） | `ExecuteIndirect` 前置条件加入 **`WasFrameWritten(1)`**：本帧没写过就**不绘制**（宁可少画一帧阴影，也不读未写入缓冲） |

`ViewRegistry` 新增：`ResetFrameWritten()` / `MarkFrameWritten(v)` / `WasFrameWritten(v)` + `m_writtenThisFrame[]`。

### 14.4 回退路径

把 `ViewRegistry.h` 的 `kPerViewResources` 置回 **false** 即回到共享段模式（全部改动都在该开关的 `if constexpr` 分支或共享模式不生效的守卫内）；
`_V0/_V1` 配置条目可保留（只占显存），也可删除以省 48MB。

### 14.5 下次验证顺序

1. 日志中应出现**两条**回读（`view=0 bit=0x1`、`view=1 bit=0x2`），且每帧 `BeginFrame: 已绑定…` 出现两次；
2. 若出现 `[CullingLayer] 视口 N 资源缺失` → 说明分配/登记仍有缺口（此时阴影会自动不画，不会再卡死）；
3. 无卡死、无 `0x887A0005` 后，再看 RenderDoc：view0 三连绑 `_V0`、view1 三连绑 `_V1`。

---

## 十五、分阶段路线（2026-12-02 用户定案）与阶段 A 实现

### 15.1 路线

| 阶段 | 目标 | 关键开关 |
|:--|:--|:--|
| **A（当前）** | **单视口可用**：关闭阴影视口、共享段不再参与；确认基础渲染正确 | `kPerViewResources = true` + `kShadowViewEnabled = false` |
| **B** | 多视口（**非采样**）：启用阴影视口，两个视口各自独立缓冲并行产出 | `kShadowViewEnabled = true` |
| **C** | 阴影图可用：阴影 pass 消费 `_V1`，画面有阴影且与直绘模式一致 | 同上 + 阴影 PSO/采样校验 |

### 15.2 阶段 A 已做的三件事

| # | 内容 |
|:--|:--|
| 1 | **修 HZB 误用**（RenderDoc 观察：第二阶段用了主视口 HZB）：<br>① 阶段一 CS 每视口 dispatch **只评估本视锥**（`selfView = gViewFrustums[gCullingViewIndex]`，遮挡测试用 `selfView.hzbIndex`）→ 阴影视口不再碰主视口 HZB；<br>② `SpatialHashGrid::SetFrustum/UpdateFrustum` 对 `key >= 1` **强制 `hzbIndex=0xFFFFFFFF`、`hzbMipCount=0`**（CPU 侧兜底，防调用方传入默认 0） |
| 2 | **关闭阴影视口**：共享头新增 `kShadowViewEnabled = false`；注册处 `SetActive(1, kShadowViewEnabled)`；`params.gViewCount = max(1, ActiveViewCount())`（不再强制 2）。<br>关闭后：调度循环只跑 view0；阴影 pass 因 `WasFrameWritten(1)=false` **自动不绘制**，绝不读未写入的 `_V1` |
| 3 | **共享段不参与**：`kPerViewResources=true` 下 —— 逐视口循环后 `SetCurrentContextToView(0)` 让 opaque/billboard/water（共 6 处 `CurrentCtx()` 读点）读到 view0 快照；`viewCmdOff` 仅存于阴影消费端的模式分支（per-view 模式恒 0）；`CullingRenderer::BeginFrame` 模板只拷 1 段 |

### 15.3 阶段 A 验收（下一轮日志）

1. 回读只有一条 `view=0 bit=0x1 visible=N sumCounts=N cmds=11`，`N > 0`；
2. 每帧 `CullingRenderer::BeginFrame` 只出现 **1 次**（单视口 dispatch）；
3. **无卡死、无 `0x887A0005`**、无 `[CullingLayer] 视口 N 资源缺失`；
4. 画面：主视口内容与共享段模式一致（材质正确），阴影缺失属预期（阶段 B 才恢复）。

### 15.4 进入阶段 B 的前置

- 阶段 A 四项全绿；
- `kShadowViewEnabled = true` 后确认：回读出现两条（view=0/view=1）、`BeginFrame` 每帧两次、`_V0/_V1` 地址不同且各自 `WasFrameWritten` 为真；
- 然后再看阴影图（阶段 C）：`ShadowSampling.hlsl` 的切片/比较与反向 Z 仍需按最终口径核对。

---

## 十六、2026-12-02 清理：共享段 + 旧阴影采样（本阶段只验多视口 GPU 剔除）

### 16.1 共享段清理（已完成，六项终检全 0）

| 项 | 结果 |
|:--|:--|
| `kPerViewResources` 开关 | **删除**（每视口独立资源成为唯一路径） |
| CS 旧分段索引（`v*B` / `vIdx*viewStride`） | **删除**（阶段一/二/三均只剩 `[cmd]`/`[slot]`；三个 CS `fxc` 通过） |
| 多段模板拷贝 | `CullingRenderer::BeginFrame` 固定 `copyViews = 1` |
| 共享配置条目 | `DrawCommandsUAV` / `CompactInstanceData` 从 `frame_resource.json` 删除（剩 11 条 = 4 个每视口条目 + 原有 7 项） |
| builder 共享分配/注入 | 删除（`uavAddr`/`compactSegAddr` 不再分配与注入） |
| `Upload` 共享名回退 | 删除（资源必须与地址同源 = 该视口自己的 `_V{v}`） |

### 16.2 旧阴影采样清理（已完成）

| 位置 | 改动 |
|:--|:--|
| `Shaders/lighting.hlsl` | 删除 `#include "ShadowSampling.hlsl"`、`gShadowSampler` 声明、3 处 `lightContrib *= SampleShadow(...)`（`ps_5_1` 编译通过） |
| `Shaders/Terrain.hlsl` | 删除 include、采样器声明、`light.Type==0 && ShadowMapIndex>=0 && gReceiveShadow` 的采样块（`ps_5_1` 编译通过） |
| `Shaders/Common_PBR.hlsl` | 删除 `gShadowSampler` 声明 |
| `LightingRenderer.cpp` | **不再绑定** slot 10（`gShadowParams`）/ slot 11（`gShadowMaps`）描述符表；根参数保留（槽号 10/11 留空）以免 slot 12（主相机深度）重编号 |
| `SetHasShadow` 驱动 | 两处调用点（剔除系统 / 光照 pass）**一律 `false`** → `gHasShadow > 0.5` 门控恒假，采样路径整体不生效 |

> `ShadowSampling.hlsl` 文件本身保留（无引用），恢复阴影时直接接回 include 与两处绑定即可。

### 16.3 多视口启用（阶段 B，代码侧已就绪）

`ViewRegistry.h`：`kShadowViewEnabled = true` → 阴影视口 `SetActive(1, true)`，调度循环按 `ActiveViewCount()` 迭代，
每个视口各一次 dispatch（各自 `_V0`/`_V1` + 独立描述符槽 + `WasFrameWritten` 标记）。

**运行时验收（下一份日志/RenderDoc，只看"命令与参数正常"）**：

1. `[CullingLayer][Diag] readback` 出现 **两条**：`view=0 bit=0x1 …`、`view=1 bit=0x2 …`，两者 `visible/sumCounts` 均应 > 0；
2. 每帧 `CullingRenderer::BeginFrame: 已绑定…` 出现 **两次**；
3. `[ShadowDirectDiag] 间接模式(独立视口资源)：ExecuteIndirect cmds=11 segOff=… viewCmdOff=0 compact=0x…` 正常打印；
4. RenderDoc 中 view0 三连绑 `_V0`、view1 三连绑 `_V1`；`ExecuteIndirect` 的 `instanceCount/startInst` 非 0 且与紧凑列表一致；
5. **不要求**阴影图内容正确、不要求画面有阴影（采样已关闭）；也不得出现卡死/`0x887A0005`/`[CullingLayer] 视口 N 资源缺失`。

---

## 十七、2026-12-02 CullParams 未更新（RenderDoc 实测）与每视口参数

### 17.1 现象（RenderDoc）

两次 dispatch（view0 / view1）的 CullParams **完全相同**：`gCullingViewIndex`（偏移 24）**恒为 1**，
其余输入参数也不变化；同时画面出现"平面丢失"，第二次 dispatch 参数错误。

### 17.2 根因：与描述符槽同类的"提交前写、执行时读"陷阱

```
CreateCullParamsBuffer()  → 单份 UPLOAD 缓冲（sizeof(CullParams)）
UploadCullParams(params)  → Map → memcpy(mapped + 0) → Unmap → 返回基址
```

一帧内 `Upload` 被调用 **V 次**（逐视口），每次都写**同一块内存**。
但 UPLOAD 堆的内容是 GPU **执行时**才读取的，而两次 dispatch 都在**提交前**录制完毕
→ 提交后 GPU 读到的都是**最后一次**写入的值 → 两次 dispatch 的 `gCullingViewIndex` 都是 1。

同一类陷阱已在本轮出现过两次：**描述符槽**（后写覆盖前写 → 首帧后空白）、
**CullParams**（后写覆盖前写 → viewIndex 恒 1）。

### 17.3 修复：每视口一份 CullParams

| 项 | 改动 |
|:--|:--|
| 常量 | `CullingResourceManager::kCullParamsStride = 256`（CBV 要求 256B 对齐） |
| 容量 | `CreateCullParamsBuffer()` 分配 `kCullParamsStride × kMaxCullingViews` |
| 写入 | `UploadCullParams()` 写到 `mapped + m_viewSlotIndex * kCullParamsStride`，返回 `基址 + 偏移` |
| 绑定 | 三处 `SetComputeRootConstantBufferView(0, ctx.cullParamsAddr)` 各自录制本视口地址（root CBV 地址在**录制时**固化进命令列表，因此这里正确） |

`m_viewSlotIndex` 由 `SetCullingViewIndex(v)` → `SetViewSlotIndex(v)` 切换，与描述符槽同步。

### 17.4 通用规则（写进规范）

> **凡是 CPU 写、GPU 执行时读的 GPU 可见内存**（UPLOAD 堆 CBV/常量、UAV 描述符、根常量落点），
> 只要一帧内会被**多个 dispatch/draw 消费**，就必须按"消费单元"分配**各自独立的一份**；
> 靠"用完再写下一份"在单命令列表单次提交下永远无效。

### 17.5 重编后验收

1. RenderDoc 两次 dispatch 的 CullParams：`gCullingViewIndex` 分别为 **0 / 1**，
   `gViewCount`、`instanceCount` 等输入字段按视口各自独立；
2. 平铺/平面（fullscreen quad 类）不再丢失；
3. `[CullingLayer][Diag] readback` 出现 `view=0` 与 `view=1` 两条且 `visible > 0`。

---

## 十八、2026-12-02 PSO 导出实测：描述符槽跨系统别名（HZB 绑错）

### 18.1 导出证据（`frame316`，EID 65 = view0、EID 114 = view1）

| EID | `t1: gHzbArray` 绑定 | 视图类型 | Mips |
|:--|:--|:--|:--|
| 65（主视口） | `Hzb_Farthest_id1_980x546` | **Image (SRV)** | 10 ✅ |
| 114（光源视口） | 同一资源 | **RW Image (UAV)** | 1 ❌ |

两份 CullParams CSV **完全相同**（`viewIndex` 均为 1），即两次 dispatch 读到的参数一致。

### 18.2 结论：不是"参数没写"，而是**描述符槽跨系统别名 + 绑定缺失**

1. `CullingRenderer` 只在 `ctx.hzbSRV.ptr != 0` 时绑根表 2；**view1 传空句柄 → 不重绑**，
   该根表沿用的堆槽内容在两次 dispatch 之间被别的系统写成了 **UAV**（RW Image, 1 mip = HZB 建链的 mip0 UAV）
   → GPU 执行 view1 时 `gHzbArray` 是 UAV 视图，采样/读取语义全错；
2. 剔除路径的 5 个 SRV 槽（`cullData/cullSeg/batchSeg/viewFrustums/hzb`）是**整堆共用**的单份槽位，
   与其他系统（HZB 建链、SSR、诊断）在同一 `Buffer/Texture` 分区里**没有隔离**，随时可能被覆写；
3. CullParams 两份 CSV 相同 → 说明两次 dispatch 的 CBV 内容一致（要么桩在旧构建，要么绑定仍指向同一偏移），
   与槽位别名同源：**输入没有"每视口 + 独占"两份**。

### 18.3 隔离清单（"所有 dispatch 输入必须 per-view 独立且隔离"）

| 输入 | 要求 | 现状 |
|:--|:--|:--|
| CullParams（b0 CBV） | 每视口 256B 独立段 + 各自地址 | 已改（需重编验证） |
| gCullData（t0） | 每视口独占槽位 | 共用单槽 ❌ |
| gHzbArray（t1） | 每视口独占槽位；**无视口必须写 null/dummy**，不能"沿用上次绑定" | 共用单槽 + 缺绑 ❌ |
| gCullSegmentTable / gBatchSegTable（t2/t3） | 每视口独占槽位 | 共用单槽 ❌ |
| gViewFrustums（t4） | 每视口独占槽位（内容可同源但槽位隔离） | 共用单槽 ❌ |
| gDrawCommandsUAV / gCompactInstanceListUAV | 每视口独占槽位 | ✅ 已改 |
| 持久 scratch（groupCounts/Offsets/Atomic/visible*） | 可共用（地址不变、重建幂等） | ✅ |

### 18.4 修复计划（下一步实施）

1. `CullingResourceManager`：5 个 SRV 槽位改为 `[kMaxCullingViews]` 数组（与两个 UAV 槽同方式），
   分配/释放/`UploadSRVs`/`Get*SRV()` 全部按 `m_viewSlotIndex` 选槽；
2. 无视口 HZB 时：往**该视口自己的 hzb 槽**写一个 **null SRV**（`CreateShaderResourceView(nullptr)` 或 1×1 dummy），
   并在 `CullingRenderer` 里**无条件**绑根表 2（永远绑本视口槽，不再依赖"传空即沿用"）；
3. 全部完成后重编，用同一导出脚本复验：两次 dispatch 的 `gHzbArray` 必须是 Image(SRV)、mips 正确，
   且两份 CullParams CSV 的 `viewIndex` 分别为 0 / 1。

> 通用教训：**"传空句柄就不重绑"在 GPU 侧等于"沿用上一位写入者"** —— 多消费方共享堆时必然读到别人的描述符。
> 正确做法是"每消费方独占槽位 + 每消费方自己写（含 null）"。

### 18.5 第一刀已实施：HZB 缺失时显式绑 null SRV（2026-12-02）

| 项 | 实现 |
|:--|:--|
| 槽位 | `CullingResourceManager::m_nullSrvSlot`（与其它 SRV 同分区分配，`UINT32_MAX` 作空值） |
| 创建 | 初始化时 `CreateShaderResourceView(nullptr, &nullDesc, cpuH)` 写入该槽（`R32_FLOAT / Texture2D / 1 mip` 的 null view） |
| 释放 | `Shutdown` 路径一并 `Free` |
| 取用 | `GetNullSRV()`；`CullingLayer::DispatchCulling` 里 `ctx.hzbSRV = (hzbSRV.ptr != 0) ? hzbSRV : GetNullSRV()` |
| 效果 | `CullingRenderer` 的 `if (ctx.hzbSRV.ptr != 0)` **恒真** → 每次 dispatch 都会**显式绑定**本视口的 t1，不再"沿用上一位写入者的描述符" |

> 这条同时解释了 PSO 导出里 view1 的 `t1` 为什么是 `RW Image/UAV`：**没绑定就不会重置**。

### 18.6 剩余待办：另外 4 个 SRV 槽的每视口隔离

`m_cullDataSrvSlot / m_cullSegSrvSlot / m_batchSegSrvSlot / m_viewFrustumsSrvSlot` 仍是**单份**。
它们的内容每视口相同（同源输入），所以不是当前的错因；但按"全部输入独立且隔离"的要求，
下一步应与两个 UAV 槽同样改为 `[kMaxCullingViews]` 数组：

1. 头文件 4 个成员 → `std::array<uint32_t, kMaxCullingViews>`（构造填 `UINT32_MAX`）；
2. 分配/释放 → 按视口循环；
3. `UploadSRVs` 的 4 处 `buildBufferDescriptor(..., slot)` → `slots[m_viewSlotIndex]`；
4. `GetCullDataSRV/GetCullSegTableSRV/GetBatchSegTableSRV/GetViewFrustumsSRV` → 按 `m_viewSlotIndex` 返回。

改完后每个视口的 5 个输入槽 + 2 个输出槽 = **7 个槽全部独占**，任何系统覆写都不会跨视口串味。

---

## 十九、2026-12-02 收尾：恢复阴影图生成 + 开关清理 + 无 HZB 可剔除

### 19.1 恢复阴影图生成（验证用）

- `kShadowDirectDiagEnabled = true`，并删除 `Register` 外层的 `#if 0 … #endif`；
- **采样仍关闭**（`lighting/Terrain/Common_PBR` 的 SampleShadow 已删、两处 `SetHasShadow(false)`）——
  本步只验证"阴影图能否正确生成"，不验证"阴影是否被采样"。

### 19.2 开关清理

| 开关 | 处理 |
|:--|:--|
| `kPerViewResources` | 早前已删除（每视口独立资源为唯一路径） |
| `kShadowUseIndirectDraw`（路径 A） | **删除**：逐光源直绘循环条件固定 `false`，`SetUseIndirectPipeline(true)`，间接分支固化为唯一路径 |
| `kShadowViewEnabled` | **保留**：阶段 A/B 的视口开关（关掉阴影视口时阴影 pass 由 `WasFrameWritten` 自动跳过） |

### 19.3 无有效 HZB 也能剔除（已确认）

阶段一 CS：

```hlsl
if (selfVisible && selfView.hzbIndex != 0xFFFFFFFF)
    selfVisible = !HZBOcclusionTest(inst, selfView);   // 无 HZB → 整句跳过
```

配合 `§18.5` 的 null SRV：t1 始终有合法绑定（null view），`hzbIndex=0xFFFFFFFF` 时不采样
→ **阴影视口 / HZB 未就绪的帧都能正常剔除**，不再依赖 HZB 是否存在。

### 19.4 公告牌是否受影响：不受影响

- 公告牌与不透明走同一条间接绘制路径，地址来源都是 `culling.CurrentCtx()`；
- 逐视口 dispatch 循环结束后执行 `SetCurrentContextToView(0)` → 两者读到的都是**主视口快照**；
- 每个视口的命令/实例写进**自己的** `_V{v}` 缓冲，互不覆盖；"共享"原本只是"同格式命令共用一份缓冲的不同段"，
  与公告牌的实例展开/材质槽无关。

### 19.5 下一轮验证

1. 阴影图有内容（`[ShadowPass][Diag]` 的 `dsvSlot/views/batch/cullData` 正常，阴影图非全白/全黑）；
2. 两份 CullParams CSV 的 `viewIndex` 分别为 0 / 1（若仍相同，说明构建未含最新修改）；
3. PSO 导出 `t1: gHzbArray`：view0 = Image(SRV)，view1 = null view（不再是 RW Image）；
4. 画面材质/几何与共享段时代一致，公告牌正常。

---

## 二十、2026-12-02 输入槽每视口独立落地（7 槽全独占）

### 20.1 设计原则（用户定案）

> **独立资源是必要的；但里面只读不写的内容可以一致。**
> 即：同一个只读资源/同一段地址，可以由多个视口共同引用；**描述符槽必须每视口独占**。
> 原因是描述符是 CPU 立即写、GPU 执行时读 —— 共用一个槽就等于"后写的覆盖先写的"。

### 20.2 实施结果：7 槽全部独占

| 槽 | 语义 | 归属 | 内容 |
|:--|:--|:--|:--|
| t0 `m_cullDataSrvSlots` | gCullData | 每视口 | 同源（同一资源/地址，只读） |
| t1 `m_hzbSrvSlots` | gHzbArray | 每视口 | **有 HZB 建 SRV、无 HZB 写 null**（层内自建，不用调用方句柄） |
| t2 `m_cullSegSrvSlots` | gCullSegmentTable | 每视口 | 同源 |
| t3 `m_batchSegSrvSlots` | gBatchSegTable | 每视口 | 同源 |
| t4 `m_viewFrustumsSrvSlots` | gViewFrustums | 每视口 | 同源 |
| u 输出 `m_drawCommandsUAVSlots` | 命令流 | 每视口 | **各自独立缓冲**（`_V{v}`） |
| u 输出 `m_compactInstanceDataUAVSlots` | 紧凑实例 | 每视口 | **各自独立缓冲**（`_V{v}`） |

配套：`b0 CullParams` 每视口 256B 独立段（§17）、`m_viewSlotIndex` 统一由 `SetCullingViewIndex(v)` 切换。

### 20.3 HZB 的归属变更（本轮关键）

```cpp
// 旧：用调用方句柄（空则回退 null）——句柄在别人堆里，随时可能被覆写
m_currentCtx.hzbSRV = (hzbSRV.ptr != 0) ? hzbSRV : m_resources.GetNullSRV();

// 新：本层按视口写入自己的槽；无资源就写 null SRV（显式、可预期）
m_currentCtx.hzbSRV = m_resources.UploadHzbSRV(hzbRes);
```

`UploadHzbSRV`：`Texture2DArray<float> gHzbArray`（HLSL 声明）→ 建 `TEXTURE2D_ARRAY` 视图，
`MipLevels/ArraySize` 取自资源 desc；`hzbRes == nullptr` → `MipLevels=1, ArraySize=1` 的 null 视图。
`GetNullSRV()` 保留但已无调用者（兼容用）。

### 20.4 验收（下一份 RenderDoc / 日志）

1. 两次 dispatch 的 **t0~t4 全部来自各自槽**（导出里 `gHzbArray` 两条都应是 SRV 视图，view1 为 null）；
2. 两份 CullParams CSV 的 `viewIndex` = 0 / 1；
3. 阴影图不再引发 RenderDoc 崩溃（t1 不再是 RW Image/UAV，DSV 与 SRV 状态各自一致）；
4. `[CullingLayer][Diag] readback` 两条 `view=0/view=1` 均 `visible > 0`。

---

## 二十一、2026-12-02 GBV 日志定位与三处修复（RenderDoc 可抓帧的前提）

### 21.1 日志去重聚合（项目根 `log.txt`）

| 次数 | 着色器 | 根参数 | 错误 | 归属 |
|:--|:--|:--|:--|:--|
| **1154** | `InstanceCulling.cs.hlsl(303)` | **[5] gViewFrustums** | #938 DESCRIPTOR_UNINITIALIZED | **每视口槽改造遗漏** |
| 42 | `lighting.hlsl(64)` | **[9] 反射 Cubemap Array** | #935 ROOT_ARGUMENT_UNINITIALIZED | `probeIndex` 哨兵值未排除 |
| 1 | `Bloom.hlsl(48)` | [1] | #939 TYPE_MISMATCH（堆里 UAV / 着色器要 SRV） | Bloom 自身绑错句柄 |

### 21.2 修复

| # | 根因 | 修法 |
|:--|:--|:--|
| 1 | `CreateViewFrustums` **只给一个槽**写 SRV（改造前的单槽写法遗留），视口 1 的槽从未初始化 → 第二次 dispatch 绑到未初始化描述符 | SRV 改为**对每个视口槽各写一份**（视锥缓冲是只读共享，内容相同、槽位独立） |
| 2 | 上层用 `probeIndex = UINT32_MAX` 表示"无反射"，但着色器只判 `> 0` → 进 cubemap array 分支采样未绑定的 t15 | 着色器条件改为 `probeIndex > 0 && probeIndex != 0xFFFFFFFFu`（`ps_5_1` 编译通过） |
| 3 | 降采样 `param1 = m_uavs[i-1]`、上采样 `param1 = m_uavs[i+1]` —— 着色器该处是 **SRV** | 新增**每 mip SRV 槽** `m_srvSlots/m_srvs`（`MostDetailedMip=i`, `MipLevels=1`），param1 改绑 SRV；释放路径补 Free |

### 21.3 规律（本轮第三次同类）

> 同一份只读内容可以由多个消费方共享，但**描述符槽必须每个消费方独占**；
> 且"每个槽都必须被显式写过（含 null）"——单槽写法在改造为每视口后极易漏写。

### 21.4 RenderDoc 抓帧的前提

GBV 的 `#935/#938/#939` 一旦存在，抓帧会因设备校验中断而失败。因此顺序是：
**先让 GBV 清零（上述三处）→ 再抓帧 → 再核对 §20.4 的四点验收**。

---

## 二十二、2026-12-02 engine.log 的参考价值：本次会话一开始就是"死设备"

### 22.1 归一化去重结果（`build/Bin/x64/Debug/Editor/logs/engine.log`，25319 行）

| 次数 | 形态 |
|:--|:--|
| 7692 | `[FrameSync][Diag] BeginFrame 等待 …`（与 fps 诊断一致） |
| **4232** | `[CullingResourceManager] ZeroCounts Map failed: hr=0x887A0005` |
| 2116 | `[WireframeManager] LineCB Map failed: hr=0x887A0005` |
| 2116 | `[LightManager] shadowParams Map failed: hr=0x887A0005` |
| 2116 | `[GridManager] GridCB Map failed: hr=0x887A0005` |
| 144 | `[CullingLayer][Diag] viewFrustums …`（回读） |
| 108 | `[CullingRenderer][Diag] BeginFrame: 已绑定 CBV_SRV_UAV 堆` |

**关键**：`Map failed` 的 hr **全部**是 `0x887A0005`（DEVICE_REMOVED），且 **日志第 1 行就是它**
→ 这份日志记录的是**设备已被移除之后**的运行：10580 条 Map 失败都是后果，`log.txt` 里的 GBV 报错
（#935/#939）也可能部分属于"死设备后的噪声"，不能全部当作移除前证据。

### 22.2 由此得到的结论与动作

1. **优先拿到"第一因"**：新增 `Engine/Renderer/RHI/DeviceRemovalDiag.h`
   - `LogDeviceRemovedReasonOnce(device, site)`：`std::call_once` → **只打印一次**，
     输出 `GetDeviceRemovedReason()` 的十六进制值 + 中文原因（`DEVICE_HUNG / DEVICE_REMOVED / INVALID_CALL / OUT_OF_MEMORY …`）；
   - 已接入两个主导点：`CullingResourceManager/ZeroCounts`（4232）、`LightManager/shadowParams`（2116）；
     其余点（Wireframe/Grid）可照抄一行。
2. **日志本身没有轮转**（首行即错误说明更早的内容已被截断）→ 建议每次运行独立日志文件，
   否则"第一因"永远看不到（本条只记录，不擅自改日志初始化）。
3. 判断 GBV 报错真伪的前提：**先确认当前会话是否已移除设备**（看是否有 `[DeviceRemoved][第一因]`）。

### 22.3 下一次运行该看什么

1. `[DeviceRemoved][第一因] site=… GetDeviceRemovedReason=…` —— 有则按该原因排查（HUNG 优先查剔除/ExecuteIndirect 的非法读，INVALID_CALL 查描述符/状态）；
2. 若**没有**这一条且 GBV 仍有 #935/#939 —— 那才是真正需要在移除前修掉的描述符问题；
3. `BeginFrame 等待` 的 `waited` 与 `gpuFrameMs` 对照，判断是否 GPU-bound。

### 22.4 订正（同日）：§21.2 第 3 条（Bloom 改绑 SRV）**作废，已回退**

重编后的 `log.txt` 显示 `#939` 的主导变成了 `Bloom.hlsl(74)`，方向是
**堆里 SRV / 着色器要 UAV** —— 说明降采样/上采样的 root param 1 在着色器端本来就是 **UAV**，
原有 `m_uavs[...]` 绑定是**正确**的；上一轮按"param 1 是 SRV"改绑 `m_srvs[...]` 属于误判。
已完整回退：`param1` 恢复绑 `m_uavs[...]`（2 处），每 mip SRV 槽的创建/释放/成员全部移除（残留 0）。

真正的修法教训：**GBV 报错要先看"堆里是什么 / 着色器要什么"的方向**，
`heap=SRV, register=UAV` 与 `heap=UAV, register=SRV` 是两种相反的错，不能凭"这个 pass 看起来该读纹理"去推断。

仍待处理（移除前应修掉）：
| 次数 | 着色器 | 根参数 | 判断 |
|:--|:--|:--|:--|
| 40 | `lighting.hlsl(67)` | [9] 反射 Cubemap Array | `probeIndex > 0` 但阵列未绑定 → 需 **CPU 侧**在阵列不可用时把 probeIndex 置 0（着色器守卫不够） |
| 39 | `Shadow.hlsl(113)` | [0] | `gInstanceData` 的 SRV 在 Draw[1] 未绑定 → 查阴影根签名 param 0 的每物体绑定 |
| 1 | `Bloom.hlsl(48)` | [1]（SRV 端） | 亮部 pass 的 `sceneColorSRV` 句柄指向的槽当时含 UAV → 同"槽被覆写"类，单次发生 |

### 22.5 engine.log 的参考价值（结论）

- 该文件 25319 行，**第 1 行就是 `Map failed hr=0x887A0005`**，全文件 10580 条 `Map failed` 均为 DEVICE_REMOVED
  → 本次记录的是**移除之后**的会话，`log.txt` 的 GBV 报错可能部分是移除后噪声；
- 判断顺序固定为：**先看有无 `[DeviceRemoved][第一因]`** → 有则按原因排查；无则该 GBV 报错可信；
- 日志无轮转（更早内容被截断）→ 建议每次运行独立日志文件，否则第一因永远丢失（仅记录，不擅自改日志初始化）。

---

## 二十三、2026-12-02 重编运行后的复评（GBV 从 144+79 → 1+37）

### 23.1 新日志结论

| 来源 | 结果 |
|:--|:--|
| `engine.log` 本次运行区段 | `Map failed` **0**、`[DeviceRemoved]` **0** → **设备未移除**（全文件里 10580 条 `0x887A0005` 是历史残留，日志未轮转） |
| `log.txt` | `#938` 归零（剔除每视口槽修复生效）；`#939` 144 → **1**（Bloom 回退生效）；`#935` 79 → **37**（19× param[9] + 18× param[0]） |
| 剔除回读 | 本次区段很短，只观察到 `view=0`（不足以判定双视口，需更长运行） |

### 23.2 两处修复

| # | 根因 | 修法 |
|:--|:--|:--|
| 1 | `ShadowRenderer` **从未绑定根参数 0**（b0 `cbShadowObject`），文件里只有 param 1/2 的绑定 → GBV #935 未初始化 | `BeginOffscreen` 里补 `SetGraphicsRootConstantBufferView(0, lightCBAddress)`。间接 VS 不读 b0（世界矩阵走 `inst.World`），此绑定只让参数**已初始化**，不改变着色结果 |
| 2 | `lighting.hlsl(67)` 在 `probeIndex > 0` 时采样 t15 反射 Cubemap Array，而阵列不可用时 `BeginFrame` **不绑任何东西**（只在 `ptr != 0` 时才绑） | ① `D3D12DeviceContext` 增 `GetDescriptorHeapCollection()`；② `LightingRenderer` 分配一个 Texture 槽并在 `Initialize` 创建 **null TextureCubeArray SRV**；③ 绑定点：真实阵列不可用时绑该 null 回退（采样得 0 = 无反射） |

### 23.3 仅剩 1 条 #939（Bloom.hlsl(48)）

亮部 pass 的 `param 1` 是 SRV（sceneColor），但 Heap 里该位置当时是 UAV → 说明 `sceneColorSRV` 句柄指向的槽被别的系统写成过 UAV（槽别名）。单次发生，优先级低于前两项；
下一步排查点：`BloomManager::RecordChain` 收到的 `sceneColorSRV` 是由谁写出、与哪个 UAV 槽同索引。

### 23.4 下一次验收判据

1. `log.txt` 中 `#935` 与 `#939` **均为 0**（或仅剩上述 1 条 Bloom）；
2. `engine.log` 仍无 `[DeviceRemoved][第一因]`；
3. 运行足够长（≥数百帧）再确认剔除回读出现 `view=0` **与** `view=1` 两条。

---

## 二十四、每视口输出是否该放弃 ring buffer（2026-12-03 评估，未改代码）

### 24.1 ring buffer 的使用面（结论：**不要改 RingBuffer**）

`FrameResourceManager` 被 **32 个文件**引用，`->Allocate(` 调用点分布在 19+ 个文件：

| 使用方 | 用途 | 是否依赖"每帧滚动/扩容" |
|:--|:--|:--|
| `EditorRenderBuilderSystems`（8） | Pass 数据、DrawCommands 模板、Instance、段表等 | 是（每帧新内容） |
| `CullingResourceManager`（9） | CullData / 段表 / 每视口输出 / 组计数 | 混合（**只有 `_V*` 输出**是本评估对象） |
| `LightManager`（8） | 光源 CB、阴影 CB | 是 |
| TAA / Bloom / SSR / HZB / AO / AE | 各效果参数 CB | 是 |
| 地形 / 探针 / 水面 / 编辑器面板 / 预览 | 各类每帧 upload | 是 |

除 **4 个 per-view 剔除输出**外，其余都是"每帧 CPU 写、当帧消费"的上传数据——**正是 ring 的设计目的**。
改 RingBuffer 语义会波及这 19+ 调用点，属于高风险、低收益。

### 24.2 系统内已有的"固定槽"设施（用户印象中的池）

| 设施 | 管理对象 | 复用/释放 |
|:--|:--|:--|
| **`GpuResourceManager`** | 通用资源（含 **Buffer**），`GpuHandlePool` + `PendingRelease` | `CreateBuffer(...)`；`Release(handle, completedFence)` **按 fence 延迟释放** |
| `RenderTargetPool` | **RT / DSV 纹理** | `Allocate(desc, tag, rtvDesc)` / `Free(handle, fence)`；`FreeSlots` 只回收描述符槽 |
| `DescriptorHeapCollection` 分区 | 描述符槽 | 按 tag/partition 分配与释放（每视口 7 槽已落地） |
| `LightManager` Shadow 分区（`srvBaseSlot`） | 阴影图 SRV 槽 | 固定 6 槽 |
| TAA 历史槽 | 纹理 ping-pong | 按帧切换 + 延迟释放 |

⇒ **缓冲类**应走 `GpuResourceManager`；`RenderTargetPool` 只适合纹理。

### 24.3 推荐方案（另起炉灶，但不新建基础设施）

在 `CullingResourceManager` 内新增**每视口持久缓冲**，照抄它自己已有的 `CreateUAVs/createCompactRes` 模式：

```
m_cmdRes[v]      : DEFAULT + ALLOW_UNORDERED_ACCESS，stride 56
m_compactRes[v]  : DEFAULT + ALLOW_UNORDERED_ACCESS，stride 160
EnsurePerViewOutputs(batchCount, cullDataCount, fence):
    容量不足 → CreateBuffer(新) → 建 UAV 槽 → GpuResourceManager::Release(旧, fence) → 更新 ViewRegistry
```

要点：
- **地址恒定**（不再每帧从 ring 取段）；`BeginFrame` 已等上一帧 fence（管线深度 1），**每视口单缓冲即安全**；
- 4 个 `_V*` ring 条目从 `frame_resource.json` 移除，builder 不再 `Allocate`，改由剔除层持有并注入 `ViewRegistry`；
- 内存：2×(16+8)=48MB 固定（可把 initial 降到 4MB/4MB，增长时重建）；
- 影响面：`CullingResourceManager` + `EditorRenderBuilderSystems` + `frame_resource.json`，**其他模块零改动**。

### 24.4 收益与风险

| 收益 | 风险/代价 |
|:--|:--|
| 地址稳定 → 可与 RenderDoc 导出逐帧对照，回绕/扩容/段销毁类风险消失 | 常驻内存固定 48MB（可调） |
| 与大型引擎实践一致（per-view 固定槽 + fence 复用） | 需新增"容量增长重建"路径（已有范本，风险低） |
| 消除"ring 段地址漂移"对调试与缓存的干扰 | 不改绘制语义，行为应逐字节不变 |

### 24.5 最小验证步骤（改后）

1. 日志打印每视口输出地址：连续多帧**恒定**（对照现在每帧变化）；
2. GBV 不回归（`#938/#935/#939` 仍为 0/1）；
3. 若仍能取到相邻帧或同帧复导：阴影图应**逐字节一致**；
4. 性能：`[FrameHealth]`（临时把 `kFramePerfDiag` 置 true）不应退化。

### 24.6 订正（同日）：**不要退化为"单份固定缓冲"**

§24.3 的"每视口单缓冲即安全"只在"每帧等 GPU 完成上一帧"（管线深度 1）这一前提下成立；
而该处同步刚刚因为崩溃被明确要求**不得随意改动**，拿它当数据正确性的前提过于脆弱。历史教训也指向同一结论：

| 文档 | 原始记载 |
|:--|:--|
| `Docs/architecture/rendering/FrameResourceManager.md:96-112` | 预计算结果写入 RingBuffer，**不能覆盖 GPU 尚未消费的槽位**；帧 N+1 的槽位要等 GPU 帧 N 完成（`BeginFrame(completedFence)`）才回收 |
| `Docs/architecture/culling/CullingBlueprint.md:354` | "实例剔除数据竞态（**CullData/桶偏移每帧覆写固定 UPLOAD**）……需 **RingBuffer + 帧记号**方案单独修" |
| `Docs/API_Constraints.md:1004` | RingBuffer：每帧 upload CB，**帧内顺序覆盖**，3 帧轮换 |
| `Docs/architecture/rendering/StaticEntityPersistentBuffer.md:15` | 反例：持久化资源交给帧分配器 → 被 Reclaim 后地址失效 |

⇒ **RingBuffer 的自然好处（必须保留）**：
1. **帧间隔离**：CPU 可领先 GPU，帧 N+1 的写入不覆盖 GPU 仍在读的帧 N 数据；
2. **无需预分配 N 份**：一份大缓冲按帧滚动，省显存；
3. **与 fence 生命周期天然契合**：回收/扩容/延迟销毁都已有配套机制。

⇒ **正确的改造形态（保留好处、去掉代价）**：

```
每视口输出 = 固定槽数组 [framesInFlight=3]
地址 = base(v) + (frameIndex % 3) * stride(v)
```

即"**ring 的语义 + 固定槽的寻址**"：地址只在 3 个槽间可预测地轮转（可对照、可复现），
帧间隔离与 fence 回收保持不变，且彻底去掉"任意漂移段 / 回绕空间不足 / 扩容重建"三类风险。

> 历史事实提醒：早期那次**未提交**的间接阴影系统用的是**固定**资源，正是被
> "CPU 覆写 GPU 未消费数据"的竞态打败，才费劲改成 RingBuffer —— 所以**不能退回单份固定**。

---

## 二十五、固定槽轮转：作为 RingBuffer 的**特化型**落地（2026-12-03）

> 目标：**继承现有 RingBuffer 框架**实现"固定槽轮转"，默认关闭、对现有 19+ 调用点零影响；
> 保留 ring 当初的收益（帧间隔离 → CPU 不阻塞、不损帧率），只把寻址从"任意漂移段"变成"可预测槽"。

### 25.1 开关与实现（4 处，全部加法式）

| 位置 | 改动 |
|:--|:--|
| `FrameResourceConfig.h` | `RingBufferConfig` 增 `uint32_t fixedSlots = 0`（**0 = ring 原行为**）+ 序列化 |
| `RingBuffer.h/.cpp` | 新增 `AllocateFixedSlot(slotIndex, slotCount, size, alignment, data)`：`offset = slotIndex × Align(size,align)`，**不动 head/tail/allocatedSize**；容量不足返回 0 由上层扩容 |
| `FrameResourceManager.h/.cpp` | 条目增 `fixedSlots` + 每槽 `fixedSlotFences`；成员 `m_fixedSlotCounter`（BeginFrame 自增）与 `m_completedFence`；`Allocate` 在 `fixedSlots > 0` 时走固定槽分支（含容量不足新建段 + fence 复用守卫） |
| `Editor/Config/frame_resource.json` | 4 个 `_V*` 条目设 `"fixedSlots": 3` |

槽位选择：`slot = m_fixedSlotCounter % fixedSlots`；地址 = `base + slot × stride`。

### 25.2 可行性验证结果

| 验证项 | 结果 |
|:--|:--|
| 地址轮转确定性 | `DrawCommandsUAV_V1` stride=616B → `+0 / +616 / +1232` 循环；`CompactInstanceData_V1` stride=5920B → `+0 / +5920 / +11840` 循环 |
| 描述符对齐（`(addr-base)%stride==0`） | slot1/slot2 均整除：616%56=0、5920%160=0；`FirstElement` = 11 / 37 / 22 / 74（整数） |
| 元素数 ≤ 段容量 | NumElements 11 / 37，远小于条目容量（16MB / 8MB） |
| 复用安全（fence） | 深度 1 同步下槽复用间隔 **3 帧**（≥1）→ 必然已完成；新增守卫在"复用早于完成"时报错一次 |
| 影响面 | 配置共 11 条目，`fixedSlots>0` 仅 **4** 个；其余 7 走原 ring 路径**完全不变** |
| Game 端 | `Game/Config/frame_resource.json` 无 `_V*` 条目 → **无需同步** |
| 容量 | shadow_test：3×616B / 3×5920B；City（58 命令）：9744B，均 ≪ 条目容量 |

### 25.3 使用注意（重要）

1. **stride 依赖每帧用量**（`Align(batchCount×56, 56)`）：同一场景下稳定 → 槽地址跨帧恒定；
   若批次/实例数变化（切场景/场景内容变），stride 改变 → 槽地址整体平移，但"每帧自写自读"仍然正确；
2. 固定槽条目**不参与 ring 记账**：`GetFreeSpace()`/`BuildSegmentSummary` 对它们显示 `allocated=0`，
   属预期（不要据此判断"分配失败"）；真正异常看 `[FrameResourceManager] fixedSlots ... 失败` 日志；
3. `fixedSlots` 不应大于实际帧在飞余量（当前管线深度 1 → 3 已足够）；守卫触发即说明 CPU 领先过多；
4. 回退：把配置里的 `fixedSlots` 删掉或置 0 → 立即回到 ring 行为，**无需改代码**。

### 25.4 编译后验证清单

1. 启动日志逐条应出现 `fixedSlots=3`（或等价字段）的条目；
2. 连续几帧导出的 `_V1` 地址应为 3 个固定值循环（对照现在每帧漂移）；
3. 无 `[FrameResourceManager] 固定槽复用早于完成` 错误；
4. GBV 不回归（`#938/#935/#939` 现状不变差）；
5. 阴影图与之前逐字节行为一致（若取不到相邻帧，可用"同场景两次运行"对照内容而非地址）。

### 25.5 回退结论（**2026-12-03 实测后定案：该特化不保留**）

> 状态注记（按文档规则只加注记、不删上文）：本节 25.1~25.4 保留为**历史记录**。

| 项 | 结果 |
|:--|:--|
| 实测动作 | 把 4 个 `_V*` 条目的 `fixedSlots` 由 `3` 改回 `0`（= ring 原行为，纯配置、代码零改动） |
| 实测结果 | **运行行为无变化**；日志中既无 `[RingBuffer] Allocate 回绕空间不足`，也无 `固定槽复用早于完成` |
| 判定 | 特化**不具备必要性**：它只改变"寻址形式"，不触碰真正的根因（**消费端回收时机/容量**——雾常量 4KB 环 16 帧写满 → `cbAddr=0` → 雾全失效，修法是 `Reclaim(completedFence)` + 增大环；水管理器同类修法见 HEAD 提交） |
| 副作用评估 | 特化并未消除复杂度：仍复用段/扩容/延迟回收，另增两条分配路径、per-slot fence、`m_fixedSlotCounter` 与新错误模式，并放大内存（固定 N 槽 × 最大单帧用量） |
| 处置 | **代码删除由用户经 git 处理**（`RingBuffer::AllocateFixedSlot`、`Allocate` 的 `fixedSlots > 0` 分支、`fixedSlots`/`fixedSlotFences`/`m_fixedSlotCounter`、`frame_resource.json` 的键）；配置侧已改回 `0` |

**唯一需要重新考虑的情形**：若某缓冲必须长期持有**稳定 GPU 地址**（被 SRV 长期绑定，或描述符里缓存了地址），
正确做法是做**显式常驻 N 槽缓冲**（语义单一），而不是再给 `RingBuffer` 加特化分支。
当前 4 个条目是剔除输出（每帧重写、当帧被 ExecuteIndirect 消费），不依赖地址恒定。
