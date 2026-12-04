# BugFix: 水面全灰 + SSR 图斑马纹 + 反射拉伸（三症状五根因）

> 日期：2026-11-30
> 范围：`Shaders/water.hlsl`、`Shaders/SSR.hlsl`、`Shaders/LightingUtil.hlsl`（其余四个着色器仅迁移调用）、
> `Engine/Renderer/Scene/LightManager/LightManager.cpp`
> 关联：`Docs/todos/SSR_Todo.md`（后续优化项）、`Docs/todos/SSR_Roadmap_20261130.md`（三阶段路线）、
> `Docs/snapshots/SSR_Snapshot_20260812.md`（SSR 初版实施）、
> `Docs/bugs/BugFix_HZB_NDC_UV_YFlip.md`（SSR/water 坐标语义核查前置结论）、
> `Docs/architecture/culling/S5_HZBOcclusion.md`（HZB 归约方向）、
> `Docs/architecture/rendering/Reflection.md`（SSR 在反射体系中的定位）

---

## 一、症状（按发现顺序，三个独立症状被误当成一个问题）

| # | 症状 | 实际归属 |
|---|---|---|
| 1 | 水面整体发灰、无倒影颜色 | 直射光恒 0（光照判别）+ SSR 掩码 0 回退天空盒 |
| 2 | `Ssr_ReflectionMap` 本身出现密集黑白斑马纹/摩尔纹 | 只有 SSR 生成端的问题，与水无关 |
| 3 | 斑马纹消失后出现逐点噪点，修完后出现斜向拉伸 | 命中判定窗口 / 射线夭折 / 采样参数化错误 |

排查中一度把三者混在一起（怀疑 sRGB 错配、怀疑水面污染 SSR），实际是**链路三段各自的独立缺陷**。

---

## 二、根因（五条独立缺陷）

### 缺陷 1：光照类型判别两套约定并存，方向光进入点光分支后归零

历史成因（git 溯源）：

| 提交 | 日期 | 内容 |
|---|---|---|
| `ae4abf2` | 2026-05-27 | `ComputePBR` + `if (L.FalloffEnd > 0.0f)` 判别诞生，当时无 `Type` 字段 |
| `f3e8c82` | 2026-07-05 | 新增 `float Type` + `lighting.hlsl` 按 `Type` 分派；提交信息称"其它系统着色器使用最新的光源贡献方法"，但 `water.hlsl` 只被合并了三个循环（改调 `ComputePBR`），**未引入 Type 分派** |
| `56211b3` | 2026-07-21 | `preview.hlsl` 显式写 `FalloffEnd = 0` 规避判别；`ComputePBR` 最后一次被触碰 |

于是形成三种失败模式：

| 文件 | 现状（修复前） | 方向光后果 |
|---|---|---|
| `lighting.hlsl` | `light.Type == 0` 分派 + `*Deferred` | ✅ 正确 |
| `water.hlsl` / `Billboard.hlsl` / `probe_capture.hlsl` | 直接调 `ComputePBR`，无 Type 分派 | 进点光分支 → `d≈2085 > FalloffEnd 30` → `return 0` |
| `Terrain.hlsl` | 有 Type 分派，但调旧封装 → 内部再按 `FalloffEnd` 二次判别 | 进点光分支且 `pos=(0,0,0)` → `d=0` → `lightVec /= 0` → NaN |

数据侧佐证：`/tmp` 阶段取证确认 City 的 `Sun`（`City.scene.json:501613`）携带 `falloffStart=1.0 / falloffEnd=30.0`，
且 `Editor.cpp:585-586` 无条件打包 falloff，`SetDirectionalLight` 不清理 → 与 RenderDoc 读到的 `1.00/30.00` 完全吻合。
方向光的 `Position` 保持 `(0,0,0)` 是**刻意**的（方向光分支不写 Position），只有被误判成点光时才被读到。

### 缺陷 2：SSR 在水面像素上拿的是水下地面数据（架构性，非 bug）

| 证据 | 位置 |
|---|---|
| SSR PS 从同 uv 的 G-buffer 取法线/深度/粗糙度 | `SSR.hlsl` PS：`gNormalMap` / `gSceneDepth` / `gMaterialMap` |
| 水面只输出单 RTV，**且 `DepthWriteMask = ZERO`** | `WaterRenderer.cpp:301-303` |
| `RenderPhase::SSR` 排在 `Transparent` 之前 | `RenderPhase.h:23-26` |
| SSR 绑定的 sceneColor = Lighting 输出 | `EditorRenderPostProcessSystems.cpp:148` |

结论：水面既不在 G-Buffer 也不在深度缓冲，且渲染时机在 SSR 之后 → SSR 在水面屏幕区域算的是水下表面。
**这不是某次改动引入的 bug，是当前架构的能力上限**（见路线文档的阶段 C）。

### 缺陷 3：命中判定用 NDC 步进增量当误差容限 → 斑马纹

```hlsl
// 修复前（SSR.hlsl TraceReflection）
float depthDiff = rayDepth - exactDepth;                    // NDC 深度差
float stepDepthDelta = abs(rayDepth - prevRayDepth);
float depthDiffError = 1.3f * max(stepDepthDelta, 0.0005f);
if (depthDiff >= 0.0f && depthDiff < depthDiffError) { 命中 }
```

NDC 深度非线性（1/z），远处步进增量被压缩 → 容差退到 `0.0005` 下限；掠射角下射线贴着表面走，
`rayDepth - exactDepth` 在 0 附近逐像素翻转 → 命中/未命中交替 → 斑马纹。

补充：`prevRayDepth` 初值为 0，首步 `stepDepthDelta = |rayDepth - 0|` 是个大值 → 首步容差异常宽松 →
首步就可能"命中自己"，这是自相交的实际来源（不是浮点精度问题）。

### 缺陷 4：命中校验失败即放弃整条射线 + 覆盖上限

- `return 0.0f` 写在命中校验的 `if` 里：一个被 HZB 粗 mip 误放行的假候选会毁掉整条射线，与邻像素形成逐点噪点。
- `stepPx = min(8, dirLen×0.25)` + `kMaxSteps = 64` → 最长只能走 **512 屏幕像素**，更长的反射静默截断。
- 只接受 `0 < diff < thickness` 的窄窗口 → "一步跨过薄表面"（上一步 diff<0、下一步 diff 远超 thickness）两侧都不命中 → 漏检。

### 缺陷 5：采样 uv 与深度射线点不同源 → 反射拉伸

```hlsl
// 修复前
float t = traveled / dirLen;                                  // 屏幕行程比例
float2 uv = uv0 + dirN * traveled / gScreenSize;              // uv：t 的【仿射】函数
float4 clipRay = mul(float4(worldPos + R * 200.0f * t, 1), gViewProj); // 射线点：t 的【线性】函数
```

透视投影非仿射：`project(worldPos + R·200·t)` 是 t 的有理函数 `X(t)/w(t)`，而 uv 是仿射的，
两者只在起终点重合。中途每一步采样的 uv 与 rayDepth 不属于同一个射线点 → 命中位置被系统性推偏 →
反射沿射线方向被拉伸（草地变斜向长条、建筑被拉长）。

### 附：调试期的一个观测陷阱（非产品缺陷）

调试直出曾写 `return float4(ssrSample.rgb * 2.0f, 1.0f)`，反射图是 `R8G8B8A8_UNORM`，
采样值 `0.62353 = 159/255`（8 位存储值，可作为"无色彩空间转换"的旁证），×2 后 1.247 被 RTV 截断成 1.0，
RenderDoc 里表现为"灰变纯白"的假象。调试输出必须原值输出；要提亮用单调压缩（如 `x/(1+x)`）而不是乘法。

---

## 三、修复

### 3.1 光照计算大一统（对应缺陷 1）

`Shaders/LightingUtil.hlsl` 重写：

- 删除 `ComputePBR` 与 `ComputeDirectionalLight/ComputePointLight/ComputeSpotLight` 三个旧封装；
- 新增唯一入口 `ComputeLightContribution(light, albedo, metallic, roughness, N, V, worldPos)`，
  按 `light.Type`（0/1/2）分派到 `ComputeDirectionalLightDeferred` / `ComputePointLightDeferred` / `ComputeSpotLightDeferred`；
- `FalloffStart/FalloffEnd` 保留，**只参与点/聚光衰减曲线**，不再承担任何类型判别。

调用点迁移（4 个文件，参数改为标量）：`water.hlsl` / `Billboard.hlsl` / `probe_capture.hlsl` / `Terrain.hlsl`；
`preview.hlsl` 删除 `dirLight.FalloffEnd = 0.0f` 规避 hack，改 `Light dirLight = (Light)0; dirLight.Type = 0.0f;`。

C++ 侧收敛为**单一归一化点**：`LightManager::SetDirectionalLight` 内把 `FalloffStart/FalloffEnd` 置 0
（含义＝未使用），覆盖 `Editor.cpp:598` 与 `Game.cpp:214` 两条打包路径。

### 3.2 SSR 生成端三步改造（对应缺陷 3/4/5）

| 步骤 | 内容 |
|---|---|
| **Step 1** | 命中判定换成**线性视空间深度 + 距离缩放厚度**：`diff = LinearDepth(ray) - LinearDepth(exact)`，命中窗口 `(0, thickness)`，`thickness = max(1.0, 0.02×\|exactLin\|)`；加起点自相交防护（`startBias = max(2.0, stepPx×1.5)`，在 `rayDepth` 计算之后判断）；二分与最终校验同用线性深度 |
| **Step 2** | 穿越判定改**符号翻转即候选**（`diff > 0` 即进入细化，`thickness` 退回为命中合理性校验）；二分 3→4 次；候选校验失败**不再终止射线**；命中点厚度按自身距离重算 |
| **Step 3** | 行程改**世界距离**（`kMaxDistance = 200m`）；步长**几何增长**（`0.5m × 1.05^i`，64 步累计 ≈216m）；**每步投影**射线点得 uv（uv 与 rayDepth 同源）；二分 5 次且中点重新投影；HZB mip 按本步**屏幕跨度**选（`log2(stepPx)` 上限 3）；`stepPx > 16` 时**强制全分辨率精判**（防大步跨过薄几何）；删除已失效的 uv0 抖动 |

### 3.3 水面恢复正式路径

- 反射图采样恢复 **2×2 邻域平均**（消除半分辨率放大后的块状边缘），`ssrSample` 作用域回收进采样块；
- 删除调试直出，恢复 `return float4(litColor, alpha)`，
  `litColor = ambient + directLight×0.3 + reflection×0.6 + emissive`，`alpha = 材质alpha × 岸线渐隐`。

---

## 四、验证（人工运行确认）

| 项 | 结果 |
|---|---|
| 黑白斑马纹 | ✅ **完全消失** |
| 反射内容 | ✅ 可辨认场景：草地、路面、建筑轮廓 |
| 反射颜色 | ✅ 彩色可见（此前为灰） |
| 近距离反射变形 | ✅ 可接受 |
| 长距离 / 远场 | ⚠️ 未解决（见第五节） |

---

## 五、仍存在的限制（不在本次范围）

| 限制 | 原因 | 归属 |
|---|---|---|
| 水面反射内容本质错误 | SSR 以不透明 G-Buffer 为输入，水面既不进 G-Buffer 也不写深度；水面像素的反射必然描述水下表面 | 路线阶段 C |
| HZB 无法做真正的 Hi-Z 空域跳过 | 本引擎 HZB 是 **max 归约**（`HzbBuild.cs.hlsl:49-50`，为遮挡剔除挑的），只能回答"射线是否已越过该 cell 最远面"；空域跳过需要 **min 归约**（最近面） | 路线阶段 B |
| 长距离反射缺失/拉伸 | 200m 世界行程 + 64 步的上限；屏幕空间拉伸是 SSR 固有属性 | 阶段 A |
| 抖动已删除 | 投影式步进下 uv0 抖动不再影响任何采样；若日后需要抖动，应作用于起点世界距离 `d` | 阶段 A |
| 全场景 SSR 合成关闭 | `EditorRenderPostProcessSystems.cpp:193` `kSsrCompositeEnabled = false`（此前"颠倒/变灰"止损，未重开验证） | 阶段 A |

> **2026-12-01 现状订正（本节为 2026-11-30 的历史记录，保留原文）**：
> - 第 2 行「空域跳过需 min 归约」在 **NDC Reversed-Z 下不成立**——"最近面"= `max`，现行射线链就是
>   `Nearest(max)` 一条链，SSR 已用分层 DDA 实现空域跳过（`SSR.hlsl`）；
> - 第 3 行 200m/64 步已不适用：现在是**分层 DDA**（粗层按 cell 边界整格跳过 + mip0 逐 texel 精判），
>   上限为 `kMaxSteps = 128` 次迭代，不再用世界行程步进；
> - 第 5 行「合成关闭」已解除：`kSsrCompositeEnabled = true`（2026-12-01 验证无"颠倒/变灰"），
>   合成权重同时改为 Fresnel 驱动（移除非金属固定折扣）；
> - 水面 SSR 现已在 `water.hlsl` 用 `#if 0` 停用，等阶段 C 按水面自身法线/深度重做。
| Terrain 阴影判断恒 false | `ShadowMapIndex` 是 float，无阴影时写 `UINT32_MAX`（NaN 位模式）→ `>= 0` 恒假；地形为遗留模块，已在 `Terrain.hlsl` 注释说明 | 待地形回归/退役时处理 |

---

## 六、可复用结论（规范要点）

1. **类型判别必须有唯一依据**：任何"用数值区间猜类型"的隐式契约都会在不携带该数值的调用点失效。
   本次 `FalloffEnd > 0` 在三个直调 `ComputePBR` 的着色器里全部翻车，且 Terrain 出现第二种失败模式（NaN）。
2. **跨着色器计算只应有一份实现**：删除 `ComputePBR` 后，`Type` 分派、BRDF、阴影采样都在单点，迁移成本低于维护成本。
3. **深度比较必须在线性空间**：NDC 深度 1/z 非线性，用它做误差容限会在远处退化为"必须刚好跨过"。
4. **命中判定的两个职责要分开**：`diff 符号` 回答"是否穿越"，`thickness` 回答"这次命中是否合理"；混在一起会同时产生漏检与噪点。
5. **射线步进的 uv 必须由射线点投影得到**：任何"屏幕线性 + 世界线性"混用都隐含"投影是仿射"的错误假设。
6. **调试输出不可做乘法提亮**：UNORM RTV 会截断，观测值失真会误导整条排查链。
