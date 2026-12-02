# 场景渲染流程（剔除 → 构建 → 分桶 → 渲染器选择 → 绘制）

> 状态：2026-12-02 建档。**本文串起"剔除系统"与"管线层（PipelineLayer）"两端**：
> 从空间粗筛开始，到最终由哪个渲染器、用哪个 PSO 变体、以什么方式画出去。
> 关联：`PipelineLayer.md`（模块与依赖）、`RenderPipelineSpecification.md`（5 层模型与约定）、
> `culling/README.md`（剔除链路 S1~S7）、`ThreePassCompact.md`（三阶段紧凑）、`StaticEntityPersistentBuffer.md`（静态实体持久化）。

---

## 一、全链路一图

```
【CPU 每帧】
  ① L1 空间粗筛 (SpatialHashGrid)
       QueryAllFrustums(主视锥 key=0 + 各光源视锥) ──► CulledSet{entity, worldBounds, sceneId}
                                                          │  （Editor 存于 m_octreeCoarse）
  ② 构建层 (RenderSlotCache::Dispatch)
       CulledSet + EntityFilter ──► 材质槽表 + 块展开 ──► 按 ShaderType 分桶 m_buckets[]
                                                          │
  ③ Builder 消费自己的桶（各渲染器各一份）
       ForEachBucket("opaque"/"billboard"/…) ──► 精筛 + 批次聚合(BatchKey) ──► RenderItem 队列
                                                          └─► m_indirectCullData / m_indirectDrawCommands
  ④ 剔除上传（CullData 段/段表/批次段表/实例段/命令模板）

【GPU】
  ⑤ L2 三阶段剔除 (EditorInstanceCullingSystem @ RenderPhase::Dispatch)
       阶段一：逐实例多视锥测试 + HZB(L3) 遮挡 → 计数
       阶段二：前缀和
       阶段三：按 srcSlot 紧凑拷贝实例 + 写 DrawCommands
  ⑥ 各 Pass 录制（RenderPhase::Opaque/Lighting/SSR/…）
       OpaqueRenderer::DrawInstancedGBufferIndirect ──► ExecuteIndirect（一次调用画完整批）
```

## 二、相位 → 系统 → 输入/输出

| 相位（FrameDriver 顺序） | 主要系统 | 做什么 | 输入 → 输出 |
|:--|:--|:--|:--|
| `Dispatch` | `EditorInstanceCullingSystem` | **L2 GPU 三阶段剔除**（含光源视锥 dispatch） | CullData/段表/实例段 + HZB → 计数、紧凑实例、DrawCommands |
| `DerivedCollect` | `EditorMainClearSystem`（另含阴影贴图等派生渲染项） | 派生渲染项收集 + 显式提交 | 派生 RenderItem → 对应 Pass |
| `PrePass` | `EditorViewportClearSystem` | 清 sceneColor/深度（Reversed-Z 远值 0） | — → 干净 G-buffer/深度 |
| `Opaque` | `EditorOpaqueRenderSystem` | 绑 **6 个 G-buffer RTV** → `BeginFrameGBuffer` → `ExecuteIndirect` → `EndFrameGBuffer` | 间接命令 + 实例/材质/纹理 → G-buffer + 本帧深度 |
| `HZB_Build` | `EditorHzbBuildSystem` | 由本帧深度构建 HZB mip 链 | 深度 → HZB（供本帧 SSR/接触阴影 + **下一帧** 剔除） |
| `DynamicAOcclusion` | `EditorSsaoRenderSystem` | 屏幕空间 AO | G-buffer 法线/深度 → AO 图 |
| `Lighting` | `EditorLightingRenderSystem` | 延迟光照 | G-buffer + SSAO + HZB + 阴影 → HDR sceneColor |
| `SSR` | `EditorSsrRenderSystem` | 屏幕空间反射（随机采样，靠 TAA 收敛） | G-buffer + HZB + sceneColor → 半分辨率反射图 + 合成 |
| `Billboard` | `EditorBillboardRenderSystem` | 公告牌（复用 Opaque 深度，不写深度） | 实例 → sceneColor |
| `Transparent` | `EditorWaterRenderSystem` | 透明/水 | → sceneColor |
| `PostProcess` | `EditorSkyboxRenderSystem` + `EditorWireframeRenderSystem` | 天空盒、调试线框 | → sceneColor |
| `TAA` | `EditorAutoExposureSystem` + `EditorTaaRenderSystem` | AE 测量/适应 + TAA resolve | sceneColor/深度/法线/材质/速度/SSR 掩码 → TAA 结果 |
| `LdrProcess` | `EditorBloomRenderSystem` + `EditorTonemapRenderSystem` | Bloom 链 + 色调映射 | TAA 结果 → LDR 输出靶 |
| `FSR3_Upscale` / `UI` | FSR3 / `DebugUIManager` | 超分、ImGui | → 交换链 |

## 三、剔除的三层（各自产出不同东西）

| 层 | 位置 | 手段 | 产出 | 消费者 |
|:--|:--|:--|:--|:--|
| **L1 空间粗筛** | `CullingLayer::SpatialIndex()`（`SpatialHashGrid`，CPU） | 哈希格 + 视锥测试（`QueryFrustum` / `QueryAllFrustums`，多视锥 key=0 主视口、1..N 光源）；脏才重建（`MarkDirty`） | **`CulledSet`**（可见 entity + 世界包围盒） | `RenderSlotCache::Dispatch`（构建层） |
| **L2 实例剔除** | `CullingLayer::Upload` + `DispatchCulling`（GPU CS，三阶段） | 阶段一逐实例多视锥 + HZB 遮挡 → 计数；阶段二前缀和；阶段三紧凑拷贝 + 写命令 | **紧凑实例缓冲 + DrawCommands（间接参数）** | `ExecuteIndirect` |
| **L3 HZB 遮挡** | L2 阶段一内部（`CullParams`/`ViewFrustumData` 的 `hzbIndex`/`hzbMipCount`） | 分层深度比较（`hzbIndex=0xFFFFFFFF` 表示该视口不做遮挡） | 遮挡判定（在 L2 内消费） | — |

**关键时序**：HZB 在 `Opaque` 之后构建，因此**本帧剔除消费的是上一帧 HZB**（早期 HZB 语义），
`PrePass` 阶段的遮挡剔除亦然——这是既有的"延迟一帧"设计，不是 bug。

**两条链路的分工**：L1 决定"哪些实体进入构建"（CPU 侧、实体粒度）；L2 决定"哪些实例真正下发"（GPU 侧、实例粒度）。
两者不是替代关系：L1 减少构建层工作量，L2 减少绘制量。

## 四、构建层（展开 → 分桶 → Builder → 间接命令）

> **概念澄清（2026-12-02）**：这一层的核心是 **`RenderSlotCache` 的"展开 + 分桶"**，**不是"渲染器数据驱动化"**——
> 数据驱动指的是"渲染器的 PSO/根签名/绑定由 JSON 描述驱动"（见 `PipelineLayer.md`），两者是不同维度的事。
> `RenderSlotCache` 只是**物理上放在** `PipelineLayer/` 目录，职责属于 5 层模型的第 3 层「材质分桶层」。

1. `EditorRenderBuilderSystems` 调 `RenderSlotCache::Dispatch(registry, m_octreeCoarse, filter)`；
2. `Dispatch` 遍历 `CulledSet.entries`：
   - 有 `BlockComponent` 的实体 → 展开 `m_blockExpanded` 缓存成员（块烘焙；**按 `CullingBlueprint` 定案这块展开应归剔除层，尚未迁**）；
   - 否则查 `m_slotTable[entity]` 的材质槽，逐槽取组件指针构造 `Entry`；
   - 按 `entry.slot.shaderType` 放入 `m_buckets[ShaderType]`（越界夹到 `Unknown`，带断言）；
3. Builder 只遍历**自己渲染器名对应的桶**：`m_cache->ForEachBucket("opaque", …)`；
4. `OpaqueRenderItemBuilder::BuildOpaqueRenderItemIndirect()` 在桶内做精确视锥筛选 + 按 `BatchKey`（5 字段）聚合批次，
   生成 `m_indirectCullData` / `m_indirectDrawCommands`（每批连续实例数组，材质 ID 放回实例数据）。

> **缓存粒度（易误解点）**：`RenderSlotCache` 缓存的**不是"渲染器"**，而是 **「(块)成员 × 材质槽」条目**——
> `Entry{ entity, slot（含 shaderType 路由键）, 组件指针… }`，字段里**没有 renderer**。
> - 块成员的条目在 `Rebuild` 时建好（`m_blockExpanded`，同时缓存组件指针，Builder 零 `TryGetComponent`）；
> - 普通实体的条目每帧在 `Dispatch` 里构造（`m_dispatchEntries`，帧内有效，桶里存的是指针）；
> - **渲染器是在消费时判定的**：`ForEachBucket("opaque", …)` 内部用 `FindMaterialRoute(shaderType)->renderer`
>   与请求名比对，命中同一渲染器的桶才交给该 Builder。
>
> 一句话：它缓存的是"这个条目该怎么被路由"（材质槽 + 路由键 + 组件指针），而不是"由谁来画"。

## 五、渲染器选择（谁决定用哪个 PSO / 怎么画）

| 决策 | 由谁决定 | 依据 |
|:--|:--|:--|
| 进哪个**桶** | 材质槽的 `shaderType` | `SceneConstructor` 用 `ParseShaderType(material.shader)` 解析（PBR / Skinned / Billboard / Water…） |
| 用哪个**渲染器** | `MaterialRoute`（`ShaderRoute.h` 静态表） | `shaderType → {renderer 名, requireSkinned, fallbackVariant}`；由 `RenderSlotCache` 分桶时使用 |
| 用哪个 **PSO 变体** | 渲染器自身 | `RendererInstance::GetDefaultPSO()` 或 `GetPSO("变体名")`（数据驱动：`renderer.json` 的 `variants`） |
| **绑定什么** | `ApplyBindList(BindList)` | `BindValue` 带**语义槽**，经 `RendererInstance::slotToIndex` 映射到物理根参数索引 |
| **怎么画** | 渲染器实现 | Opaque/公告牌走 `ExecuteIndirect`（间接）；其它多数仍是直接 `Draw*` |

示例（不透明）：`shaderType=PBR` → `MaterialRoute.renderer="opaque"` → 进 `opaque` 桶 →
`OpaqueRenderItemBuilder` 生成间接命令 → `EditorOpaqueRenderSystem` 绑 6 个 G-buffer RTV →
`OpaqueRenderer::DrawInstancedGBufferIndirect` → `ExecuteIndirect`（PSO = `RendererInstance` 的 `gbuffer` 变体）。

## 六、跨层约束（改任一层都会影响别处）

1. **G-buffer 槽位是全局契约**：新增/调整槽位要同时改 `kGBufferCount`、各 PSO 的 `RTVFormats`、着色器 `SV_TargetN`、
   屏障循环（详见 `Docs/bugs/BugFix_PSOFactory_FormatMapping_20261202.md` §五）；
2. **语义槽 ≠ 物理根参数索引**：绑定必须走 `BindSlot` + `slotToIndex`（见 `PipelineLayer.md` §三）；
3. **桶的成员资格**来自 `RenderSlotCache`（材质槽 / 块展开），Builder 不得绕过桶用 ECS `view` 直遍历（规则 24）；
4. **资源状态**由各 Pass 自己转换并**对称恢复**（规则 10）；资源池不追踪状态（规则 8）；
5. **同一相位的顺序**由 `SystemRegistry::AddDependency` 声明（如 TAA 相位 AE → TAA；LdrProcess 内 Bloom → Tonemap）。

## 七、已知缺口

1. **只有 opaque 完全走数据驱动**：其余渲染器（skinned / terrain / sky / water / billboard）仍手写 PSO 与根签名；
2. **`ExecuteIndirect` 仅覆盖 opaque + billboard**，其它还是直接绘制 —— "统一间接绘制"未完成；
3. **蒙皮速度缓冲**缺"上一帧骨骼位姿"（TAA P3 限制，动画管线未启用）；
4. **水面 SSR 仍 `#if 0`**（阶段 C 待做），水面反射暂无；
5. **`MaterialRoute` 是代码内静态表**，新增 shaderType 仍需改 C++（未进 JSON）。
