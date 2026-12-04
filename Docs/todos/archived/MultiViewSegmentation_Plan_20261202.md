> **状态（2026-12-05 文档整理）：✅ 已实施完成，本文件归档保留为历史（不再作为待办）。**

# 多视口输出分段（S7 Step 2）设计与实施清单

> **状态（2026-12-03）：✅ 已实施**——每视口独立资源（`ViewRegistry` 的 `DrawCommandsUAV_V{v}` /
> `CompactInstanceData_V{v}`）+ 每视口一次 dispatch（A1）已是唯一路径（共享段代码已删除）；
> 阴影侧另起**独立构建器段**（`ShadowRenderItemBuilder`），消费 view1 本段命令。
> 详见 `../architecture/culling/S7_ShadowCulling.md`「回归实施（2026-12-03）」与
> `../bugs/BugFix_ShadowBuilderSegment_20261203.md`。下文保留为设计与实施记录。

> 日期：2026-12-02
> 背景：路径 A（阴影消费"主视口命令流"）视觉上可行但**长期运行不安全**（设备丢失 `hr=0x887A0005`，见
> `Docs/bugs/ShadowDirectDiag_20261202.md` §十二/§十三）。要做成"标准方式"，必须让**每个视口各自产出
> 计数/前缀和/命令/紧凑实例**，即 `S7_ShadowCulling.md` 里已定案但未实施的 **Step 2**。
> 关联：`S7_ShadowCulling.md`（数据模型定案）、`ThreePassCompact.md`（三阶段数据流）。

---

## 一、现状（勘察结论，2026-12-02）

| 环节 | 现状 | 位置 |
|:--|:--|:--|
| 可见性掩码 | 阶段一 **已按视口遍历并累积** `aggregatedMask \|= viewData.viewBit`，每个实例写**一条** `gVisibleList`（`uint3(groupId, srcSlot, visibleMask)`） | `InstanceCulling.cs.hlsl` |
| 组计数 | `InterlockedAdd(gGroupCounts[cmdGlobalIndex], 1)` — **单计数器**，无视口维度 | 同上 |
| 前缀和 | `for (g < gBatchCount)` 写 `gGroupOffsets[g]`、清 `gGroupAtomic[g]` — 单视口语义 | `InstanceCullPrefixSum.cs.hlsl` |
| 紧凑 + 命令 | `compactSlot = gGroupOffsets[groupId] + inGroup`；回填 `gDrawCommands[groupId].instanceCount = gGroupCounts[groupId]`、`.startInst = gGroupOffsets[groupId]` | `InstanceCullCompact.cs.hlsl` |
| 缓冲规模 | groupCounts/Offsets/Atomic：`cullDataCount` 个 uint（按实例数超配）；visibleList：`cullDataCount × 3` uint；drawCommandsUAV：`drawCommandsCount × 56B`；compactInstanceData：`cullDataCount × 160B`；viewFrustums：`maxViewCount(64) × ViewFrustumData` | `CullingResourceManager.cpp` |
| 上下文 | `CullingPassContext` 暴露单段 `drawCommandsUAVAddr/Res`、`compactInstanceDataAddr`、`drawCommandsCount` | `CullingRenderer.h` |

**结论**：数据模型（掩码 + 每视口视锥数组）已经就绪，缺的只是"输出侧的视口维度"。

## 二、分段布局（设计）

记号：`V = viewCount`（≤32）、`B = batchCount` = 命令数、`N = cullDataCount`（实例数上限）。

| 资源 | 新形状 | 索引约定 |
|:--|:--|:--|
| `gGroupCounts` | `V × B` uint | `[v * B + cmd]` |
| `gGroupOffsets` | `V × B` uint | `[v * B + cmd]`（= 该视口该批在**紧凑列表**中的组内起点，相对本视口区段） |
| `gGroupAtomic` | `V × B` uint | `[v * B + cmd]`（阶段三组内原子） |
| `gDrawCommands` | `V × B` × 56B | `[v * B + cmd]` |
| `gCompactInstanceList` | `V × N` × 160B | 视口 v 的区段 `[v * N, (v+1) * N)` |
| `gVisibleList` | **不变**（N × uint3） | 一个实例一条，`vis.z` = 32 位掩码 |

内存代价：`V × (B × 56 + N × 160)`。City 量级（N≈15k、B≈10、V≈3）≈ 7.2MB，可接受；V 上限 32 时仍线性。

## 三、三阶段改造（CS）

1. **阶段一（`InstanceCulling.cs.hlsl`）**
   - 视口循环内，命中即 `InterlockedAdd(gGroupCounts[vIndex * gBatchCount + cmdGlobalIndex], 1)`；
   - `gVisibleList[visIdx] = uint3(cmdGlobalIndex, srcSlot, aggregatedMask)` 保持不变（跨视口去重，避免重复条目）；
   - 需要 `gBatchCount` 与视口序号（`gViewFrustums[v].viewIndex` 或由循环变量 v 直接用）。

2. **阶段二（`InstanceCullPrefixSum.cs.hlsl`）**
   - 改为**按视口**：`dtid.x` 或循环覆盖 `v ∈ [0, V)`，对 `[v*B, (v+1)*B)` 做前缀和并清 atomic；
   - 若保持单线程串行前缀和，循环 `for (v) for (g)` 即可（B 很小，代价可忽略）。

3. **阶段三（`InstanceCullCompact.cs.hlsl`）**
   - 紧凑拷贝：对 `vis.z` 掩码里每个置位视口 v：
     `claim = InterlockedAdd(gGroupAtomic[v*B + gid], 1)`；
     `gCompactInstanceList[v*N + gGroupOffsets[v*B + gid] + claim] = gSourceInstanceData[srcSlot]`；
   - **命令回填单独一小段**（避免依赖"组内第一个线程"的脆弱写法）：
     `for (i = dtid.x; i < V*B; i += stride) { cmd = gDrawCommands[i]; cmd.drawArgs.instanceCount = gGroupCounts[i]; cmd.startInst = (i / B) * N + gGroupOffsets[i]; }`
     —— 可挂在阶段三尾部的独立区间，或新增一个 `V*B` 线程的小 dispatch。

## 四、CPU 侧改造

| 位置 | 改动 |
|:--|:--|
| `CullingResourceManager::CreateUAVs` | 新增 `viewCount` 形参；groupCounts/Offsets/Atomic → `V*B`（按 B 精确，或沿用 N 超配 × V）；drawCommandsUAV → `V*B*56`；compactInstanceData → `V*N*160`；`drawCommandsCount` 缓存值同步为 `V*B` |
| `CullingLayer::Upload` | 新增 `viewCount` 形参（或从 `m_frustums.size()` 推导）；写进 `CullParams.gBatchCount` 与上下文 |
| `CullingPassContext` | 新增 `viewCount / batchCount`；`drawCommandsUAVAddr` 保持段基址，消费端按下式算：`viewOffset = v * batchCount * sizeof(OpaqueIndirectCommand)`、`compactViewBase = v * cullDataCount * sizeof(InstanceData)` |
| `CullingRenderer::Dispatch*` | 阶段二/三的 dispatch 线程数按 `V*B` / `visibleCount` 调整；CBV 里带上 `V` |

## 五、消费端

| 消费方 | 取哪个视口 | 偏移 |
|:--|:--|:--|
| 主视口不透明（`OpaqueRenderer`） | view = 主视口（bit0 → index 0） | `segOff + 0`、`compactAddr + 0` |
| 阴影 pass（`ShadowRenderer`） | view = 该光源视口（`viewBit` → index） | `segOff + idx*B*56`、`compactAddr + idx*N*160` |
| 光源剔除（cullTask=2） | 保持现状 | — |

`viewBit` → index 的映射由 `ViewFrustumData` 注册顺序决定，需在 `CullingPassContext` 里给出 `viewIndexForBit[32]` 或约定"bit i 对应 index i"（当前注册即按顺序，建议**显式约定 bit i ⇔ index i** 并加断言）。

## 六、实施顺序（每步可独立验证）

1. **资源扩容**（`CreateUAVs(+viewCount)`）+ `CullingPassContext` 加字段 —— 编译通过、单视口行为不变（V=1 时索引退化为现状）；
2. **CS 阶段一**按视口计数 + 阶段二按视口前缀和 —— 用 `[CullingLayer][Diag] readback` 验证 V=1 时数值与现状完全一致；
3. **CS 阶段三**按掩码多视口紧凑 + 独立命令回填 —— 同样先验 V=1 一致性；
4. **消费端**：主视口取 view0（行为不变）、阴影取光源视口段 —— 路径 A 的"混合消费"改为标准消费，`kShadowUseIndirectDraw` 不再需要停用逐光源 dispatch；
5. **验证**：V=2 时两段命令互不覆盖；长跑 10 分钟无 `0x887A0005`。

## 七、风险与已知坑

- **UAV 描述符 `NumElements` 必须按 `V*B` 申请**（上一轮失败的教训之一：只按单视口申请 → 视口 1 写入被静默丢弃）；
- **段切片容量必须 × V**（否则越界写打穿相邻段 → TDR）；
- `SV_InstanceID` 不含 `StartInstanceLocation` → 偏移仍走命令签名 CONSTANT → VS 侧 `gStartInstance` 必须是**绝对下标**（含视口区段基址）；
- 阶段三的 `InterlockedAdd` 目标从"单组原子"变成"视口×组原子"，索引务必与阶段一完全一致，否则计数与紧凑位置错位。
