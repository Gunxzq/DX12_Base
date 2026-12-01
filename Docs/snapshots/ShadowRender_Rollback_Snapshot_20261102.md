# 方向光阴影渲染：A1 改造 → 多轮修复 → 完全回退（快照 2026-11-02）

> **状态：已回退**。用户已将工作区完全回退到「恢复阴影之前」的版本（该版本实体渲染正常、无阴影）。
> 本文记录这一轮阴影恢复过程中**已证实的结论**、**尝试过但失败的方案**、以及**回退后仍待解的关键疑点**，
> 供下一次重启阴影工作时直接复用，避免重复踩坑。

---

## 一、背景与目标

原目标：在已跑通的 GPU 三阶段剔除（按视口一次 dispatch，A1 方案）之上，
恢复**方向光阴影图（2048²）的渲染与采样**，使 City / shadow_test 场景出现正确且稳定的阴影。

设计依据（docs 定案）：
- `Docs/architecture/culling/S7_ShadowCulling.md:152-159` — 通行准则三条：
  ① 输入共享（实例/CullData 一份）② **输出每视口独立**（连续区间列表 + 各自间接参数）
  ③ dispatch 组织方式属性能细节，不改变第 ② 条
- 同文件 `:176-178` — 待决策项 8：每视口拥有自己的 `groupCounts`/`groupOffsets`/`gVisibleList`/
  紧凑列表/`gDrawCommands` 段。

---

## 二、已证实的结论（这些是可靠的，可以复用）

### 2.1 剔除链路本身是好的

| 证据 | 数值 | 出处 |
|---|---|---|
| 光源视锥注册 | `viewFrustums=2 gViewCount=2` | `[CullingLayer][Diag]` |
| 阴影视口可见数 | 1953 / 2216 / 2141（相机静止时完全稳定） | `readback: view1=` |
| 主视口自洽 | `visible == sumCounts` | 同上 |
| 每视口描述符偏移 | `groupCounts FE v1 = batch`、`visibleList FE v1 = cull`、`compact/commands FE v1 = v0 + cull/batch` | `每视口描述符自检` |

### 2.2 `StartInstanceLocation` 不可用（第三次实测）

命令签名若不带 CONSTANT、靠 `drawArgs.StartInstanceLocation` 传偏移，本机驱动下
`SV_InstanceID` 不含该偏移 → 所有命令读紧凑列表 `[0+i]` → 整片重叠。
**结论：偏移只走 `startInst`（命令签名 CONSTANT → 根常量），`StartInstanceLocation` 恒 0。**

### 2.3 寄存器区间重叠会让"合法绑定"读到错误数据

`Shadow.hlsl` 原本：

```hlsl
cbuffer cbDirShadow : register(b1) { row_major float4x4 gDirLightViewProj; }  // 64B → 占 b1..b4
uint gShadowLightIndex : register(b2);   // 落在 CBV 区间内
cbuffer CullParamsL2c  : register(b4);   // 同样落在 CBV 区间内
```

实测 `gShadowLightIndex = 995783694 = bitcast(0.00333f) = gDirLightViewProj.row0.x` ——
**着名器读 b2 时拿到的是矩阵数据**。GBV 只检查"根参数是否设置过"，因此不报错。
**修复：光源 CBV 移到 `b6`（点光 6 面 → b6..b29），b2/b4/b5 留给根常量。**

### 2.4 容量类是反复出现的一类故障（四条独立教训）

| 教训 | 症状 |
|---|---|
| UAV 描述符 `NumElements` 只按单视口申请 | 视口 1 的写入**越界被静默丢弃** → 命令恒为模板值 |
| 段切片容量只按单视口分配 | 越界写打穿相邻段 → `DXGI_ERROR_DEVICE_REMOVED`（TDR） |
| `NumElements` 未扣除 `FirstElement` | `#345 CREATEUNORDEREDACCESSVIEW_INVALIDDIMENSIONS` → 设备移除 |
| 帧资源 `alignment` 未整除结构体步长 | `FirstElement` 截断 → 整片偏移（`CompactInstanceData` 160→144、`CullData` 16→64） |

### 2.5 描述符完整性两个陷阱

- **构建视口数误传**：`BuildViewDescriptors(viewsForCapacity=1, …)` → 只构建视口 0，
  视口 1 拿到空描述符 → RenderDoc 显示 `gGroupCounts No Resource`。自检日志 `views=1` 暴露。
- **空句柄回退导致跨视口别名**：兜底 `PickViewHandle(view, legacy)` 会让两个视口绑到
  同一个 `FirstElement=0、1048576 元素` 的描述符，各自往里写 → 互相覆盖 → 阴影逐帧跳动。
  **正确做法：描述符集不完整时跳过该视口派发（`EnsureViewSetReady`），绝不回退。**

### 2.6 偏移只能加一次

阶段三写入的 `startInst = viewInstanceBase + 组偏移`（**已含视口基址**）。
因此阴影 pass 绑定 `gInstanceData` 时必须用**紧凑列表基址**，若再叠加
`viewIndex × cullDataCount` 就变成"偏移加两遍" → 读到别的视口/别的组的矩阵 → 位置错乱 + 闪烁。

### 2.7 数据侧：投影必须显式声明

`castsShadow` 默认值曾从 `false` 改为 `true`（对齐 UE 惯例），导致**未写该字段的实体
（含程序化几何组装出的地面）全部投影**，阴影图被巨物填满。
**回退为默认 `false`；City 场景按方案 A 显式写入：建筑/路灯/高架桥/围栏 2872 条 `true`，
树/山/公告牌/程序化地面 3981 条 `false`。**

---

## 三、尝试过但失败的方案（不要再原样重试）

### 3.1 每视口独立资源（对齐 docs 定案）→ 全屏无绘制

按 S7「输出每视口独立」把 `groupCounts/groupOffsets/groupAtomic/visibleList` 改为
`EnsureViewBuffer` 每视口独立 buffer、命令段与紧凑段每视口独立 `Allocate`。

**结果：实体与阴影同时全屏不可见。**
根因：`BeginFrame` 的清零只覆盖**旧的共享缓冲**，新资源从未被清零 →
`groupAtomic` 残留 → 阶段三 `inGroup == 0` 永不成立 → 命令恒为模板值 `instanceCount = 0` → 一帧都不画。

> 若再次尝试该方案，必须同步在 `BeginFrame` 里**逐视口清零**新的 counts/atomic。

### 3.2 阴影绕过 GPU 剔除（CPU 旁路命令）→ 未验证成功

思路（设计本身可行，留档）：
- 构建器产出 `m_shadowDrawCommands`：与模板同构，仅把 `drawArgs.InstanceCount` 填成批真实实例数，
  `startInst` 沿用模板的 `batchStartSlot`（**合并实例段**内的批起点）
- 编辑器把该数组上传到 `DrawCommands` 段并注入 `SetShadowBypassCommandsAddr`
- 阴影 pass 把 CPU 命令拷进视口 1 的命令切片，**实例数据改绑 `instanceSegmentAddr`**，再 `ExecuteIndirect`

**失败现象：第一帧正常，后续帧实体与阴影全无。**
已定位并修复的直接原因：`m_frameShadowDrawCommands` **没有每帧 `clear()`** → 逐帧累积 →
每帧 `Allocate` 的段越来越大 → 撑破 ring buffer 并覆盖相邻段（含实体命令段）。
但修复清空后问题**仍未消失**，最终用户回退全部改动。

> 该方案可以再试，但必须先解决"第一帧正常、后续帧无内容"这个共性症状（见 §四）。

### 3.3 其它已排除的猜测

| 猜测 | 排除依据 |
|---|---|
| 双引擎飞帧覆盖阴影图 | `FrameDriver::ExecutePhase` 末尾 `m_executor.WaitForCompletion()`，阶段内等 GPU |
| 光影框随相机亚纹素抖动 | `RebuildShadowConstants` 已有 texel snap（2026-08-15，UE PreShadowTranslation 同款）；`cameraMoved` 带 1e-3 门控 |
| 阴影矩阵退化 | `vpDiag=[0.0033,0.0024,0.0008 | …]` 分量全正、量级正常 |
| 深度偏移/阴影痤疮 | `D32_FLOAT` 下 `DepthBias=100` ≈ 0 是事实，但解释不了"第一帧正常" |
| 命令/VB/IB 逐帧变化 | 两帧 84 条 `IndirectDrawIndexed` 参数逐条一致（仅 baked list ID 不同） |

---

## 四、回退后仍待解的共性疑点（下一次从这里开始）

**线索：两次回归都表现为"第一帧完全正常，之后画面没有任何内容"。**

这与"剔除结果本身错"不同——它指向**跨帧状态**问题：

1. **每帧累加容器漏清空**：`m_frameShadowDrawCommands` 已确认踩过一次。
   凡是新增的"每帧数据"容器，必须与 `m_frameCullData` / `m_frameDrawCommands` 一起在
   `FrameSync` 开头 `clear()`。
2. **帧资源段分配增长**：若某帧分配尺寸大于以往，ring buffer 段推进异常 → 覆盖相邻段。
   建议在 `FrameResourceManager::Allocate` 里加"本次分配尺寸相对上帧的变化"诊断日志。
3. **GPU 侧状态未恢复**：阴影 pass 的 `EndOffscreen` 是空实现（不恢复视口/裁剪/RT），
   而实体 pass 自己设置视口 —— 需要确认实体 pass 的 `RSSetViewports/RSSetScissorRects`
   **在设置 RT 之后**、且 `OMSetRenderTargets` 也重置（否则继承阴影的 DSV）。
4. **待验证的第一帧差异**：第一帧与后续帧的差异点（阴影图创建时机？`m_dirShadow` 懒创建？
   首帧某资源为 0 走 early-return？）应作为下一次的第一优先级诊断对象。

---

## 五、当前代码状态

- **已回退**：用户将工作区完全回退到「恢复阴影之前」的版本（实体渲染正常、无阴影）。
- 本文记录的修复项（寄存器 b6、容量四教训、双重偏移、槽位一致性、`castsShadow` 数据化等）
  **大部分随回退消失**，但结论有效，恢复时可逐条重新落地。

---

## 六、恢复阴影时的建议顺序（最小步、每步可验证）

1. **只做 PSO + 根签名 + 阴影图创建 + 一次固定矩阵的全量绘制**（不接剔除、不接场景数据）：
   用一个固定的正交矩阵 + 一条手写命令，确认阴影图里有内容。
2. 接**源实例段 + 模板命令**（§3.2 的旁路），确认阴影图 = 全量实体的光源视角深度图。
3. 再把视口 1 的三阶段剔除接上，用自检日志确认 `views=2` 且偏移正确。
4. 接光照采样，先固定 `gHasShadow=1`、只采样固定矩阵，最后再接真实光源矩阵。
5. **每一步都单独跑一次并观察"第一帧 vs 后续帧"是否一致** —— 这是本轮最大的坑。

---

## 七、相关文件索引

| 文件 | 关注点 |
|---|---|
| `Engine/Renderer/CullingLayer/CullingResourceManager.cpp` | 每视口描述符构建、`buildBufferDescriptor`（含 `FirstElement` 夹取）、槽位分配 |
| `Engine/Renderer/CullingLayer/CullingRenderer.cpp` | 三阶段 dispatch 绑定、`BeginFrame` 清零、回读诊断、空句柄兜底与 `EnsureViewSetReady` |
| `Engine/Renderer/CullingLayer/CullingLayer.cpp` | `Upload`（每视口 CullParams、描述符集、段地址消费）、`DispatchCulling` 视口循环与容量夹取 |
| `Engine/Renderer/Pipeline/ShadowRenderer.cpp` | A1 根签名（5 参）与命令签名、`BeginOffscreenA1`、PSO |
| `Shaders/Shadow.hlsl` | `cbDirShadow`/`cbPointShadow`/`cbSpotShadow` 寄存器、`DirShadowVS_A1` |
| `Shaders/InstanceCulling.cs.hlsl` 等三阶段 | 零基索引（`gGroupCounts[cmdGlobalIndex]` 等） |
| `Editor/EditorLib/Core/Systems/EditorRenderCullingSystem.cpp` | 阴影 pass 录制（屏障、ExecuteIndirect、DSV） |
| `Editor/EditorLib/Core/Systems/EditorRenderBuilderSystems.cpp` | 段分配与注入（DrawCommands/CompactInstanceData）、`FrameSync` 开头清空 |
| `Editor/Config/frame_resource.json` | `CompactInstanceData.alignment = 144`、`CullData.alignment = 64` |
| `Docs/architecture/culling/S7_ShadowCulling.md` | 每视口独立的定案原文（§152-178） |

---

**记录时间**：2026-11-02
**结论**：剔除链路可用；阴影渲染在 A1 多视口下的资源隔离、偏移、寄存器、容量四类问题已逐条定位，
但最终仍未取得稳定画面，已整体回退。下次从 §四「第一帧正常、后续帧无内容」这一症状入手。
