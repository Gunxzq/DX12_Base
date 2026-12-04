# 阴影直绘诊断模式（Shadow Direct-Draw Diagnostic）

> 2026-12-03 整理：已移除方法论与“已删除日志”相关章节（判读手册、帧健康度/相位/等待段/GPU 度量等），章节编号保留不改以维持外部引用。

> **状态注记（2026-12-03，清理后）**：本文记录的“直绘诊断”路径**已在 Editor 侧移除**——
> 现役阴影生成固定走**间接绘制**（`ShadowRenderer::BeginOffscreen(..., ShadowPipeline::Indirect)`
> → `ExecuteIndirect` 消费光源视口 view1 的命令流）；相关标识已更名：
> 系统 `EditorShadowDirectDiagSystem` → **`EditorShadowRenderSystem`**，
> 开关 `kShadowDirectDiagEnabled` → **`kShadowEnabled`**（它就是**阴影总开关**，false = 不生成阴影图），
> 日志前缀 `[ShadowDirectDiag]` → **`[Shadow]`**。
>
> **重要边界**：`ShadowRenderer` 的**直绘 PSO（`DirShadowVS` / `m_pso`）并未删除**——**Game 端阴影仍用它**
> （`GameRenderPipeline.cpp` 的逐物体 `DrawInstanced` + 点光 GS/instanced PSO），因此
> “直绘已全部删除”只对 Editor 成立；`SetUseIndirectPipeline` 隐式开关已改为显式的
> `ShadowPipeline` 参数（消除“成对 set true/false + 中途 early-return 状态残留”的隐患）。
> 本文其余章节保留为历史判读手册。

> 日期：2026-12-02
> 目的：**把"阴影异常"归因到「GPU 剔除链路」还是「阴影图本身」**。
> 手法：在阴影 pass 里**绕过 GPU 剔除与间接索引**，用传统非间接绘制参数直绘少量物体，
> 直接看阴影图/画面是否正确——只改变"画哪些实例"，不改矩阵、不改 PSO 状态、不改采样。
> 关联：`SceneRenderingFlow.md`（剔除链路）、`S7_ShadowCulling.md`（阴影剔除设计）、`PipelineLayer.md`。

---

## 一、开关与位置

| 项 | 内容 |
|:--|:--|
| 系统 | `EditorShadowDirectDiagSystem`（注册于 `RenderPhase::PrePass`，`alwaysRun`） |
| 文件 | `Editor/EditorLib/Core/Systems/EditorRenderCullingSystem.cpp` |
| 开关 | 该块内的 `constexpr bool kShadowDirectDiagEnabled = true;` → 置 `false` 即停用 |
| 对象上限 | `kMaxDiagObjects = 16` |
| 绘制路径 | `ShadowRenderer::BeginOffscreen` → `DrawInstanced`（每物体一次）→ `EndOffscreen` |

## 四、本模式做什么 / 不做什么

- **做**：清阴影图（`BeginOffscreen` 内 `ClearDepthStencilView`，远值 0）→ 绑 DSV、PSO、根签名、光源 CB →
  逐物体 `DrawIndexedInstanced`（`instanceCount = 1`，实例缓冲是自建的 `UPLOAD` 资源，`World` 来自
  `StaticComponent::cachedWorld`（静态）或 `TransformComponent::GetMatrix()`（动态））→ 对称屏障 → 提交到 `PrePass` →
  `LightManager::SetHasShadow(true)` 让光照开始采样。
- **不做**：不绑 `t13 gShadowAppend`、不绑 `b4 CullParamsL2c`（直绘 VS 不需要）；不做视锥/遮挡筛选；
  不做子网格拆分（整几何一次画完——阴影图只关心深度，与材质无关）。

## 六、切回间接模式

1. 把 `kShadowDirectDiagEnabled` 置 `false`（停用诊断系统）；
2. 恢复同文件下方被注释的 `EditorShadowRenderSystem`（按 `BindlessMerge_Snapshot §十三` 的无桶命令缓冲流程重写接线，
   `ExecuteIndirect` 走 `gDrawCommands` 共槽）；
3. 注意：本诊断模式会调用 `SetHasShadow(true)`；回退时若不想让光照采样，需显式 `SetHasShadow(false)`。

## 七、验证记录

- `Shaders/Shadow.hlsl` 的 `DirShadowVS`（直绘路径）：`fxc /T vs_5_1` **通过**；
- PSO `DSVFormat = D32_FLOAT` 与 `LightManager::CreateShadowMapForDirectionalLight` 创建的阴影图格式**一致**；
- 规则 26：所有 `early-return` 均在 `AcquireAllocator` 之前；
- 规则 10：`COMMON → DEPTH_WRITE → COMMON` 对称屏障；
- 规则 17：DSV 句柄取用显式 `HeapTag::EditorViewport`（编辑器多堆模式）。

---

## 八、2026-12-02 第二轮收敛（阴影图确实错误之后的定位准备）

### 8.1 本轮改动

| 项 | 内容 |
|:--|:--|
| **阴影相机固定** | `LightManager::ComputeDirShadowMatrix` 新增 `kShadowFollowMainCamera = false`：**默认固定中心**（`m_shadowCenter`，未设置时=世界原点，盒半宽 `SHADOW_DISTANCE=300`）。取证：`SetShadowCenter` 全仓无调用者 → `m_shadowCenterSet` 恒 false → 此前**一直走"跟随主相机"分支**，盒中心随 `mainCamera.Position` 每帧平移，阴影贴图内容随相机变化，无法与理论值做静态对照 |
| **光照收敛** | 环境光强度 `1.0 → 0.20`、直射光 `2.5 → 8.0 → 4.0`、太阳俯角 `45° → 50°`（quat `[0.42261826,0,0,0.90630779]`）：影子可见但不过强，避免强对比掩盖 acne |
| **最小场景** | 新增 `Content/Scenes/shadow_diag.scene.json`（4 实体）：`Sun`（方向光 castsShadow=1，int4.0）+ `Ground`（20×1×20 接收面，`castsShadow=false`）+ `Caster_A`（2³ @(-3,1,-2)，Checker 纹理）+ `Caster_B`（1.5³ @(3,0.75,2)） |
| **关键量日志** | `ComputeDirShadowMatrix` 每 120 帧打印 `[ShadowDiag]`：方向 / 中心 / halfRange / `l,r,b,t` / `n,f` / size / bias / normalBias + `LightViewProj` 四行 |

### 8.2 `[ShadowDiag]` 判读

- `center` 必须恒为 `(0.0,0.0,0.0)`：若随相机移动，说明仍在跟随分支（开关没生效）；
- `l/r/b/t` 应为 `±halfRange` 量级（当前 ±300 附近，经 texel 对齐微调）；
- `n/f`：Reversed-Z 下投影把近→1、远→0；若 `f - n` 过小（被压平）→ 阴影全黑或全白；
- `LightViewProj` 第 0/1 行含 `1/(r-l)`、`1/(t-b)` 缩放；第 2 行是 z 映射；第 3 行是平移+`1/(-n)` 项。

## 九、2026-12-02 第三轮：从导出数据定位到的真正根因（StaticComponent 未初始化）

### 9.1 决定性证据

用户导出两样东西到下载目录：

| 导出 | 观测 |
|:--|:--|
| `阴影图.png`（2048²，RGBA8，R=G=B） | **只有两个主值**：`255` 占 **75.20%**、`127` 占 **24.64%**，**没有任何 0**；两者边界是一条 **45° 斜线**（ASCII 下采样可见） |
| `ShadowDirectDiag_InstanceData.csv` | `Element 0` 的 **World 16 个分量全为 `-1.07374E+08`**，**WorldInvTranspose 全为 `NaN`** |

**解读**：`255/127` 不是"两个方块"的轮廓，而是**一个被放大到 1e8 量级的三角面**填满整张阴影图；
`WorldInvTranspose = NaN` 只可能来自 `XMMatrixInverse(垃圾矩阵)` —— 即**实例 World 矩阵本身就是脏的**。

### 9.2 根因链

1. `ECS::StaticComponent`（`Engine/ECS/Core/Components/Misc.h`）里：
   ```cpp
   bool worldDirty = true;
   DirectX::XMFLOAT4X4 cachedWorld;              // ← 没有初值！XMFLOAT4X4 默认构造不初始化
   DirectX::XMFLOAT4X4 cachedWorldInvTranspose;
   ```
2. `SceneConstructor` 创建静态实体时是先 `ECS::StaticComponent sc;`（默认初始化 → **未定义内容**），
   **只有** 在场景提供 `precomputed` 实例数据、且 `persistentId` 命中时，才会 `memcpy` 写入 `cachedWorld`
   并把 `worldDirty = false`；否则 `worldDirty` 恒为 `true`，`cachedWorld` 保持垃圾值。
3. `OpaqueRenderItemBuilder` 的读法是**正确的**：`entityStatic = staticComp && !staticComp->worldDirty`
   （脏时改用 `TransformComponent::GetMatrix()`）。
4. **本诊断的直绘路径漏了这个判定**，无条件 `o.world = sc->cachedWorld` → 把垃圾矩阵写进实例缓冲 →
   阴影 VS 用它变换顶点 → 几何被放大 1e8 倍 → 阴影图被巨大三角面占满 → 主通道阴影全错。

结论：**这不是反向 Z 问题，也不是剔除问题**，是"缓存矩阵未烘焙 + 使用方漏判 `worldDirty`"。

### 9.3 修复

| 位置 | 修复 |
|:--|:--|
| `Editor/EditorLib/Core/Systems/EditorRenderCullingSystem.cpp` | 直绘诊断改为与 Builder 同一语义：`if (sc && !sc->worldDirty) 用 cachedWorld；否则 tc->GetMatrix()` |
| `Engine/ECS/Core/Components/Misc.h` | `cachedWorld` / `cachedWorldInvTranspose` **默认给单位矩阵**：即便将来再有使用方漏判 `worldDirty`，最坏也只是"物体在原点"，不会再出现 1e8 缩放/NaN |

### 9.4 下一轮验证预期

重建后重新导出同样两样数据：

- `ShadowDirectDiag_InstanceData.csv`：`World` 的平移列应为**各实体真实坐标**
  （`shadow_diag` 场景：`Caster_A = (-3,1,-2)`、`Caster_B = (3,0.75,2)`），**不应出现 1e8 / NaN**；
- `阴影图.png`：应为 **黑色为主（清屏远值 0）+ 两个方块亮度不同的矩形轮廓**（不再是斜线占半张图）。

---

## 十、2026-12-02 第四轮：阴影正交盒按场景实体范围自动收紧（"投影面太大"）

### 10.1 问题

阴影图已有内容，但**覆盖范围过大**：固定半宽 300 → 正交盒 600×600 摊到 2048² 贴图上，
**texel ≈ 0.293 世界单位**。2×2 的立方体在阴影图里只有约 7 texel 宽，阴影边缘必然糊、
低分辨率感明显——这就是"投影面太大"的数值解释。

### 10.2 改动

| 位置 | 内容 |
|:--|:--|
| `LightManager.h` | 新增 `SetShadowDistance(float)`（钳制 [1,3000]）/ `GetShadowDistance()` / `GetShadowCenter()` + 成员 `m_shadowDistance = 300.0f` |
| `LightManager.cpp` | `ComputeDirShadowMatrix` 里 `SHADOW_DISTANCE` 改为读 `m_shadowDistance`；`MAX_RANGE = max(600, distance*2)` 随盒宽自适应（补 `<algorithm>`） |
| `SpatialHashGrid.h` | 新增 `GetWorldCenter()/GetWorldSize()/HasWorldBounds()`——暴露 SceneConstructor 已推导好的场景世界范围（含 1.2 余量） |
| `EditorRenderCullingSystem.cpp` | `EditorShadowDirectDiagSystem` 内 **auto-fit**：`halfRange = worldSize * 0.575`，钳到 `[20, 300]`；`SetShadowCenter(center)` + `SetShadowDistance(halfRange)`；一次性日志 `[ShadowFit]` 打印 center / worldSize / halfRange / texel |

时序说明：本系统在 `PrePass`，而阴影矩阵由 `LightManager` 每帧重建 → 收紧结果**从下一帧生效**
（静态场景无感；首帧日志里的 `[ShadowDiag] halfRange` 可能仍是旧值，属正常）。

### 10.3 预期数值

| 场景 | 实体位置跨度 | worldSize | halfRange | texel（世界单位） | 相对原来 |
|:--|:--|:--|:--|:--|:--|
| `shadow_diag`（Sun y=15 抬高了 y 跨度） | x 6 / y 15.5 / z 4 | 18.6 | 钳到 **20** | **0.0195** | ≈15× 精细 |
| `shadow_test`（立方体 ±15） | 30 | 36 | 20.7 | 0.0202 | ≈14.5× 精细 |

> 若觉得仍偏宽：`SetShadowDistance` 的下限钳制 20 可按场景下调（`shadow_diag` 的实体只占
> x±3 / z±2，半宽 20 主要是为了兜住 20×20 地面）；也可在 auto-fit 里**排除光源实体**
> （Sun 的 y=15 会把 worldSize 抬高）。

### 10.4 采样侧验证（收紧后）

1. 重导阴影图：应为**黑色为主（清屏 0）+ 两块立方体轮廓**，2 单位立方体约占 100 texel 宽（原约 7）；
2. RenderDoc 光照 Pass：取地面已知点（如 `(-3, 0, -2)`）手算 `LightViewProj` → uv，
   该 uv 在阴影图上应落在**立方体轮廓内**（即被遮挡）；若 UV 横向/纵向整体翻转 → 检查 `1-y` 翻转；
3. 若轮廓对但画面阴影整体平移 → 矩阵传递（`cbDirShadow`）与采样侧不一致，用 `[ShadowDiag] LightViewProj` 逐项比对。

---

## 十一、2026-12-02 间接绘制可行性评估（阴影）

> 背景：直绘阴影链路已验证可用（RenderDoc + 运行时视觉），下一步评估"GPU 剔除 → 间接绘制"的阴影路径。

### 11.1 现成可用的基础设施

| 环节 | 现状 |
|:--|:--|
| 阶段一剔除 CS | `InstanceCulling.cs.hlsl`：多视口循环（`gViewCount`/`ViewFrustumData.planes`）、`gCullTask==1` 阴影分支（光源视锥球测试 + `castsShadow` 过滤）、HZB 仅主视口 |
| 阶段二/三 | `InstanceCullPrefixSum.cs.hlsl` + `InstanceCullCompact.cs.hlsl`：回填 `gGroupCounts → instanceCount`、`gGroupOffsets → startInst`；产出紧凑实例列表与 **56B 命令**（`VBView 16 + IBView 16 + startInst 4 + DrawIndexedArgs 20`） |
| 编辑器侧 | 已在 `Dispatch` 相位逐光源发 `cullTask=1` dispatch |
| ShadowRenderer | 间接 PSO（`DirShadowVS_Indirect`）、间接命令签名、`DrawInstancedGBufferIndirect` → `ExecuteIndirect` 入口齐备 |

### 11.2 三处不匹配（阻塞点，按严重程度）

| # | 问题 | 证据 | 后果 |
|:--|:--|:--|:--|
| 1（结构性） | **命令/计数不分视口** | `gGroupCounts[cmdGlobalIndex]` 单计数器、`gDrawCommands[groupId]` 单段；`gVisibleList` 虽带 `visibleMask`，前缀和/紧凑仍按单视口消费 | 阴影 dispatch 与主视口 dispatch 写同一段 → 互相覆盖，两者不能同帧共存 |
| 2 | **命令签名布局不匹配** | `ShadowRenderer::CreateIndirectCommandSignature` = `DRAW_INDEXED` **20B** + `pRootSignature = nullptr`；管线命令 = **56B**（含 VBV/IBV/CONSTANT） | `ExecuteIndirect` 按 20B 步长解析 56B → 参数错位 |
| 3 | **阴影间接 VS 是旧桶模型** | `DirShadowVS_Indirect` 读 `gShadowAppend[gBucketBase + instanceID]`；管线只产出 `gCompactInstanceList[gStartInstance + instanceID]`；旧 API（`GetShadowAppend/GetBucketOffset/GetShadowIndirectArgs/kMaxSubMeshRanges/GetShadowBucketItems/ExecuteIndirect(geometryHandle,…)`）**全部已删除** | 读不到实例数据 → 全零/越界，只能重写不能复位 |

### 11.3 与既有文档的关系

- `S7_ShadowCulling.md` 的 2026-08-27 定案已确立多视口数据模型（`gViewMask` 32 位掩码 + `ViewFrustumData` 每视口数组 + `CullParams` 瘦身），2026-11-02 定案修订把 dispatch 改为**每视口一次（A1）**——代码现状与 A1 一致；
- 但同文第 20 行已明确列出 **⏭ 待实施：Step 2（每视口输出：计数/前缀和/回填）、Step 3（阴影图 + 阴影 pass 渲染）**。
- 即：上文阻塞点 1 与文档的 Step 2 **是同一件事**，不是新问题。
- `ShadowRender_Rollback_Snapshot_20261102.md` 记录了上一轮失败教训（单视口 UAV `NumElements`、单视口段容量 → 越界/TDR、`EndOffscreen` 空实现不恢复状态），重做时须先补齐。

### 11.4 两条推进路径

| 路径 | 内容 | 适用 |
|:--|:--|:--|
| **A 单视口替代验证** | 该帧只跑阴影视口（`cullTask=1`）的完整三阶段 + 56B 命令 + 阴影 PSO + `ExecuteIndirect`；主视口当帧继续直接绘制 | 用最小代价验证"阴影间接链路"成立；不碰分段 |
| **B 按视口分段（文档 Step 2+3）** | `gGroupCounts/gDrawCommands/紧凑实例段` 按视口分段，主视口与阴影视口同帧各自间接绘制 | 回到"两者都间接绘制"的正轨；成本最高 |

**结论**：间接绘制**可行但非开关级**——需先解决阻塞点 2/3（机械对齐）与 1（分段，即文档 Step 2）。

---

## 十二、2026-12-02 路径 A 实施：阴影间接绘制（单视口替代验证）

> 决策：用户选定 **路径 A**（先用最小改动验证"阴影间接绘制"链路是否成立，不碰命令/计数分段）。

### 12.1 四处改动

| # | 文件 | 改动 |
|:--|:--|:--|
| 1 | `Shaders/Shadow.hlsl` | `DirShadowVS_Indirect` 从旧桶模型（`gShadowAppend[gBucketBase+instanceID]`）迁到无桶流程：**`gInstanceData[gStartInstance + instanceID].World`**；新增 `uint gStartInstance : register(b5)`；旧 `gShadowAppend(t13)` 声明退役（保留根签名 slot 4 但不使用）；`DirShadowVS`（直绘路径）不变 |
| 2 | `Engine/Renderer/Pipeline/ShadowRenderer.cpp` | 根签名加 **slot 6 = `InitAsConstants(1, 5)`（b5 gStartInstance）**；`CreateIndirectCommandSignature` 从"20B DRAW_INDEXED + nullptr 根签名"改为 **56B 四参数**（VBV 16 + IBV 16 + CONSTANT→slot6 4 + DRAW_INDEXED 20），并传 `m_rootSignature`；`BeginOffscreen` 按开关选 `m_indirectPSO` / `m_pso` |
| 3 | `Engine/Renderer/Pipeline/ShadowRenderer.h` | `SetUseIndirectPipeline(bool)` / `IsUsingIndirectPipeline()` + 成员 `m_useIndirectPSO` |
| 4 | `Editor/EditorLib/Core/Systems/EditorRenderCullingSystem.cpp` | 新增开关 **`kShadowUseIndirectDraw`**；Indirect 分支：从 `CullingLayer::CurrentCtx()` 取 `drawCommandsUAVRes`/`drawCommandsUAVAddr`/`compactInstanceDataAddr` → 绑 t12（slot 2）→ `UNORDERED_ACCESS ⇄ INDIRECT_ARGUMENT` 对称屏障 → `DrawInstancedGBufferIndirect(segOff, cmdCount)`；Direct 分支（逐物体 `DrawInstanced`）保留作为 A/B 对照 |

### 12.2 验证

- `fxc /T vs_5_1`：`DirShadowVS` 与 `DirShadowVS_Indirect` 均通过；
- `CullingPassContext` 字段核实：`drawCommandsUAVAddr` / `drawCommandsUAVRes` / `compactInstanceDataAddr` 均存在；
- 命令签名与主视口 `OpaqueIndirectCommand` 完全同构（56B），因此可**直接消费同一份命令流**。

### 12.3 路径 A 的已知边界（下一阶段要解决）

1. **剔除结果归属主视口**：路径 A 消费的是主视口那次 dispatch 产出的命令流，阴影 pass 得到的是"主视口可见 ∩ castsShadow"的实例，**不是光源视锥剔除结果**——这是"单视口替代"的语义代价，仅用于验证链路；
2. **逐光源 shadow dispatch 仍在运行**（`EditorRenderCullingSystem.cpp` 的光源循环，`cullTask=1`），它与主视口 dispatch 写同一 `gGroupCounts`/`gDrawCommands` → 命令流实际反映"最后一次 dispatch"的结果；要得到真正的光源视锥剔除 + 主视口共用，必须做文档 Step 2（按视口分段）；
3. **t12 绑 0 是硬故障**：`compactInstanceDataAddr == 0`（本帧未分配）时必须跳过 ExecuteIndirect，代码已加守卫；空批次帧属正常。

### 12.4 切换方式

| 目标 | 操作 |
|:--|:--|
| 直绘（已验证可用） | `kShadowUseIndirectDraw = false` |
| 间接（本轮验证） | `kShadowUseIndirectDraw = true`（默认），日志出现 `[ShadowDirectDiag] 间接模式：ExecuteIndirect cmds=… segOff=… compactAddr=…` |
| 完全停用诊断 | `kShadowDirectDiagEnabled = false` |

### 12.5 判读

- 日志出现 `间接模式：ExecuteIndirect …` 且画面阴影与直绘模式**形状一致** → 间接链路成立；
- 若阴影全无：先看是否打了 `间接模式跳过绘制`（守卫命中），再查 `cmds=0`（命令流为空）或 `compactAddr=0`；
- 若阴影错位/错乱：优先查 t12 绑定（必须紧凑列表段，不能是源实例段）与 const 参数是否写到 slot 6。

---

## 十三、2026-12-02 Step 2 实施：多视口输出分段（替代路径 A 的混合消费）

> 起因：路径 A（阴影消费主视口命令流）视觉可行但**长期运行不安全**（设备丢失 `hr=0x887A0005`，
> 见上文 §十二）。改为标准方式：每个视口各自产出计数/前缀和/命令/紧凑实例。

### 13.1 改动清单

| 层 | 文件 | 改动 |
|:--|:--|:--|
| CS 阶段一 | `InstanceCulling.cs.hlsl` | 计数改为**按掩码逐位**：`InterlockedAdd(gGroupCounts[v * gBatchCount + cmd])`；掩码位号即视口索引（`viewBit = 1u << 索引`）；`gVisibleList` 仍一条/实例（带掩码） |
| CS 阶段二 | `InstanceCullPrefixSum.cs.hlsl` | 外层加视口循环：每视口独立前缀和 + 清 `gGroupAtomic[v*B+g]` |
| CS 阶段三 | `InstanceCullCompact.cs.hlsl` | 按掩码逐位拷贝到**各视口紧凑区段**：`slot = v*viewStride + offsets[idx] + 组内原子`；命令回填同样按 `v*B+组`，`startInst` 改为**绝对下标**（含视口区段基址）；`viewStride = gInstanceCount` |
| 资源 | `CullingResourceManager.h/.cpp` | 新增 `kMaxCullingViews = 2`（主视口 + 1 阴影视口）；`CreateUAVs` 的组计数/偏移/原子 ×V；`UploadSRVs` 的 `drawCommandsUAV`/`compactInstanceData` 元素数 ×V |
| 上下文 | `CullingRenderer.h` | `CullingPassContext` 加 `viewCount`/`batchCount` |
| CPU | `CullingLayer.cpp` | `Upload` 把输出视口数钳到 `kMaxCullingViews`（超限一次性 Error 日志）；写 `m_currentCtx.viewCount/batchCount` |
| 命令模板 | `CullingRenderer.cpp` | `BeginFrame` 把**单视口模板**重复拷贝到每个视口段（不引入每帧新分配） |
| 段分配 | `EditorRenderBuilderSystems.cpp` | `DrawCommandsUAV` / `CompactInstanceData` 段尺寸 ×V（模板 `DrawCommands` 保持单视口） |
| 消费端 | `EditorRenderCullingSystem.cpp` | 主视口用 view0（不变）；阴影 pass 取 **view1**：命令偏移 `1 × batchCount × 56B`、紧凑段偏移 `1 × cullDataCount × sizeof(InstanceData)`；越界/对齐守卫改为对**偏移后**地址判断 |

### 13.2 验证

- `fxc /T cs_5_1`：`InstanceCulling` / `InstanceCullPrefixSum` / `InstanceCullCompact` **全部通过**；
- 命名空间修正：`CullingResourceManager` 属 `DX12Engine::CullingLayer`（不是 `Resource`），5 处引用已改；
- V=1 时索引退化为原语义（`0*B+cmd`、`0*N+slot`），单视口行为不变。

### 13.3 运行判读

| 观察 | 预期 |
|:--|:--|
| `[CullingLayer][Diag]` | `gViewCount` 与 `viewFrustums` 一致（当前 2：主视口 + 方向光） |
| `[ShadowDirectDiag] 间接模式` | `segOff` 应为基址 + `1×B×56`；`compactAddr` = 基址 + `N×160` |
| 画面 | 主视口与阴影各自独立：不再出现"阴影剔除影响不透明绘制"（命令流不再共槽） |
| 若出现 `viewCount=… 超过 kMaxCullingViews=2` | 场景注册了 >2 个视锥：提高 `kMaxCullingViews` **并同步把 `frame_resource.json` 的 DrawCommandsUAV / CompactInstanceData 段尺寸口径调大** |

### 13.4 仍未做（下一步）

1. `viewBit → 视口索引` 目前依赖"编辑器按 key 顺序注册"这一约定（主视口 key=0、第一个光源 key=1）；多光源时应改为按 `ViewFrustumData` 注册顺序显式映射；
2. 紧凑段按 `N`（CullData 条数）分区，N 大时内存 = `V × N × 160B`；后续可改成按实际可见数动态分区；
3. `kMaxCullingViews = 2` 是当前实测形态（主视口 + 方向光）的最小集合。

---

## 十四、2026-12-02 长跑渐进出错 / 首帧异常 / #921 的归因与修复

> 用户观察：①阴影采样结果**长时间运行后才逐渐出错**；②首帧阴影图像是被别的渲染器用了；
> ③`TAA_History0` 报 `#921 OBJECT_DELETED_WHILE_STILL_IN_USE`；④帧率下降但 VCO2022 未见内存持续增长。

### 14.1 归因排序（按可能性）

| # | 变动点 | 机理 | 对应症状 | 状态 |
|:--|:--|:--|:--|:--|
| **1** | 紧凑实例**分区步长口径错位** | 着色器阶段三用 `viewStride = gInstanceCount`（= **CullData 条数**，`params.instanceCount` 来自 `m_frameCullData.size()`），而 builder 按 **合并实例数 `total`** 分配段（`total × 160 × V`）。两者实测不等（City：CullData 2012 vs 合并 1991）→ 视口 1 的区段起点 `1×2012` 已越过按 `1991×2` 分配的段尾 → **写穿相邻环形段** → 逐帧累积污染 | **渐进出错**（最匹配）、帧率波动、偶发资源异常 | ✅ 已修（分配取 `max(total, CullData 条数)` 作 stride） |
| **2** | 首帧命令**只按 viewCount 拷贝段** | `CullingRenderer::BeginFrame` 原先 `copyViews = ctx.viewCount`；首帧视锥尚未注册完 → viewCount=1 → 视口 1 段保留环形缓冲**上一轮/其他资源**的陈旧命令 | **首帧阴影图内容像是别人的** | ✅ 已修（无条件拷满 `kMaxCullingViews` 段） |
| **3** | TAA 历史**立即释放** | `EnsureHistory` 尺寸变化时直接 `ReleaseHistory()` 把 `TAA_History0/1` Reset，而已录制/已提交的命令列表仍引用 → `#921` | RenderDoc 附挂 / 窗口缩放时报警与实际不稳定性 | ✅ 已修（退役 + 完成 fence 延迟释放 + 同尺寸不重建） |
| 4 | `kMaxCullingViews=2` × 帧段扩容口径 | `frame_resource` 的 `allowExpand` 按"本次请求量"增长；请求量已 ×V，但视口数变化会改变每帧请求量与段内布局 | 光源增减时**一次性**段错位（非渐进） | ⏳ 观察项 |
| 5 | `viewBit → 视口索引` 依赖注册顺序 | 视锥按 key 顺序注册（主视口 0、方向光 1）；光源增删会换位 | 某帧阴影取错段（突变） | ⏳ 后续按注册顺序显式映射 |
| 6 | 阴影 pass `EndOffscreen` 为空实现 | 不恢复 RT/视口/裁剪；后续 pass 若假设上继承状态会画进阴影图 | 首帧/首 pass 异常（理论上） | ⏳ 现有 pass 均自绑 RT+viewport，暂不触发 |

### 14.2 为什么"内存没一直涨"

症状是**环形缓冲段被越界写污染**（写入落在别的段的合法范围内），不是分配不释放；因此 VCO2022 看到的是内存平台而非爬升，但画面会逐帧变坏。这与"渐进出错 + 帧率波动 + 内存不涨"三者完全吻合。

### 14.3 已落地的修复

1. `EditorRenderBuilderSystems.cpp`：紧凑段分配步长改为 `max(total, m_frameCullData.size())`，与着色器 `viewStride` 口径一致；
2. `CullingRenderer.cpp`：`BeginFrame` 无论 `viewCount` 多少都拷满 `kMaxCullingViews` 段，消除首帧陈旧命令；
3. `TaaManager.h/.cpp`：历史纹理改为**退役 + 延迟释放**（描述符槽即时回收、资源等完成 fence 越过退役点后释放），`ReleaseHistory` 为关停路径彻底清理。

### 14.4 若长跑仍出错，下一步查这三项

1. `[FrameSync][Diag]` 的 `CullData seg / DrawCommandsUAV seg / CompactInstanceData seg` 三段偏移是否随帧单调推进且**不重叠**（重叠=环形段越界）；
2. `frame_resource.json` 中 `DrawCommandsUAV`(32MB) / `CompactInstanceData`(16MB) 的 `maxSize`(256MB) 是否够 `V×` 请求量长期推进（不够会触发扩容重建，期间若仍有命令列表引用旧资源 → 类似 #921）；
3. 阴影 pass 与不透明 pass 对 `DrawCommandsUAV` 的状态转换是否各自成对（`UNORDERED_ACCESS ⇄ INDIRECT_ARGUMENT`）。

---

## 十六、2026-12-02 环形缓冲回收修复 + 首帧"阴影图被画到主视口"的时序结论

### 16.1 环形缓冲：只有 WaterManager 缺回收（前提纠正）

| 管理器 | 缓冲 | Reclaim 现状 |
|:--|:--|:--|
| `LightManager` | 5 个（light / shadowSample / dirShadow / spotShadow / pointShadow） | **本就都调用了** `Reclaim(completedFence)`（`LightManager.cpp:250-254`） |
| `WaterManager` | 1 个 `WaterManager_Buffer`（自管，见 `AllocatorAndEnttFixes.md:92`） | **完全没有 Reclaim** → `tail` 恒 0 |

失效链（与 `InstanceCulling_MemoryGrowth_TDR_Snapshot_20260808.md` §2.1「每帧分配 + 回收失效 → 扩容翻倍」同款）：

```
64B/帧只进不出 → 64KB 环 ~17s 撑满（日志 18:42:03 首次报错）
  → 失败分支把环翻倍重建（日志 65536 → 131072，正是历史"扩充上限"的勉强处理）
  → 再过 ~35s 又满
  → AllocateUpload 返回 0 → 水面 pass 以 CBV 地址 0 绑定 → GPU 读地址 0 → DEVICE_REMOVED(0x887A0005)
```

**修复（`WaterManager.h/.cpp` + 调用点 + 消费端）**：
1. `UpdateAndUpload(uint64_t fence, uint64_t completedFence)` —— 新增 completedFence；
2. 分配前 `m_waterBuffer.Reclaim(completedFence)`，失败再回收重试一次；
3. 仍失败才扩容，**硬上限 `WATER_BUFFER_MAX_SIZE = 1MB`**（对齐 `Frame.md` 的有界增长策略，杜绝 ×2 无上限膨胀）；
4. 彻底失败打一次性 Error（含 fence/completedFence/ringSize/allocated），地址保持 0；
5. 调用点 `Editor.cpp:724` 传 `GetCompletedFence()`；
6. 消费端 `EditorRenderPipelineSystems.cpp` 水面 pass：`waterCBAddr == 0` 时**跳过绘制**（绝不绑地址 0）。

### 16.2 首帧"把阴影图画到主视口"：状态继承不是原因，是显示路径的描述符

**时序事实（已核对）**：
- `RegisterEditorCullingSystem()` 在 `Editor.cpp:414` 注册（含 PrePass 的 `EditorShadowDirectDiagSystem`），
  `m_viewport->Initialize()` 在 `506` 才执行（内部注册 `EditorViewportClearSystem`，同为 PrePass）→
  **阴影 pass 先跑**；
- 阴影 pass 的 `BeginOffscreen` 只绑 DSV（`OMSetRenderTargets(0, nullptr, ...)`）+ 2048 视口，`EndOffscreen` 是空实现；
- 但紧随其后的 `EditorViewportClearSystem` 自己设置 `RSSetViewports / RSSetScissorRects / OMSetRenderTargets` 并清屏，
  **把状态全部复位** → 后续 pass 不会继承阴影 pass 的视口/RT。**所以"画到主视口"不是状态继承。**

**真正的机理（首帧描述符）**：`EditorViewport::AllocateOutputSRV()` 原顺序是
"先 `AllocateSrvDescriptor` 分配 GPU 描述符槽 → 再取 `sceneColor`"。首帧 `sceneColor` 尚未创建时它只打一条 Error 就 return：
**槽位已分配、SRV 未写入、`m_outputSRV` 保留旧值** → ImGui 视口显示采到这个 **stale 描述符**
（同堆里可能是阴影图 SRV），表现即"首帧把阴影图给画出来了"。次帧 sceneColor 就绪后被覆盖写入，于是恢复正常。

**修复**：
1. `AllocateOutputSRV`：**先校验 displayRes/sceneColor 存在，再分配槽位写 SRV**；分配失败清空 `m_srvCpu/m_srvGpu/m_outputSRV`；
2. `EditorLayout::SetViewportSRV`：忽略 `ptr == 0` 的空句柄，保留上一有效值（避免以描述符 0 绘制）。

### 16.3 若首帧仍显示阴影图，下一步查

1. RenderDoc 抓首帧：ImGui 绘制时 `PS` 的 SRV 描述符地址 vs 阴影图 SRV 地址（`LightManager::GetShadowMapSRV()`）是否同一槽位；
2. 若同一槽位 → 检查两者是否被误分到同一 `PartitionType`（阴影图应在 `PartitionType::Shadow`，视口输出在 DebugUI 自己的 SRV 堆）；
3. 若不同槽位而画面仍错 → 再查 `EditorViewport::CreateLdrOutput` 的首帧时序（LDR 靶未建时回退 sceneColor 的警告）。

---

## 十七、2026-12-02 阴影单独逐帧劣化：生命周期结论 + 针对性日志

> **状态（2026-12-03）：✅ 已定案**——本节"待新日志验证的两个方向"（多视口分段口径漂移 /
> 帧变慢导致环段复用）**均不是根因**。真正根因是着色器：`Shadow.hlsl` 的
> `uint gStartInstance : register(b5);` 写成裸全局 → fxc 编进 `$Globals`（绑定 **b0**）→
> 命令签名/根常量写的 b5/b2 值着色器读不到 → 用垃圾偏移索引紧凑实例列表 → 每批画错实例，
> 而紧凑列表原子顺序逐帧不同 → **逐帧劣化/频闪**。修法为显式 `cbuffer ... : register(bN)`，
> 详见 `BugFix_ShadowBuilderSegment_20261203.md` §3.6 与 `.atomcode.md` 规则 32；
> 待办 `../todos/ShadowFlicker_Resource_Todo.md` 已随之关闭。

> 现象（19:05:47→19:06:43 日志）：**不透明绘制正常，只有阴影随帧率下降而崩坏**，最终卡死。
> 帧率量化：49.8 → 46.1 → 39.7 → 35.6 → 34.4 → 32.4 → **29.9** → 27.6 → 27.0 → 23.7 → 23.2 FPS（跌破 30 的时刻与"阴影开始崩坏"吻合）。
> 该次日志中 `0x887A0005` / `回绕空间不足` / `Allocate 失败` / `OBJECT_DELETED` **均为 0**，日志在冻结处直接截断（异步未 flush）。

### 17.1 阴影图生命周期结论（已排除"每帧重建"）

| 事实 | 证据 |
|:--|:--|
| `CreateShadowMapForDirectionalLight` 内部会"释放旧资源 → 新建"，但**调用条件**是 `!HasShadow(Directional)` | 我们的诊断系统只在 `!lightMgr.HasShadow(...)` 时调用；`HasShadow` 要求 `m_dirShadow.isValid` 且存在 `CastShadow>0.5` 的方向光 |
| `SetHasShadow` **不释放**影图（只置标志 + `m_lightDirty`） | `LightManager.cpp:338-345` |
| `ReleaseShadowMap` 只由 `Clear()`（场景切换：`EditorSceneManager.cpp:1113` / `RenderScene.cpp:18`）与"重建前释放"触发，**不在每帧路径** | grep 触发点 |
| 剔除回读稳定（`visible=37 sumCounts=35/36/37 cmds=11`）、`gViewCount=2` 稳定、HZB 描述符句柄跨帧不变 | 19:05 日志实测 |

⇒ **不是"影图每帧重建"**，也不是分配失败/描述符泄漏。

### 17.2 新加的阴影路径日志（三类）

| # | 日志 | 位置 | 频率 | 内容 |
|:--|:--|:--|:--|:--|
| 1 | `[LightManager] 方向光阴影图创建` | `CreateShadowMapForDirectionalLight` 成功处 | 每次创建 | light / res / **dsvSlot / srvSlot** / **depth 资源指针** / fence |
| 2 | `[LightManager] 方向光阴影图释放` | `ReleaseShadowMap(DirShadowResources&)` 入口 | 每次释放 | res / dsvSlot / srvSlot / fence |
| 3 | `[ShadowPass][Diag] shadowRes=…` | 诊断系统（取到 `shadowRes` 之后） | **节流 120 帧** | 影图尺寸 / dsvSlot / srvSlot / `shadowCBV` / `depth` 指针 / `views` / `batch` / `cullData` / `cmds` / `drawCmds` 地址 / `compact` 地址 / `viewCmdOff` |

### 17.3 判读方法（按症状对应）

| 观察 | 结论 |
|:--|:--|
| "创建"与"释放"日志在长跑中**反复成对**出现 | 影图在被反复重建 → 查 `HasShadow` 为何变 false / 是否有 `Clear()` 被误调 |
| `[ShadowPass][Diag]` 的 `views / batch / cullData` **逐帧漂移** | 多视口分段口径不稳定 → `viewCmdOff` 随之漂移，阴影会读到别的段的命令（与"阴影单独劣化"高度吻合） |
| `drawCmds / compact` 地址**逐帧递增到接近环容量又回绕** | 环深度不够（帧变慢时被复用）；此时阴影命令流会被下一帧覆盖 |
| `shadowCBV` 地址**每帧变化但指向旧段** | 光源常量环回绕滞后，`ShadowRenderer` 的 `b1` 读到过期矩阵 |
| 以上全部稳定，阴影仍坏 | 与 CPU 侧参数无关 → 转查 GPU 侧：阴影 pass 的实际绘制数（`ExecuteIndirect` 的 cmdCount 与实例数）、以及 `gShadowAppend`/紧凑列表是否越界 |

### 17.4 当前结论

1. 已排除：分配失败、设备丢失（本次）、影图每帧重建、描述符泄漏、剔除判定异常；
2. 待新日志验证的两个方向：**(a) 多视口分段口径逐帧漂移**、**(b) 帧变慢导致环段复用**；
3. 建议下一次运行后，把 `[ShadowPass][Diag]` 与 `[RingBuffer] Allocate 成功` 的地址/偏移按时间对齐看——阴影"崩坏"发生的那几帧，这两者是否同时出现跳变。

---

## 二十四、2026-12-02 决定：放弃"共用同一命令资源的不同段"模式（阴影退回直绘）

> **状态（2026-12-03）：本节结论已被取代，保留作历史。**
> 阴影现已**回归间接绘制**，但走的不是本节评估过的"共用同一命令资源的不同段"，而是
> **每视口独立资源**（`ViewRegistry` 的 `DrawCommandsUAV_V{v}` / `CompactInstanceData_V{v}`，
> 见 `../todos/MultiViewSegmentation_Plan_20261202.md` 已落地）+ **阴影独立构建器段**
> （`ShadowRenderItemBuilder`：每几何一条整索引区间命令，作为段表第三段）。
> 即"共用段"这一被放弃的形态**没有回到代码里**；阴影现在消费的是光源视口（view1）**自己的**命令流中
> **自己的段**。详见 `BugFix_ShadowBuilderSegment_20261203.md` 与
> `../architecture/culling/S7_ShadowCulling.md`「回归实施（2026-12-03）」。
> 下文 24.2~24.5 的落地改动（`kShadowUseIndirectDraw=false`、`kMaxCullingViews=1` 等）均属**历史状态**。

### 24.1 触发与依据

- 日志（`[LoopHealth]`）：`frame=120 total=16.40 tick=16.38 pre=0.00 tab=0.00 reclaim=0.01 gpuBehind=0`
  → `frame=1680 total=54.03 tick=54.01`。**`reclaim` 仅 0.01ms、`tab/pre` 为 0、`gpuBehind=0`**
  ⇒ 41ms 缺口全在 `Tick()` 内部，与"回收块/缩略图/Tab 切换"无关，也与 GPU 排队无关；
  同时缩略图缓存只在触发预览时存在、场景无 CRUD 不会持续增长（用户指出），进一步排除"内容增长"类解释。
- **用户定案（优先于日志结论）**：共用段手法在**计算与复杂度**上风险显著，且间接绘制本身已足够繁琐
  → **放弃共用模式**，阴影退回已验证稳定的直绘路径。

### 24.2 落地改动

| # | 位置 | 改动 |
|:--|:--|:--|
| 1 | `EditorRenderCullingSystem.cpp` | `constexpr bool kShadowUseIndirectDraw = **false**`：阴影走逐物体 `DrawInstanced` 直绘；间接分支代码保留但默认关闭，注释记录三条历史段坑 |
| 2 | `EditorRenderCullingSystem.cpp` | 间接分支加守卫 **`cullCtx.viewCount > shadowViewIdx`**：容量退回 1 后视口 1 段不存在，任何人把开关打回 true 也不会读越界段 |
| 3 | `CullingResourceManager.h` | `kMaxCullingViews: 2 → **1**`：每帧只拷 1 段命令，`drawCommandsUAV / compactInstanceData / groupCounts/Offsets/Atomic` 不再 ×2 |

### 24.3 影响面

| 面 | 影响 |
|:--|:--|
| 阴影渲染 | 回到直绘（已验证：RenderDoc + 运行时可观察正确阴影）；每帧 ≤16 个投影体直绘 |
| 剔除多视口 | CS 仍保留按视口循环与掩码逻辑（`gGroupCounts[v*B+cmd]`，V=1 时退化为 `[cmd]`），行为与改造前一致 |
| 资源 | 命令/紧凑/组数组容量回到单份；每帧 `BeginFrame` 拷贝从 2 段降为 1 段 |
| 主视口 | 不受影响（仍走自身间接绘制，`ExecuteIndirect` 命令流单段） |

### 24.4 遗留代码（保留、默认不生效）与后续方向

保留：`ShadowRenderer` 的 56B 间接命令签名 / `DirShadowVS_Indirect`（读 `gInstanceData[gStartInstance+instanceID]`）/ `SetUseIndirectPipeline` /
诊断系统的间接分支（含视口段偏移计算）。

后续若要恢复"阴影也走 GPU 剔除 + 间接绘制"，必须**先做 `S7_ShadowCulling.md` 的 Step 2**：
每视口**独立**输出（计数/前缀和/命令/紧凑区段），并按大型引擎实践采用**per-view 命令缓冲**，
而不是"一个缓冲靠偏移分给多视口"——后者的三个已知坑已在
`ShadowRender_Rollback_Snapshot_20261102.md:58-60` 记录。

### 24.5 41ms 缺口的下一步（独立于本决定）

`tick` 内部仍有约 43ms 未被 `cpuMs/postMs/endMs` 覆盖（Tick 起始段 → 渲染段之前）。
下一步在 `FrameDriver::Tick()` 里给该前缀段加计时（当前只测了"渲染段"与"渲染后段"），
即可闭合缺口；这与共用模式无关，属独立的性能问题。
