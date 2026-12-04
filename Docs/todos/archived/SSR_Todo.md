> **状态（2026-12-05 文档整理）：已并入 [`TODO.md`](../TODO.md) 的「专项 1 · SSR」，本文件归档保留为历史（实现记录仍以此文为权威）。**

# SSR（屏幕空间反射）待办与实施记录

> 状态（2026-12-01 清理）：生成链路可用——`SSR.hlsl` 为**分层 DDA**（粗层按 cell 边界整格空域跳过 +
> mip0 逐 texel 精判 + 段内二分 + 厚度/背面校验），HZB 射线链内容为深度图原样 NDC（`Nearest = max`）。
> **全屏合成已打开**（`kSsrCompositeEnabled = true`，2026-12-01 验证无"颠倒/变灰"）；
> **水面 SSR 已停用**（`water.hlsl` 用 `#if 0` 关闭——水面需要按自身法线/深度重算，见阶段 C）；
> 合成权重已按现代引擎做法改为 Fresnel 驱动（移除固定的非金属 10% 折扣）。
> 历史修复过程见 `Docs/bugs/BugFix_SSR_WaterGrayAndTrace_20261130.md`。
> 关联：`Docs/todos/SSR_Roadmap_20261130.md`（三阶段路线）、`Docs/architecture/rendering/HzbChainModel.md`（HZB 链模型）、
> `Docs/architecture/culling/S5_HZBOcclusion.md`（剔除侧 HZB）、`Docs/architecture/rendering/RenderPipelineSpecification.md` §6。
> **2026-12-02 已实施随机采样**：`SSR.hlsl` 在粗糙度锥内抖动反射方向（相位 `gSsrFrameIndex & 15` =
> `FrameCount`，像素 hash 打散；`gSsrConeScale` = 锥角强度，0 则退回确定性单射线）。噪点由 TAA 时域累积收敛——
> 契约见 `Docs/architecture/rendering/TemporalAA.md` **§8**（样本索引共享、相位顺序、掩码规则⑤）。
> 命中置信度复用反射图 alpha；TAA 已按"反光像素 + 未命中"跳过历史混合。
> **2026-12-02 厚度下调**（修复"打到背后颜色"的误命中）：`kMinThickness` 0.5 → **0.15** 米、
> `kRelThickness` 2% → **1%**（`SSR.hlsl` TraceReflection 内）。过厚的容差会把被遮挡的背面/远处物体
> 误判为命中；若调小后出现"漏反射（空洞）"，再按 0.15→0.25 微调。
> 创建：2026-08-12。

## ✅ 已实现

| 项 | 内容 | 文件 |
|:--|:--|:--|
| SSR PASS | `RenderPhase::SSR` 独立阶段（Lighting 后、Transparent 前），FrameDriver 提交序列插入 | `Engine/Scheduler/RenderPhase.h`、`FrameDriver.cpp` |
| 半分辨率反射图 | R8G8B8A8（RGB 反射色 + A 命中掩码），viewport/2，RTV/SRV（EditorViewport 堆） | `Engine/Renderer/Effects/SSR/SsrManager.h/.cpp` |
| SSR 渲染器 | 全屏 quad（SV_VertexID，CullMode=NONE 规则 5），根签名 b0 CBV + t0-t4/t13/t14 SRV 表 | `Engine/Renderer/Effects/SSR/SsrRenderer.h/.cpp` |
| **分层 DDA 遍历** | ① 粗层在 cell 边界上整格空域跳过（`dFar < cellNearest`，内容 NDC、比较前 `LinearizeNdc` 转米，跳过后基准免费标定）② 格内按 mip0 逐 texel 前进 + 符号翻转 + 二分 5 次 + 厚度/背面校验 | `Shaders/SSR.hlsl` |
| 命中质量 | 屏幕边缘淡出（`RayAttenBorder`：`hitUV` 接近边界时掩码衰减，避免反射图边缘硬切；水侧平滑过渡到天空盒） | `Shaders/SSR.hlsl` |
| **反射图 mip 链** | 反射图改为满链（`SsrManager`：`MipLevels` 满链 + `ALLOW_UNORDERED_ACCESS` + per-mip UAV）；`SsrMip.cs.hlsl` 逐级 2×2 盒式降采样（级间 UAV 屏障，对齐 `HzbBuild` 先例）；SRV 覆盖整链 | `SsrManager.h/.cpp`、`SsrRenderer.h/.cpp`、`Shaders/SsrMip.cs.hlsl` |
| **粗糙度选层** | 消费端按粗糙度 `SampleLevel(..., roughness·(mipCount−1))`：合成用 `gSsrMipCount/gSsrMipScale`，水面用 `GetDimensions` 取 levels + `kWaterRoughness` | `Shaders/SSR.hlsl`、`Shaders/water.hlsl` |
| **双边滤波上采样** | `CompositePS` 的 `BilateralReflection`：2×2 半分辨率 tap，权重取**同屏幕位置的全分辨率**法线/深度（joint bilateral：`exp(-|Δz|/tol)` × `dot(N)⁸`），压制边缘漏光 | `Shaders/SSR.hlsl` |
| **屏幕外补偿** | 合成侧按 `(1−A)` 把环境 Cubemap 混入（根签名新增 t12 = `SkyboxManager::GetCubeSRV`，`gEnvEnabled` 门控）；水面侧原有天空盒回退本就等价于 `(1−A)` 权重 | `Shaders/SSR.hlsl`、`Shaders/water.hlsl`、`SsrRenderer.h/.cpp`、`SsrManager.h/.cpp` |
| HZB 射线链 | `SsrManager::Initialize` 创建并持有 `Nearest(max)` 链（NDC / R32 / 全分辨率 / EveryFrame），`Shutdown` 归还 | `SsrManager.cpp`、`HzbManager.h/.cpp` |
| 水面接入（**已停用**） | 水面 SSR 采样在 `water.hlsl` 用 `#if 0` 关闭（2026-12-01）——SSR 在水面像素拿到的是水下地面数据（水面单 RTV + `DepthWriteMask=ZERO` + SSR 在 Transparent 之前），需按阶段 C 重做；代码保留，一行可恢复 | `Shaders/water.hlsl` |
| **全屏合成开启** | `kSsrCompositeEnabled = true`（2026-12-01 验证无历史"颠倒/变灰"）；合成权重改为 **Fresnel 驱动**（移除固定的非金属 10% 折扣），水泥正视近哑光、掠射出倒影 | `Editor/EditorLib/Core/Systems/EditorRenderPostProcessSystems.cpp`、`Shaders/SSR.hlsl` |
| cbSSR 绑定 | root constants → CBV（UPLOAD 缓冲，RenderDoc 可见值） | `SsrManager.cpp`、`SsrRenderer.cpp` |
| 屏障 | SSR 生成/合成/水系统全部规则 10 对称（COMMON↔PSR/RENDER_TARGET） | `EditorRenderPostProcessSystems.cpp` |

## 📋 后续优化项（按优先级）

| 优先级 | 项 | 说明 |
|:--|:--|:--|
| P2 | **接触阴影** | HZB 本帧第二消费者（与射线链同源，`Nearest=max` 语义直接复用） |
| P4 | **时域抗闪烁** | 当前无 TAA、无抖动；空间域（mip 链 + 双边滤波）已就位，时域重投影是下一顺位。顺序不能颠倒——半分辨率块状若先进历史缓冲会变拖影 |

## 已知问题（预期行为）

- `preWaterSceneColor`（预水快照）语义已从"水前场景"转为"SSR 合成基底"（水改用反射图，不再依赖快照）。
