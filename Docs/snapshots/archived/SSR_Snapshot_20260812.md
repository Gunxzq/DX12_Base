# SSR（屏幕空间反射）快照 — 2026-08-12（2026-08-13 更新）

> 状态：**Y 翻转修复后 SSR 合成重新打开验证（2026-08-13）+ 帧率诊断**
> 相关：`Docs/architecture/rendering/RenderPipelineSpecification.md` §6（RenderPhase::SSR）、
> `Docs/architecture/culling/CullingBlueprint.md` 阶段 6（L3 双时域消费）、`Docs/todos/SSR_Todo.md`（待办）、
> `Docs/bugs/BugFix_HZB_NDC_UV_YFlip.md`（Y 翻转修复——SSR/剔除同根因）

## 一、实施概览

| 项 | 内容 |
|:--|:--|
| **SSR PASS** | `RenderPhase::SSR` 独立阶段（Lighting 后、Transparent 前），FrameDriver 提交序列插入 |
| **反射图** | 半分辨率（viewport/2）R8G8B8A8（RGB 反射色 + A 命中掩码），SsrManager 持有 RTV/SRV |
| **SSR 渲染器** | 全屏 quad（SV_VertexID，CullMode=NONE 规则 5），根签名 b0 CBV + t0-t4/t13/t14 SRV 表 |
| **HZB 层级步进** | 屏幕像素步进（步长自适应）+ HZB mip 自适应 + 二分细化 + NDC 深度自适应误差（对齐 FlaxEngine TraceScreenSpaceReflection） |
| **命中质量** | 起点抖动、屏幕边缘淡出（RayAttenBorder）、粗糙度阈值 |
| **全场景合成** | `CompositePS`：基底（sceneColor 拷贝到预水快照）+ 反射图 + G-buffer → 写回 sceneColor |
| **水面接入** | 水采样反射图（屏幕 UV 从 PosH 计算——修复世界 UV 错位根因）+ 镜面权重 |
| **cbSSR** | root constants → CBV（UPLOAD 缓冲，RenderDoc 可见值） |

## 二、合成公式演进（多轮调参历程）

| 版本 | 公式 | 问题 |
|:--|:--|:--|
| v1 纯加法 | `baseColor + 反射色×掩码×fresnel` | roughness<0.4 硬阈值 + 加法 → 全场景镜子感 |
| v2 平滑+缩放 | `smoothness² + 金属度F0 + 0.5 强度` | 场景 roughness 低（0.167）→ 权重仍高 → 实体变灰 |
| v3 强度 0.25→0.15 | 同上调低 | "颜色颠倒 + 变灰"仍存（RenderDoc：基底正常/反射图镜像——非强度问题） |
| v4 替换式 | `baseColor×(1-mult) + 反射色×mult`（BabylonJS） | mult 0.15 仍"颠倒"——强度非根因 |
| **v5 FlaxEngine（当前）** | `baseColor + 反射色 × EnvBRDF(specular, roughness, NoV)`（Schlick 近似） | **待人工编译验证**——非金属 F0=0.04 → envBRDF≈0.03 → 反射物理弱，底色完整 |

**v5 关键**（对齐 FlaxEngine `PS_CombinePass`）：
```hlsl
float3 specularColor = lerp(0.04f, baseColor.rgb, metallic);  // GetSpecularColor（金属=albedo/非金属=0.04）
float3 fresnel = specularColor + (1 - specularColor) * pow(1 - NoV, 5);
float roughnessFade = (1 - roughness)²;
float3 envBRDF = fresnel * roughnessFade;
float3 finalColor = baseColor + ssrSample.rgb * envBRDF * ssrSample.a;  // 加法（BRDF 物理权重）
```

## 三、多轮问题修复记录

| 问题 | 根因 | 修复 |
|:--|:--|:--|
| SSR system 不可用（无命令） | SsrRenderer PSO 缺 SampleDesc.Count=1（#685）→ Initialize false | 补 SampleDesc；`IASetPrimitiveTopology`（#219） |
| 反射图全黑（早期） | root constants cbSSR 绑定 → CBV 化 | 根签名 root constants → CBV（UPLOAD 缓冲） |
| 反射图全黑（P0-P3 后） | P1 固定 8px 步长 + `traveled>dirLen` break → 短投影全未命中 | 步长自适应（min(8, dirLen×0.25)） |
| 反射图全黑（线性深度） | 固定线性阈值 2.0 世界单位太严（远处永不命中） | NDC 深度差 + 步长自适应误差（FlaxEngine） |
| 水面无倒影 | water.hlsl 用世界平铺 UV（pin.TexCoord）采样屏幕反射图 → 错位 | 屏幕 UV（pin.PosH/尺寸） |
| SSR 全场景"镜子感/颠倒/变灰" | 反射镜像替换过强 / 合成公式多轮调参 | v5 FlaxEngine BRDF 公式（当前） |
| SSAO 崩溃（ComputeAO） | Editor 缺 BuildRandomVectorTexture → 空 SRV | 补 BuildRandomVectorTexture |
| SSAO 尺寸错位 → 反射图垃圾/颠倒 | SSAO OnResize 用窗口尺寸（vs viewport） | SSAO OnResize 迁移到 viewport 尺寸 |
| SceneColor 合成后颠倒 | RenderDoc 实证：基底正常/反射图镜像正确 → 方向或合成公式 | **2026-08-13 Y 翻转修复后重新打开验证**（SSR.hlsl TraceReflection uv0/uvEnd 缺 NDC→UV Y 翻转——与 HZB 剔除同根因，见 BugFix_HZB_NDC_UV_YFlip.md；若仍异常再查合成写入链路） |

## 四、当前状态（2026-08-12 末）

- **代码已实施**：SSR PASS + 反射图 + 全场景合成（v5 FlaxEngine）+ 水面接入 + SSAO 开启（EditorSsaoRenderSystem + SetEnabled + BuildRandomVectorTexture + OnResize 迁移 viewport）；
- **待人工编译验证**：v5 FlaxEngine 合成公式（非金属反射物理弱 → 底色完整）——若仍"颠倒/变灰"，则方向问题在合成写入链路（VS/视口/RTV）或反射图内容（RenderDoc 确认 EID 1980/2030 pass 身份）；
- **待办**：`Docs/todos/SSR_Todo.md`（双边滤波上采样 P1、接触阴影 P2、反射图 mip 链 P2、屏幕外补偿 P3、视角稳定 P3）。

## 五、RenderDoc 关键观察（定位依据）

- 反射图 `Ssr_ReflectionMap`：镜像正确（SSR 屏幕空间镜像理所当然）、内容=场景反射（黄绿=场景植被）；
- 基底 `WindowFrameResources_PreWaterSceneColor`：= SSR 前 sceneColor（正常）；
- 异常输出：EID 1980 黄绿（0.663/0.773/0.204）、EID 2030 纯白（HDR 1.47/1.54/1.15）——**pass 身份待确认**（SSR Composite / Sky / 其他）。

## 六、过曝与材质处理（2026-08-12 后续）

### 6.1 画面过曝（与 SSR 无直接增亮——根因链）

| 环节 | 实证 | 判断 |
|:--|:--|:--|
| 引擎无色调映射 | grep 仅 FidelityFX 内部 Tonemap，引擎 PostProcess 未接 | ⚠️ HDR 输出（可 >1）直出 R8G8B8A8 交换链 → 亮部 >1 截断 → 过曝（长期缺失，与场景无关） |
| 场景环境光 1.0 | `sceneEnvironment.ambient.ambientLight = [1,1,1,1]`（City/City4） | ⚠️ 全强度 → ambient = 1.0×albedo 过强 |
| SSR 改造 | 回顾改动（环境光降/SSR 关闭/SSAO 暗）全部降亮 | ✅ 未增亮（用户怀疑排除） |

**修复（用户定案：改场景文件，无需编译）**：`ambientLight` 强度 w **1.0 → 0.3**（保留色相）——已应用到 **City4 与 City** 两个场景。

### 6.2 场景材质差异化（打破同质化）

**背景**：转换器（`XFileParser`/`MapSceneConverter`）**具备且正确使用 .x 材质解析**（DiffuseColor/Shininess/Specular/Emissive 发光全提取 + `shininess→roughness`/`specular→metallic` 映射已实现）；**但 UKW 老 .x 仅 DiffuseColor + 纹理，无 PBR 参数** → assimp 默认值（power=5→roughness 0.1667、specular=0→metallic 0）→ **同质化是原始格式限制，非转换器 bug**；`baseColor=1.0`（纹理 tint）是 PBR 标准（非问题）。

**实施（City4.scene.json，18 个材质按纹理语义分组）**：

| 分组 | 纹理 | roughness | metallic |
|:--|:--|:--|:--|
| 路面/沥青 | road2/road/asfa/asfa2 | 0.7 | 0 |
| 树木/地面 | gairoju/tree/grs | 0.8 | 0 |
| 建筑 | build02-06/build03/build085_2/biru_001 | 0.5 | 0.1 |
| 墙壁/石头 | wall14/kabe17/isi | 0.6 | 0 |
| sea（保持） | sea | 0.0526 | 0.39 |
| build03（保持） | build03 | 0.2 | 0.07 |

**核查**：18 个材质 roughness 分布 0.5×6/0.6×3/0.7×4/0.8×3/0.2×1/0.0526×1——无 0.1666 残留。

### 6.3 SSR 合成方向问题（2026-08-13 Y 翻转修复后重新打开）

- **2026-08-13 重新打开**（`Editor.cpp` `kSsrCompositeEnabled=true`）：Y 翻转修复（SSR.hlsl TraceReflection uv0/uvEnd）后重新验证——此前"SceneColor 颠倒/全屏 SSR 异常"疑为同一根因（NDC→UV Y 未翻转 → 反射步进采样错位）；
- **待人工编译运行验证**：合成后场景应正常（非金属反射物理弱、底色完整）；若仍"颠倒/变灰" → 反射图内容或合成写入链路（RenderDoc 确认 EID 1980/2030 pass 身份）；
- **SSAO 已启用**（EditorSsaoRenderSystem + SetEnabled + BuildRandomVectorTexture + OnResize 迁移 viewport——遮蔽立体感正常）。

### 6.4 当前状态（2026-08-13 更新）

- ✅ 过曝缓解：场景文件环境光 0.3（City4 + City，无需编译）；
- ✅ 材质差异化：City4 18 个材质（纹理语义分组）；
- ✅ **SSR 合成重新打开**（Y 翻转修复后验证，2026-08-13）；水面倒影保留；SSAO 启用；
- 📋 **帧率诊断（2026-08-13）**：日志实证 City 场景帧率下降（60 → 40-47 FPS）——根因疑为**候选实例数激增**（Verify total 354~467 → 1170~1404，CullParams instances=1308），剔除率本身正常（41.7~64.4% vs 基线 28.8~65.1%），0 error/warning——非 HZB/SSR 代码回归，待同条件复测确认（详见 `Docs/todos/SSR_Todo.md` 帧率诊断记录）；
- 📋 待办：`Docs/todos/SSR_Todo.md`（双边滤波 P1、接触阴影 P2、反射图 mip P2、屏幕外补偿 P3、视角稳定 P3）。
