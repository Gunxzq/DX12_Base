# Reversed-Z 深度约定迁移（2026-11-30）

> 状态：✅ **已落地（待人工编译验证）**
> 动因：① SSR 的深度判定精度与 Hi-Z 空域跳过需求；② 统一全引擎深度约定，避免"每处各猜一次"
> 关联：`Docs/todos/SSR_Roadmap_20261130.md`（阶段 B 的 HZB 扩展前提）、
> `Docs/bugs/BugFix_SSR_WaterGrayAndTrace_20261130.md`（SSR 判定空间三步改造）、
> `Docs/architecture/culling/S5_HZBOcclusion.md`（HZB 归约语义）

---

## 一、约定（迁移后的唯一标准）

| 项 | 值 | 说明 |
|---|---|---|
| 深度值 | **近 = 1.0，远 = 0.0** | 数值越大越近 |
| 深度清除值 | **0.0** | 远平面 / 天空 / 未写深度 |
| PSO DepthFunc | **GREATER**（/ GREATER_EQUAL） | 禁止 LESS |
| 阴影 PCF 比较采样器 | **GREATER_EQUAL** | `SamplerComparisonState::comparisonFunc` |
| 着色器"天空/无深度"判定 | **接近 0**（`<= 0.001f`） | 不再是 `>= 0.999f` |
| 投影矩阵构造 | 一律 `Depth::PerspectiveFovLH / OrthographicLH / OrthographicOffCenterLH` | 禁止直接调 `XMMatrix*LH` |
| CPU 侧"最近深度" | 角点 z/w 取 **max** | 不再是 min |

集中定义于 `Engine/Renderer/RHI/DepthConvention.h`（无运行时开关，纯约定 + 内联封装）。

**实现方式**：`Depth::ReverseZ(proj)` 右乘一个 Z 翻转矩阵（`z' = 1 - z`，w 不变）。
对透视 / 正交 / OffCenter 通用，避免手推 Z 行时抄错公式。

---

## 二、替换点与落地情况

### 2.1 投影矩阵（16 处，全部已改）

| 文件 | 位置 | 用途 |
|---|---|---|
| `Scene/CameraManager.cpp` | `UpdateViewMatrix` | 主相机透视 / 正交 |
| `Scene/Struct/Frustum.cpp` | `BuildFromLight` ×3 | 方向光正交 / 聚光透视 / 点光透视 |
| `Scene/Struct/Frustum.cpp` | `BuildFromCamera` ×2 | 相机剔除视锥（`farZ = CullFarPlane`） |
| `Scene/LightManager/LightManager.cpp` ×5 | `ComputeDirShadowMatrix`（AABB 盒 / 跟随盒 / 阴影正交）、`ComputePointShadowMatrix`、`ComputeSpotShadowMatrix` | 阴影与光源视锥 |
| `Pipeline/OpaqueRenderer.cpp` | 默认投影 | 渲染器兜底矩阵 |
| `Game/RenderPipeline/GameRenderPipeline.cpp` | 探针捕获 6 面 | 反射探针 |
| `Editor/Panels/AnimationViewportPanel.cpp`、`Editor/Panels/AssetBrowser.cpp` | 预览相机 | 资产/动画预览 |

> `Frustum::BuildFromMatrix` 的 Gribb/Hartmann 行提取兜底在 Reversed-Z 下 near/far 会互换；
> 当前权威路径是角点法（`invVP` 反投影 8 角点，约定无关），兜底仅在 `det == 0` 时触发，暂不修改。

### 2.2 RHI / PSO（全部已改）

- `DepthFunc`：`ShadowRenderer`(5)、`TerrainRenderer`(2)、`ReflectionProbeRenderer`(1)、`WaterRenderer`(1) → `GREATER`；
  `SkyRenderer`、`PSOFactory`（默认值）→ `GREATER_EQUAL`。
- 比较采样器：`SamplerCache`、`LightingRenderer`、`TerrainRenderer`、`ReflectionProbeRenderer` → `GREATER_EQUAL`。
- 深度清除值 1.0 → **0.0**：`EditorViewport`、`EditorRenderPipelineSystems`、`EditorEngineSystems`、
  `ReflectionProbeRenderer`、`ShadowRenderer`、`GameRenderPipeline`（3 处）。

### 2.3 HZB 语义联动（关键，最容易漏）

| 项 | 迁移前（正常 Z） | 迁移后（Reversed-Z） |
|---|---|---|
| `HzbBuild.cs.hlsl` 归约 | `max` = 最远面 | **`min`** = 最远面（数值越小越远） |
| `HzbManager::InitializeContentToFar` | 填 1.0 | 填 **0.0** |
| `InstanceCulling` 2×2 采样 | `max` | **`min`** |
| `InstanceCulling` objNear | 8 角点 z/w 的 **min** | 8 角点 z/w 的 **max** |
| 剔除判定 | `objNear >= hzbOccluder` 剔除 | **`objNear <= hzbOccluder`** 剔除 |
| 极端值防御 | `>=0.999`(全远) / `<=0.001`(全近) | 语义互换（条件不变，注释更新） |

### 2.4 着色器阈值

- `SSR.hlsl`：天空判定 ×2（PS / CompositePS）、精判前的天空跳过 ×2 → `<= 0.001f`；
  HZB 门控 `rayDepth >= cellMax && cellMax < 0.999f` → **`rayDepth <= cellFarthest && cellFarthest > 0.001f`**。
  `LinearDepth` / `WorldPosFromDepth` 走 `invViewProj`，**约定无关，未改**。
- `InstanceCulling.cs.hlsl`：见 2.3。
- `water.hlsl`：内嵌 `HZBScreenSpaceReflection` **全仓无调用者**（水已改采样 SSR 反射图），
  已加废弃横幅标注——其内部 `>= 0.999` 语义已过期，物理删除待独立一次机械清理。

### 2.5 首次运行命中的两处遗漏（2026-11-30 已修）

| 症状 | 根因 | 修复 |
|---|---|---|
| **City 整屏无内容**，但剔除日志正常（`visible=951 / sumCounts=951 / cmds=59`，无任何 ERROR） | `Shaders/Sky.hlsl:44` 用 `.xyww` 把 `z/w` 强制成 1（正常 Z 下 = 远平面）。Reversed-Z 下 **1 = 近平面** → 天空盒以最近深度通过 `GREATER_EQUAL`，且其 `DepthWriteMask = ALL` → **把整个场景覆盖成天空色** | 改为 `clipPos.z = 0.0f`（Reversed-Z 的远平面），w 保持不变 |
| 数据驱动渲染器无法按配置调整深度比较 | `PSOFactory.cpp` 的 `depthStencil` 解析只读 `depthEnable`/`depthWrite`，**`depthFunc` 字段从未被解析**——`Content/Renderers/opaque.renderer.json` 里写的 `lessEqual` 是**死配置**（实际一直用 C++ 默认值） | 补 `depthFunc` 字符串解析（缺省 `greaterEqual`），并把该 JSON 改为 `greaterEqual` |

**排查经验（避免重复走弯路）**：

- **剔除日志正常 ≠ 画面对**：`[CullingLayer][Diag] readback` 只证明 CS 产出了可见实例，
  其后还有「物体→clip 投影」「深度测试」「Pass 输出/覆盖」三层可能整片失效。
- `[OpaqueRender][Diag] queueItems=0` 与偶发的 `OpaqueIndirectCommand buffer is empty` 是**烟幕**：
  间接绘制路径不消费该队列；空命令只出现在加载/空帧，不是本问题。
- 「空白屏 + 剔除正常」这个组合几乎只能来自**深度测试整片拒绝**或**某个 Pass 覆盖全屏**。
  首选怀疑对象是所有把深度"钉死"的 Pass（天空盒 `z/w=1`、全屏 quad 的 `z=0`/`z=1`），
  其次才是几何 PSO 的 `DepthFunc`。本次正是前者。

---

## 三、未接驳项（阴影当前未启用，故未动）

| 项 | 位置 | 说明 |
|---|---|---|
| **阴影 compareDepth 编码** | `Shaders/ShadowSampling.hlsl`（方向光 `compareDepth`、点光 `Q * (1 - nearZ / viewZ)`） | 阴影图现在按 Reversed-Z 渲染与清除（0=远），而 `SampleCmpLevelZero` 的比较方向已改为 `GREATER_EQUAL`；`compareDepth` 的计算与 bias 符号必须同步重推，否则**阴影会全亮或全暗**。阴影回归时第一件事。 |
| **光栅化 DepthBias 符号** | `ShadowRenderer.cpp` 的 `DepthBias = 100 / SlopeScaledDepthBias = 10(5)` | Reversed-Z 下正 bias 会把深度推向近处（与原意相反），需改符号或重新标定；建议届时改为可配置参数而不是硬编码。**✅ 2026-12-03 已处理**：5 组阴影 PSO 的 `DepthBias` / `SlopeScaledDepthBias` **归零**（D32_FLOAT 下 `r = 2^-23`，caster 侧 bias 本就近乎噪声），消 acne 主导权改到**接收侧**——`ShadowSampling.hlsl` 的方向光采样改为「法线偏移（NOS）+ 斜率缩放容差 `Bias×(1+tanθ)`」。详见 `Docs/bugs/BugFix_ShadowBuilderSegment_20261203.md` §3.3。 |
| **HZB 双链决策** | **已定案：`Docs/architecture/rendering/HzbChainModel.md`**（2026-11-30） | Reversed-Z **不减少** HZB 需要的归约数：射线步进（SSR/SSGI/接触阴影）需要 **max（最近面）**，遮挡剔除需要 **min（最远面）**。定案为：管理器语义无关 + 始终数组 + 频率/格式解耦 + 分辨率差异走 mip；当前只有 min 链给剔除，射线链待实施。 |

---

## 四、编译后验证清单（按顺序，任一步失败即定位在该层）

1. **深度可视化**：近处亮（1）、远处黑（0）；天空 = 0。
2. **天空盒**：只填空白区域，**不得覆盖几何**（`Sky.hlsl` 的 z 已钉在 0 = 远平面）。
3. **基础几何**：单立方体无 Z-fighting、无穿插；实体可见（若全不可见 → DepthFunc 未翻转）。
3. **遮挡剔除**：City 场景可见数正常、无"整片消失"或"该剔不剔"；
   与基线对照：**City ≈60 FPS / City4 ≈50 FPS**（`S5_HZBOcclusion.md` §七）。
4. **HZB 首帧/切场景**：无"全白/全黑"两帧振荡（远值兜底 0.0 生效）。
5. **SSR**：反射图有彩色内容、无斑马纹；水面倒影形状正确。
6. **水岸线渐隐**：浅水区仍能透出地面（`water.hlsl LinearDepthFromNDC` 走 `invProj`，理论上不受影响）。
7. **拾取/预览**：编辑器拾取命中正确；资产/动画预览渲染正常。
8. **阴影**：当前未启用，跳过；回归时按第三节两项先处理。

---

## 五、回滚

不做编译期开关（避免复杂度）。回退方式：`git revert` 本次迁移提交即可整体回到正常 Z；
若只需局部验证，可先 revert 提交后逐文件 `git checkout` 挑回不相关的改动。

---

## 六、经验要点（写给后续接手）

1. **深度约定是全局契约**：投影、比较函数、清除值、着色器阈值、CPU 侧 near/far **五处必须同时改**，
   任何一处漏改都表现为"画面全黑/全白"或"剔除全灭"，且很难从表象反推是哪一处。
2. **HZB 归约方向不是独立选择**：它由深度约定决定（`最远面` 在两种约定下分别是 max / min）。
   改约定不改归约 → 剔除语义错但画面看起来"只是偶尔闪"，最难查。
3. **任何"把深度钉死"的技巧都必须跟随深度约定**：天空盒 `z/w = 1`、全屏 quad `z = 0`/`z = 1`、
   强制远平面的后处理——这些写法在两种约定下语义相反，且失效时表现为"整屏被覆盖"或"整屏空白"，
   与剔除/几何无关，极易误判。
4. **投影矩阵收口是这次迁移最大的收益**：13+ 处构造点收进一个头文件后，
   下次改约定只需重新过一遍 `Depth::*`，不会再出现"漏了某个硬编码 proj"的情况。
