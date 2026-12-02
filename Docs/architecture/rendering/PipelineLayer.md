# 管线层（PipelineLayer）模块与依赖

> 状态：2026-12-02 建档。对象：`Engine/Renderer/PipelineLayer/`（6 个文件）。
> 定位：这是**渲染器数据驱动化**的那一层——把"渲染器差异"从手写 C++ 类收敛为
> **JSON 描述 + 工厂构建 + 运行时绑定表**。它与 5 层模型（`RenderPipelineSpecification.md`）
> 的关系是：本层负责第 3~4 层（Renderer / 录制端）的**管线对象**:根签名、PSO 集合、绑定映射。
> 关联：`RendererDataDriven.md`（设计来源，§2.1/§2.2/§2.2b/§2.4/§2.6）、`RendererConfigSystem`、`FormatConsistency.md`。
> **与剔除/构建的衔接**见 `SceneRenderingFlow.md`（全链路：L1 空间粗筛 → CulledSet → 分桶 → Builder → L2 三阶段剔除 →
> 渲染器选择 → ExecuteIndirect）；本层只负责"管线对象怎么造"，"每帧渲染哪些东西、由谁画"在那篇。

---

## 一、模块清单

| 文件 | 职责 | 关键类型 / API | 依赖 |
|:--|:--|:--|:--|
| `BindSlot.h` | **语义槽位**与绑定值的数据结构（静态描述 / 动态绑定分离） | `BindSlot`（跨渲染器统一的语义槽：PassConstants / LightConstants / MaterialBuffer / TextureHeap / InstanceBuffer / InstanceStart / AppendBuffer / CullParamsL2c / BoneBuffer / BillboardTexture / GBuffer×5 / SsaoSRV / EnvMapSRV / CubemapArraySRV / ShadowData / ShadowMap / ObjectCB / CaptureCB / LineCB）、`BindType`（CBV / DescriptorTable / RootSRV / RootUAV / Constants32）、`BindValue`、`BindList`、`RootParamDesc` | 无（仅 `<cstdint>` + `<d3d12.h>`） |
| `PSOFactory.h/.cpp` | **描述解析 + 管线对象工厂**（psо/根签名/线框变体的创建与缓存） | `VariantDesc`（变体名/着色器/`numRenderTargets`/`rtvFormats`/`dsvFormat`/混合/深度/光栅/`rootParams`）、`RendererDesc`（`name`/`vsFile`/`psFile`/`requireSkinned`/`variants`）、`LoadRenderer`、`GetOrCreateRootSignature`、`GetOrCreatePSO`、`GetOrCreateWireframePSO`、`ParseFormat` | `BindSlot.h` |
| `RendererManager.h/.cpp` | **驻留 + 运行时绑定映射**（渲染器实例的注册与查询） | `RendererInstance`（`desc` / `rootSig` / `psoSet` / `slotToIndex[BindSlot::Count]` / `hasBindings` + `GetPSO` / `GetDefaultPSO` / `BuildBindings` / `ApplyBindList`）、`RendererManager`（`AddRenderer` / `Get` / `Reload` / `ClearCache` / `GetPSOFactory`） | `PSOFactory.h`、`CommandList.h` |
| `ShaderRoute.h` | **材质路由**（材质 shaderType → 目标渲染器） | `ShaderType`（PBR / PBR_ClearCoat / NPR / Skinned / Transparent / Water / Billboard）、`ParseShaderType`、`MaterialRoute{shaderType, renderer, requireSkinned, fallbackVariant}`、`FindMaterialRoute` | 无（header-only） |
| `RenderSlotCache.h/.cpp` | **ECS → 材质槽表 → 按 shaderType 分桶**（渲染项的素材来源） | `Entry`（entity + RenderSlot + 组件指针，含 `billboardComp` 缓存）、`Bucket`、`Rebuild` / `MarkDirty` / `IsDirty` / `Dispatch` / `DispatchAll` / `ForEachBucket` / `GetBucket` | ECS（Registry/Components/Block）、`CulledSet`、`ShaderRoute.h` |
| （三个 `.cpp`） | 上述实现；`PSOFactory.cpp` 还包含**格式名映射表**与未知格式告警、`RendererManager.cpp` 含加载诊断日志 | — | — |

> **范围界定（2026-12-02 澄清）**：本目录 6 个文件里，**只有 4 个属于"渲染器数据驱动化"这条线**——
> `BindSlot.h` → `PSOFactory` → `RendererManager`（+ `ShaderRoute.h` 提供材质路由）。
> `RenderSlotCache` **不是为数据驱动化改造准备的**，它是**"展开（expansion）/ 材质槽分桶"层**：
> 把实体展开成材质槽 `Entry`、把块展开成成员 `Entry`，再按 `shaderType` 分桶交给 Builder——
> 对应 5 层模型的第 3 层「材质分桶层」。它放在 `PipelineLayer/` 只是**物理目录归属**，
> 职责上与数据驱动无关（详见 `RenderPipelineSpecification.md` §3 与 `SceneRenderingFlow.md` §四）。

## 二、依赖关系

```
  ┌── 数据驱动主线（本层真正的对象）──┐      ┌── 展开 / 材质分桶（5 层模型第 3 层）──┐
  BindSlot.h                          │      ShaderRoute.h（材质路由表）
      │                               │            │
      ▼                               │            ▼
  PSOFactory.h                        │      RenderSlotCache.h
      │                               │      （ECS + CulledSet → 展开 → 分桶）
      ▼                               │            │
  RendererManager.h                   │            ▼
  (RendererInstance)                  │      各 *RenderItemBuilder
      │                               │      （ForEachBucket 消费桶）
      ▼                               │
  Engine/Renderer/Pipeline/*Renderer  │
  （当前仅 OpaqueRenderer 走这条路）    │
  └───────────────────────────────────┘      └──────────────────────────────────────┘
```

- **两条支线性质不同**：左边是"渲染器的管线对象怎么造"（数据驱动）；右边是"每帧把实体展开成条目并按材质分桶"
  （渲染项准备），**`ShaderRoute` 只被右边消费**，它提供的是"材质 shaderType → 渲染器/变体"的路由表；
- 内部**无环**：`BindSlot → PSOFactory → RendererManager`，`ShaderRoute → RenderSlotCache`；两条支线互不 include。
- 两条支线互不依赖：左边是"管线对象怎么造"，右边是"每帧渲染哪些东西"；
- 外部消费者（取证结果）：
  | 模块 | 谁在用 | 说明 |
  |:--|:--|:--|
  | `RendererManager::AddRenderer` | **只有 `OpaqueRenderer`** | 其余渲染器（skinned/terrain/sky/water/billboard）仍手写 PSO 与根签名 |
  | `RendererInstance::ApplyBindList` | `OpaqueRenderer`（4 处）+ `RenderItemCommon.h` | 模板化绘制辅助复用 |
  | `FindMaterialRoute` | 仅 `RenderSlotCache.cpp` | 分桶时把 shaderType 映射到渲染器 |
  | `ParseShaderType` | `SceneConstructor` | 材质加载时解析 shaderType |
  | `RenderSlotCache` | `Bootstrap` / `GameContext` / 各 `*RenderItemBuilder` | 分桶数据源 |

## 三、数据流（JSON → 描述 → 管线对象 → 运行时）

```
Content/Renderers/{name}.renderer.json
  { version, name, shaderFiles, geometryConditions,
    variants: [ { name, shader{vs,ps,gs,entry},
                  numRenderTargets, rtvFormats[], dsvFormat,
                  blend, depthStencil, rasterizer,
                  rootSignature.params[], conditions } ] }
        │
        │ ① PSOFactory::LoadRenderer（+ ParseFormat 把格式名→DXGI_FORMAT）
        ▼
RendererDesc { name, vsFile, psFile, requireSkinned, variants[VariantDesc] }
        │
        │ ② RendererManager::AddRenderer
        │    ├─ GetOrCreateRootSignature(name)   ← desc/rootParameters（含默认静态采样器，缓存键=渲染器名）
        │    ├─ 每个 variant：GetOrCreatePSO(name, variant, rootSig)  ← 编译着色器 + pipeline desc（缓存键=渲染器名+变体）
        │    └─ （调试）GetOrCreateWireframePSO：同描述重建 FillMode=WIREFRAME + CullMode=NONE，键加 "_wf"
        ▼
RendererInstance { desc, rootSig, psoSet[], slotToIndex[], hasBindings }
        │    └─ BuildBindings()：遍历 desc.rootSignature.params → slotToIndex[语义槽] = 物理根参数索引
        ▼
运行时（以 OpaqueRenderer 为例）
  SetPipelineState(GetDefaultPSO() 或 GetPSO("变体名"))
  ApplyBindList(cmdList, BindList{ BindValue::CBV/DescriptorTable/RootSRV/Constants32 ... })
        └─ 每条 BindValue 按 **语义槽** 查 slotToIndex → 调 SetGraphicsRoot*
```

**两处"语义 → 物理"映射**（这是本层最容易误用的地方）：

| 映射 | 位置 | 语义 | 注意 |
|:--|:--|:--|:--|
| `slotToIndex[BindSlot]` | `RendererInstance`（`BuildBindings` 填充） | 绑定用**语义槽**，物理索引由各渲染器根签名决定 | 同一语义槽在不同渲染器可能对应不同物理索引（如 passConstants：Opaque=0 / Billboard=1 / Sky=1）→ 禁止硬编码物理索引 |
| `MaterialRoute` | `ShaderRoute.h` | 材质 `shaderType` → 目标渲染器名 + 默认变体 + 是否要求蒙皮 | 由 `RenderSlotCache` 分桶时消费 |

## 四、`AddRenderer` 时序（首次注册）

1. 拼路径 `{contentRoot}/Content/Renderers/{name}.renderer.json` 并解析（失败 → 返回 nullptr，调用方报错）；
2. **诊断日志**：打印实际加载路径与每个变体的 `numRenderTargets` / `rtvFormats`（排查 PSO 靶数/格式不一致的第一手证据）；
3. 建根签名（描述里的 `rootSignature.params` + 默认静态采样器）；
4. 逐变体建 PSO（编译 vs/ps/gs + MRT/深度/混合/光栅状态）；
5. 包装为 `RendererInstance` → `BuildBindings()` → 驻留到 `m_renderers[name]`；
6. 渲染器侧保存实例指针，`Initialize` 后即可 `GetDefaultPSO()` / `ApplyBindList`。

幂等：同名再次 `AddRenderer` 直接返回已驻留实例；`Reload(name)` 重读 JSON/着色器重建（fence 同步细节见数据驱动文档 L4）。

## 五、数据驱动的边界（做到哪一步）

| 已由数据驱动 | 仍写在 C++ 里 |
|:--|:--|
| 着色器文件与入口名、MRT 靶数与格式、深度/混合/光栅状态、PSO 集合（变体） | 渲染流程与绘制方式（间接 `ExecuteIndirect` vs 直接 `Draw*`） |
| 根签名参数表（`rootSignature.params`） | 每帧绑定值的**内容**（`BindList` 由 C++ 构造，如 pass CB 地址、实例缓冲地址） |
| 绑定槽位 → 物理索引（`slotToIndex`） | 几何条件的具体筛选逻辑（`requireSkinned` 只做输入布局选型） |
| 材质路由（shaderType → 渲染器/变体） | **多数渲染器的 PSO 仍手写**（skinned / terrain / sky / water / billboard 未迁 `RendererManager`） |

结论：**"渲染器差异 = PSO 集合 + 根签名 + 绑定表"这一半已数据化；"渲染器行为"（怎么画、画什么）仍是代码**。

## 六、硬约束（含已踩过的坑）

1. **格式名必须在 `PSOFactory::ParseFormat` 映射表内**：缺失会静默变 `DXGI_FORMAT_UNKNOWN`，表现为运行时
   `render target format in slot N does not match PSO (pipeline state = UNKNOWN)`，而 `numRenderTargets` 又是对的
   → 极易误判为"少一个靶"。2026-12-02 已在 `R16G16_FLOAT` 上踩过，现已有未知识别告警
   （详见 `Docs/bugs/BugFix_PSOFactory_FormatMapping_20261202.md`）。
2. **PSO 靶数必须等于 `WindowFrameResources::kGBufferCount`**：`OpaqueRenderer::Initialize` 有运行时校验，
   不匹配会打 Error 并指出实际值。新增 G-buffer 槽位的六处联动见上述 bugfix 文档 §五。
3. **根签名必须声明着色器用到的静态采样器**，否则 PSO 创建失败且**没有任何编译错误提示**。
4. **`CD3DX12_ROOT_SIGNATURE_DESC` 必须用 `Init()`**（`{}` 零初始化后手填字段会触发 `D3D12SerializeRootSignature`
   内部 `std::bad_alloc`）；`CD3DX12_ROOT_PARAMETER` 必须显式设 `ShaderVisibility`。
5. **绑定用语义槽、不用物理索引**（见 §三 的映射表）。
6. 描述文件路径基准是 `contentRoot`：运行时若加载到别处的旧副本，表现就像"代码改了但没生效"——
   看 `[RendererManager] renderer 'x' ← <路径>` 这行日志即可确认。

## 七、与 5 层模型的关系 / 已知缺口

- 在 `RenderPipelineSpecification.md` 的 5 层（ECS → 材质槽桶 → Builder → Renderer → FrameDriver）里：
  数据驱动主线服务 **Renderer 层**（`RendererInstance` 提供 PSO/根签名/绑定）；
  同目录的 `RenderSlotCache` 服务**第 3 层「材质槽桶」**（展开 + 分桶），两者职责不重叠；
- **已知缺口**：
  1. 仅 `opaque` 迁到数据驱动；其余渲染器仍手写 PSO/根签名，「渲染器差异」尚未真正统一；
  2. `Reload`（热重载）路径已存在但未接入编辑器热键/面板；
  3. `ShaderRoute` 的 `MaterialRoute` 是**静态表**（代码内），未进 JSON——shaderType 新增仍需改代码；
  4. `RenderSlotCache` 里的**块展开**（`m_blockExpanded`）按 `CullingBlueprint.md` 的 2026-08-10 定案
     **本应迁到剔除层**（与空间哈希块并列），让 `RenderSlotCache` 回归"纯材质槽分桶"；
     现状仍未迁移——这是**概念归属问题**，与数据驱动改造无关（详见 `BlockExpandCache_Replan.md`）。
