# SSR（屏幕空间反射）待办与实施记录

> **状态（2026-08-27）**：⏸ **SSR 当前不可用**——下文"已完成/修复"为历史记录；P1~P4 优化项与
> 重验证项（含 P3 水面倒影视角稳定性）挂起待 SSR 恢复。关联帧率诊断（2026-08-13）已于 2026-08-27
> 复测关闭（City 60 FPS 稳定 / City4 50 FPS 稳定，剔除能力完全正常化——见 `S5_HZBOcclusion.md` §七）。
>
> 创建：2026-08-12。SSR PASS 已实现（RenderPhase::SSR 独立阶段 + 半分辨率反射图 + 全场景合成），
> 本文件记录已完成项与后续优化项。相关：`Docs/architecture/rendering/RenderPipelineSpecification.md` §6、
> `Docs/architecture/culling/CullingBlueprint.md` 阶段 6（L3 双时域消费）、`Docs/bugs/BugFix_HZB_NDC_UV_YFlip.md`。

## ✅ 已完成（2026-08-12）

| 项 | 内容 | 文件 |
|:--|:--|:--|
| SSR PASS | `RenderPhase::SSR` 独立阶段（Lighting 后、Transparent 前），FrameDriver 提交序列插入 | `Engine/Scheduler/RenderPhase.h`、`FrameDriver.cpp` |
| 半分辨率反射图 | R8G8B8A8（RGB 反射色 + A 命中掩码），viewport/2，RTV/SRV（EditorViewport 堆） | `Engine/Renderer/Effects/SSR/SsrManager.h/.cpp` |
| SSR 渲染器 | 全屏 quad（SV_VertexID，CullMode=NONE 规则 5），根签名 b0 CBV + t0-t4/t13/t14 SRV 表 | `Engine/Renderer/Effects/SSR/SsrRenderer.h/.cpp` |
| HZB 层级步进 | 16 步像素步进（步长自适应）+ HZB mip 自适应 + 二分细化 3 次 + NDC 深度自适应误差（对齐 FlaxEngine） | `Shaders/SSR.hlsl` |
| 命中质量 | 起点抖动（伪随机半像素）、屏幕边缘淡出（RayAttenBorder）、粗糙度阈值拒绝（0.4） | `Shaders/SSR.hlsl` |
| 全场景合成 | `CompositePS`：基底 sceneColor 拷贝（预水快照复用）+ 反射图 + G-buffer 粗糙度 → 菲涅尔叠加写回 sceneColor | `Shaders/SSR.hlsl`、`Editor.cpp` |
| 水面接入 | 水采样反射图（屏幕 UV 从 PosH 计算——修复世界 UV 错位根因）+ 镜面常数权重（kWaterRoughness=0.05，不依赖材质 roughness） | `Shaders/water.hlsl` |
| cbSSR 绑定 | root constants → CBV（UPLOAD 缓冲，RenderDoc 可见值） | `SsrManager.cpp`、`SsrRenderer.cpp` |
| 屏障 | SSR 生成/合成/水系统全部规则 10 对称（COMMON↔PSR/RENDER_TARGET） | `Editor.cpp` |

## ✅ 修复（2026-08-13）

| 项 | 内容 | 文件 |
|:--|:--|:--|
| **SSR.hlsl Y 翻转修复** | `TraceReflection` 内 uv0/uvEnd 两处世界投影 clip→UV 加 NDC→UV Y 翻转（与 HZB 剔除同根因，见 BugFix_HZB_NDC_UV_YFlip.md）——消除"全屏 SSR 异常/颠倒" | `Shaders/SSR.hlsl` |
| **SSR 合成重新打开** | `kSsrCompositeEnabled=true`——Y 翻转修复后重新验证全场景合成 | `Editor.cpp` |

## 📋 后续优化项（按优先级）

| 优先级 | 项 | 说明 |
|:--|:--|:--|
| P1 | **双边滤波上采样** | 反射图半分辨率 → 全屏：法线/深度引导（角度差 >15° 不参与模糊），消除边缘漏光（外部参考方案 1 的"灵魂步骤"） |
| P2 | **接触阴影** | HZB 本帧消费预留（双时域第二消费者，对齐 SSR 语义）——阴影系统接入 GPU 剔除后实施 |
| P2 | **反射图 mip 链** | 当前 MipLevels=1（粗糙度模糊用 `1-roughness*1.2` 简化）——生成 mip 链 + 按粗糙度采样粗 mip（大型引擎标准） |
| P3 | **屏幕外补偿** | SSR 无法覆盖屏幕外物体——边缘/未命中区域回退环境贴图增强（当前水已回退天空盒；全场景合成可加） |
| P3 | **视角变化稳定** | 用户反馈"倒影受视角变化大"——判定为 HZB 剔除范畴；**两趟 HZB 定案（2026-08-12：早期 HZB = 上一帧 HZB，新物体区域无深度记录 → 采样 1.0 远值 → 不剔，天然安全；~~P1 俯仰膨胀保留~~〔2026-08-27 更正：P1 俯仰膨胀已于 2026-08-13 移除，见 S5_HZBOcclusion.md §1.3〕，三档联动注释停用）+ 2026-08-13 Y 翻转/角点守卫/近裁剪面/空数据防御修复 → 2026-08-27：HZB 剔除能力已完全正常化（根因已解决）；⏸ SSR 当前不可用，水面倒影视角稳定性重验证挂起（P3 保持开放）** |
| P4 | **SSR 时序抗闪烁** | 半分辨率 + 抖动已缓解；如需更强可加时域重投影（temporal reprojection） |

## 📋 帧率诊断记录（2026-08-13）

- **现象**：City 场景帧率下降（SegDiag 推算 60 → 40-47 FPS），前段 60 FPS（DWM/Vsync 锁）后段走低；
- **实证**：`Verify total` 354~467 → 1170~1404（候选实例数 3 倍激增）、`CullParams instances=1308`、Builder `bucketEntries=9005~9070/chunk`；**剔除率正常**（41.7~64.4% vs 基线 28.8~65.1%）；0 error/warning；
- **结论**：帧率下降与**候选实例数激增**（相机进入密集区域/场景加载状态）重合，**非 HZB/SSR 代码回归**（本次 HLSL 改动均为每实例常量计算）；readback `visible > total`（255%/280%）为延迟 1 帧 + total 波动所致（非新缺陷）；
- **待办**：同场景同相机位置复测确认；若确认为候选激增，可评估近裁剪面防御（`kHZBNearPlane=0.5`）是否过度保守导致可见数略增。（**2026-08-27 关闭**：City 稳定 60 FPS / City4 稳定 50 FPS，帧率下降未复现，剔除能力完全正常化）

## 已知问题（验证中发现）

- 水面倒影受视角变化影响大——判定为 HZB 剔除范畴；**两趟 HZB 定案 + 2026-08-13 Y 翻转/角点守卫/近裁剪面/空数据防御修复（见 S5_HZBOcclusion.md / BugFix_HZB_NDC_UV_YFlip.md）→ 2026-08-27：剔除能力完全正常化（根因已解决）；⏸ SSR 当前不可用，重验证挂起**；
- SSR 反射图边缘淡出可见（预期行为，RayAttenBorder）；
- `preWaterSceneColor`（预水快照）语义已从"水前场景"转为"SSR 合成基底"（水改用反射图，不再依赖快照）。
