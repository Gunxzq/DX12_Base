# VFX 路线图：雨粒子 / 景深 / 体积雾（档位与落地清单）

> 状态（2026-12-03）：**规划文档**。雾效已落地（见 `FogSystem.md`）；本文档覆盖
> ①雨粒子（浅→深四档）②景深（三档 + 插入点/CoC 来源）③优先级与降级档位表。
> **落地待定档位**：A = T0+T1+景深浅；B = T1+T2；C = T3（需 T2 先行）。

---

## 一、现状与既有可复用设施（决定"浅"有多浅）

| 设施 | 现状 | 对雨/景深的意义 |
|:--|:--|:--|
| 粒子系统 | **零实现**。`.particle` 资产类型仅预留（`AssetType` 已从 CORE 删除，类型语义按"loader 入口 + 字段 `IsValid()`"判定）；`FrameResourceTypes.h` 的 `Particle`（48B：Position/Life/Velocity/Size/Color/Rotation）是**死代码** | 没有历史包袱，但也没有现成资产/构建器 |
| 公告牌 GPU 链路 | `BillboardRenderer::DrawBillboardIndirect` + `BillboardParams(Width,Height,Mode,TexIndex)` + VS 展开三角板、`CullMode=NONE`；模式 `AxisY/Full/Spherical/XCross`（**无速度拉伸**） | T1 可直接沿用"实例参数 + VS 展开"范式，只差拉伸模式 |
| 半分辨率自建 RT | `SsrManager` 范式：`Initialize(device,heaps,w,h,heapTag,format)` + `Allocate(heapTag, PartitionType::Rtv/Texture)` + `Execute/Composite` | 景深的 CoC/模糊链照抄即可 |
| 深度可用性 | 水 pass 绑 `gSceneDepth : t11` + `LinearDepthFromNDC` 助手（岸线渐隐） | 雨丝软相交（soft particle）与景深 CoC 都直接复用 |
| 透明相位 | `RenderPhase::Transparent` 当前只有水（`SrcAlpha/InvSrcAlpha`，`WaterRenderer`） | 雨排在水之后；混合/PSO 状态有现成模板 |
| 雾 | `ApplyAnalyticFog`（`Shaders/Fog.hlsl`，无 register 绑定） | 雨丝着色器直接 include 即可被雾影响 |
| 相位链 | `… → SSR → Billboard → Transparent → PostProcess(天空) → TAA → LdrProcess(Bloom+Tonemap) → FSR3` | 雨/景深都要在 **TAA 之前**、HDR 空间 |

## 二、雨粒子：四档分级与验收口径

| 档 | 名称 | 实现要点 | 工作量 | 验收口径 |
|:--|:--|:--|:--|:--|
| **T0** | 屏幕空间雨幕 | 2 层滚动雨丝噪声 + UV 按相机速度拉伸；叠在透明之后、TAA 之前 | 0.5~1 天 | 开关即见效、CPU 侧零开销、可作降级档；已知限制：无遮挡、近看穿帮 |
| **T1** | GPU 实例化雨丝 | 相机周围盒内 **GPU 回绕**（`frac(seed - t*speed/boxH)`，无 CPU 模拟）；VS 速度对齐拉伸四边形；soft-particle 深度渐隐 | 1~2 天 | **✅ 2026-12-03 已实现**（轮廓改为 PS 程序化生成 → **不依赖任何纹理资产**）；验收：1 万雨丝 @1080p <0.3ms、穿地面/建筑无缝、随相机不闪、受雾影响 |

> **T1 ≠ 粒子系统**（2026-12-03 用户澄清）：T1 复用的是公告牌的**渲染范式**（实例参数 + VS 展开四边形），
> 产出物是"**实例化雨丝 / 环境效果**"——没有发射器、没有生命周期、没有相互作用，**不构成粒子系统**。
> 真正的粒子系统从 **T2** 开始（`.particle` 资产 + 发射器 + 生命周期 + 碰撞/溅射）。
> 因此不要把 T1 的实例数据格式当成粒子资产格式；T2 落地时两者并存（雨 = 环境效果，粒子 = 数据驱动系统）。

> **T0/T1 的纹理依赖（2026-12-03 现状）**：引擎当前**没有雨丝纹理资产**。首选方案是
> **程序化生成**（PS 里解析生成细长拖尾 + 随机相位，零外部资产、零采样成本可控），
> 不阻塞 T0；临时替代可以借用现有水纹理（`Content/Textures` 已有资源），但观感是"水纹雨"，
> 只作占位、不作交付形态。
| **T2** | CPU 粒子系统 v1 | `.particle` 复合资产 + ECS 组件 + `ParticleRenderItemBuilder`（新桶 `"particle"`）+ 发射率/寿命/重力/地面溅射 | 3~5 天 | 参数可配且可存进场景；雨/雪/雾共用同一系统 |
| **T3** | GPU 驱动粒子 | CS 模拟 → 紧凑 → `ExecuteIndirect`；风场、雷电闪光、湿表面响应、与体积雾耦合 | 1~2 周 | CS 模拟 + GPU 计数；天气联动 |

> 关键取舍：**T1 不做 CPU 剔除**（雨丝就在相机周围盒内，交给 VS/回绕），T3 才进剔除层。

## 三、雨 Tier1 文件级落地清单（**✅ 2026-12-03 已落地**）

**实现现状**（与下表规划一致，差异点已标注）：

| 项 | 实际落点 |
|:--|:--|
| 着色器 | `Shaders/Rain.hlsl`：`SV_VertexID`/`SV_InstanceID` 生成四边形（**无 VB/IB、无 input layout**）；**PS 程序化雨丝轮廓**（横向软边 + 首尾淡出）→ **不需要雨丝纹理**；soft-particle 用主深度做 NDC 深度差淡出；`include "Fog.hlsl"`（`cbFog` 走 **b3**） |
| 渲染器 | `Engine/Renderer/Pipeline/RainRenderer.h/.cpp`：根签名 = b0 RainParams / t0 实例缓冲（**根 SRV**）/ t1 深度（描述符表）/ b3 雾 + 静态采样器 s0 PointClamp；PSO = `CULL_NONE`、深度**测试开/写关**、反向 Z 用 `GREATER_EQUAL`、`SrcAlpha/InvSrcAlpha` 混合、RTV=HDR 场景色、DSV=主深度格式 |
| 数据 | 实例 12288 条（32B/条，**持久 UPLOAD 缓冲**，只初始化一次）；常量 128B 持久 UPLOAD 缓冲（每帧 Map 写） |
| 相位/接线 | `EditorRenderPipelineSystems.cpp` 注册 `EditorRainRenderSystem`：`RenderPhase::Transparent`、**依赖 `EditorWaterRenderSystem`**（雨在水之后）；入口 `sceneColor COMMON→RENDER_TARGET`、深度 `COMMON→DEPTH_READ\|PIXEL_SHADER_RESOURCE`，出口**对称恢复**（规则 10）；early-return 全在 Acquire 之前（规则 26） |
| 生命周期 | `Editor.h` 成员 + `Editor.cpp` 初始化 + 视口 `OnResize` 同步（1/width、1/height 用于屏幕 UV） |
| 参数入口 | `RainRenderer::Params`（下落速度/盒高/水平半宽/风倾角/雨丝长宽/不透明度/强度/淡出范围/开关），当前用代码默认值；后续可接 `sceneEnvironment.weather` |

> 与规划表的差异：①轮廓改程序化（原计划要雨丝纹理，引擎没有该资产）；②不引入 `BillboardMode::Stretched`
> ——雨丝有自己的着色器与 PSO，比改造公告牌链路更干净；③不做任何 CPU 剔除（雨丝就在相机盒内）。


| 文件 | 新增/改动 | 内容 |
|:--|:--|:--|
| `Shaders/Rain.hlsl`（新） | VS + PS | 实例数据（`seedPos` / `speed` / `length` / `width`）→ 速度对齐拉伸四边形（相机朝向 × 下落方向）；`cbPass`(b1) 取相机与时间；`cbuffer cbRain : register(b2)`（强度/风/雨丝长宽/相机跟随盒尺寸）；`cbuffer cbFog : register(b3) { FogParams gFog; };`（复用 `Fog.hlsl`）；soft fade 由 `gSceneDepth`(t11) + `LinearDepthFromNDC` |
| `Engine/Renderer/Pipeline/RainRenderer.h/.cpp`（新） | 渲染器 | 根签名：b0 物体/全局、b1 pass、b2 rain params、b3 fog、t11 深度、t0 雨丝纹理 + 采样器；PSO：`SrcAlpha/InvSrcAlpha`、`CULL_MODE_NONE`、深度测试开/写关；`UpdateCB()` + `Draw(count, instanceSRV)` |
| 实例缓冲 | 持久资源 | `GpuResourceManager::CreateBuffer`（8192~20000 条），UPLOAD 初始化后不再改（种子固定，回绕在 GPU 里做）——**避免每帧上传** |
| `Editor/EditorLib/Core/Systems/EditorRenderPipelineSystems.cpp` | 加法 | 新 system `EditorRainRenderSystem`：`renderPhase = RenderPhase::Transparent`、`.DependsOn("EditorWaterRenderSystem")`（水之后）；绑定 pass/fog/depth/纹理后 `Draw` |
| `Editor/EditorLib/Core/Editor.cpp` | 加法 | `RainRenderer::Initialize()` + `OnResize` |
| 资产 | 新增 | 雨丝纹理（一条细长拖尾 + 随机相位，DDS；或先程序化 1D 噪声代替） |
| 参数入口 | 新增（轻） | `WeatherManager`（对齐 `FogManager` 形态：单例 + Params + `GetCBAddress()`），先只含 rain 强度/风/雨丝长宽；后续 `.particle` 资产接它 |

注意点：
1. **不能抢雾的槽**：新 pass 的根签名里 fog 用 `b3`（该 pass 没有 `cbWater`，无冲突）；`lighting=b3 / sky=b3 / water=b4` 的既有约定不受影响。
2. **软相交必须做**：半透明不写深度，雨丝穿地面会硬切。
3. **TAA**：雨丝高频，先接受 TAA 拖影（有 AA 更稳）；若拖影明显，再给雨 pass 单独输出 velocity 或让 TAA 跳过该区域。
4. **湿表面**：先用手动材质参数（roughness↓、反射↑），不引入新系统。

## 三.5 天气参数（场景文件配置，2026-12-03 已接线 · 运行时验证：效果明显）

雨参数**由场景文件驱动**（不接编辑器 UI），四端一致，与雾同款：

```
sceneEnvironment.weather.rain            (JSON)
  → SceneDescription.h：RainDesc（全字段 j.value 容错）/ WeatherDesc / SceneEnvironment.weather
  → SceneConstructor：灌入 WeatherManager::SetRainParams（**雨参数唯一来源**，Renderer 单例）
  → EditorRainRenderSystem：每帧 GetRainParams() → RainRenderer::SetParams
  → EditorSceneManager::ExportToDescription：从 WeatherManager 回写 JSON（保存闭环）
```

| JSON 字段（`weather.rain`） | 默认 | 语义 / 调参指引 |
|:--|:--|:--|
| `enabled` | `true` | 天气开关。默认开（保持"当前已有雨"的行为）；不想下雨的场景显式写 `false` |
| `intensity` | `0.6` | 0..1 实例比例（**性能与密度**双旋钮）：0.3 省性能、1.0 最密 |
| `fallSpeed` | `18` | 下落速度 m/s，越大越"暴雨" |
| `boxHeight` | `24` | 竖直回绕范围 m；越小越"薄雨云"，过小会出现循环感 |
| `boxHalfWidth` | `22` | 水平覆盖半宽 m；相机周围多大范围有雨 |
| `windAngle` | `0.35` | 风倾角 rad（0=垂直下落），越大越斜 |
| `streakLength` | `1.6` | 雨丝长度 m（配合 `fallSpeed` 决定"拉丝感"） |
| `streakWidth` | `0.035` | 雨丝宽度 m，过大像塑料条 |
| `opacity` | `0.35` | 不透明度，过大在亮天空下会发白 |
| `fadeNDC` | `0.02` | soft particle 淡出范围（NDC 深度差），越小越贴近硬切 |

示例：

```json
"weather": {
    "rain": {
        "enabled": true,
        "intensity": 0.6,
        "fallSpeed": 18.0,
        "windAngle": 0.35,
        "streakLength": 1.6,
        "opacity": 0.35
    }
}
```

> 后续扩展（snow / dust / wetness）都加 `WeatherDesc` 的字段 + `WeatherManager` 一份参数，
> **不要再往 `RainRenderer` 里塞参数副本**（它的 `Params` 已 `using` 到 `WeatherManager::RainParams`）。



| 档 | 实现 | 工作量 | 备注 |
|:--|:--|:--|:--|
| 浅 | 半分辨率固定 tap 圆盘 + 近/远两段线性 CoC | ~1 天 | 能出片，边缘有硬过渡 |
| 中 | 真实 CoC（光圈 N / 焦距 f / 对焦距离）+ down/up + **前景 dilation** | 2~3 天 | 业界标准；需编辑器"对焦距离/光圈"控件 |
| 深 | scatter-as-gather bokeh（golden-angle + 抖动）+ 时域降噪 + 透明参与 | 3~5 天 | 依赖 TAA 配合 |

**插入点**：`PostProcess(天空)` 之后、`TAA` 之前（HDR 空间）。理由：晚于透明与天空才能对整个画面做模糊；
早于 TAA 才能被抗锯齿与时域稳定。若后续上 Froxel 体积雾，顺序为 `雾 → 景深 → TAA`（体积雾也是受景深影响的介质）。

**CoC 来源（按实现难度递进）**：

1. 线性深度 + 两个距离阈值（浅档：`focusRange/nearBlur/farBlur`）；
2. 镜头参数（中档）：`CoC = |z - focus| / z × apertureScaled`，编辑器暴露"对焦距离 / 光圈 / 焦距"；
3. 与 TAA 共享 jitter/velocity（深档），避免模糊抖动。

**顺序与数据约束**：

- 需要读 scene color → 走"先拷贝再采样"（SSR 的 `gSceneColorBase` 手法）；或用两次混合（景深不适用，必须读原色）；
- 深度用主 G-buffer 深度（`t25` 约定）；**透明物体（水）不在深度缓冲里**，会被当远景处理 → 需单独标记或接受现状；
- 半分辨率链自建 RT（照抄 `SsrManager`），`HeapTag` 必须与消费端一致（规则 17）。

## 五、优先级与降级档位表

| 质量档 | 雨 | 景深 | 体积雾 | 说明 |
|:--|:--|:--|:--|:--|
| Low | T0 屏幕雨幕 | 关 | 关（解析雾替代） | 集显/低端 |
| Medium | **T1 实例化雨丝（默认）** | 浅档 | 关 | 主流档 |
| High | T1（雨丝数量上调） | 中档 | 关（暂缓） | 独显 |
| Ultra | T3 GPU 粒子 | 深档 | Froxel 标准档 | 关键镜头/截图 |

建议的落地顺序：**T0+T1（2~3 天）→ 景深浅档（1 天）→ T2（按需）→ 景深中档 → T3/Froxel**。
理由：T1 几乎全复用现有链路（公告牌范式 + 透明相位 + 雾 + 深度渐隐），单位工作量观感收益最高。

## 六、待决策

1. 雨档位：**A**（T0+T1+景深浅，3~4 天）/ **B**（T1+T2，5~7 天）/ **C**（T3，2 周级）；
2. 雨参数入口：先做轻量 `WeatherManager` 单例（对齐 `FogManager`），还是直接上 `.particle` 资产（T2 一并做）；
3. 景深是否与雨同批：同批可共用"半分辨率链"与深度的接线经验，但两者都会改写透明/TAA 附近相位，**建议错开验证**。

## 七、风险

- **T1 的视觉硬伤**：雨丝是"贴在盒子里的假雨"，对着光源/近距离会看出重复图案 → 用随机相位 + 多层不同速度缓解；
- **半透明排序**：雨与水都在 Transparent，雨必须后画（`DependsOn` 水系统），否则水面倒影里没有雨；
- **性能**：1 万雨丝 = 1 万×2 三角形，overdraw 是主要成本；半分辨率或按屏幕覆盖率裁剪是后续优化点。

## 八、材质 Flag 体系（2026-12-03 设计，**未实施**）

**动机**：目前"湿地面/涟漪"用**世界法线朝上**做代理判定（零成本、够用），但它无法区分
"柏油路 / 草地 / 屋顶 / 水面"。要精确控制（只湿路面、水坑遮罩、金属分类、材质驱动剔除/LOD），
需要材质级标志位。用户已认可该方向价值（"应该存在不止这点的广泛运用可能性"）。

### 现状（改动前）

| 位置 | 内容 |
|:--|:--|
| G-buffer | Target0 Albedo(RGBA8) / Target1 Normal(RGBA16F) / **Target2 Material(RGBA8)：R=Metallic G=Roughness B=AO A=probeIndex(8bit)** / Target3 WorldPos(RGBA16F) |
| 材质常量 | `MaterialConstants`(C++) ↔ `MaterialData`(HLSL) 有 BaseColor/Metallic/Roughness/AO/Alpha/Emissive/贴图索引，**没有 flags 字段** |
| 光照消费 | `lighting.hlsl` 只从 Target2 取 metallic/roughness/ao/probeIndex → **无空闲通道** |

### 三种落点（按改动面排序）

| 方案 | 做法 | 代价 | 适用 |
|:--|:--|:--|:--|
| **A（推荐短期）** | 复用 `mat.a` 位域：probeIndex 8bit → **6bit(≤63 探针) + 2bit flags**（bit0=地面 bit1=金属等） | 零新增 RT；需改打包/解包两处 + probe 上限降到 63 | 只需 2~4 个粗分类（湿润/涟漪/水坑/金属） |
| B | 新增一张 `R8_UINT` G-buffer 专放 flags | 加 RT + PSO/描述符/带宽，但语义最干净 | 分类 ≤ 8 bit 且愿意加带宽 |
| **C（推荐长期）** | G-buffer 加 `R16_UINT materialIndex` → 光照 PS 查材质 StructuredBuffer 拿任意 flags | 改动最大（G-buffer + 光照 SRV + 材质 SB 索引一致性），但**永久解决**分类扩展 | 分类会持续增加（地面/水坑/植被/玻璃/金属/自发光…） |

### 四端一致性清单（实施时逐项核对，规则 23 同款）

1. `MaterialDesc`（JSON）新增 `flags`（或语义化布尔：`isGround/puddles/wet`），**`j.value` 容错**；
2. `MaterialConstants`(C++) ↔ `MaterialData`(HLSL) 增 `uint Flags`（同偏移、16B 对齐不变）；
3. 不透明 PS（`color.hlsl`）把 flags 打包进 G-buffer（方案 A 的 `mat.a` 位域，或方案 B/C 的新 RT）；
4. `lighting.hlsl` 解包 → 湿润/涟漪/水坑/SSR 权重按 flags 精确选择；
   同时保留"法线朝上"作为**旧资产 fallback**（没有 flags 的材质照现在的行为走）；
5. 导出回写：`EditorSceneManager`/材质保存路径同步写 `flags`。

### 与已实现效果的衔接

- 湿润/涟漪当前判定：`smoothstep(0.55, 0.90, N.y)`（见 `lighting.hlsl`）——**不改也能用**；
- 接 flags 后：`isGround ? wetness : (法线朝上 ? wetness*0.3 : 0)`，即"有标记信标记，无标记退法线"。

## 九、镜头水滴（**✅ 2026-12-03 已实现** · 屏幕空间实例化贴片，**不新增 pass**）

**实现方式与下面原始设计的差异**：最初设想"读 sceneColor 再折射"的独立全屏 pass，但那需要先把场景色拷一份
（同一 RT 不能同时读+写），一次全屏 copy + 一次全屏 draw ≈0.4ms 且要多一张 RT。实际改成**屏幕空间实例化贴片**：
每滴一个 4 顶点小四边形（`SV_VertexID` 生成；位置/大小/相位全由 `SV_InstanceID` 的 hash 决定，**零实例缓冲**），
画在**雨丝同一个 pass 里**（只切 PSO，根签名/常量复用），alpha 混合叠出"镜头挂水珠"的观感。
代价：没有真实 UV 折射（观感近似）；收益：不新增 pass、不读场景色、不新增 RT。

| 落点 | 内容 |
|:--|:--|
| `Shaders/Rain.hlsl` | `LensDropVS` / `LensDropPS`：屏幕空间四边形 + 程序化水滴（主体 `smoothstep` + 边缘光环 + 高光点），按 `h/w` 校正保持圆形，缓慢漂移 |
| `RainRenderer` | 第二个 PSO `m_lensPso`（`DepthEnable=FALSE` 屏幕叠加，混合沿用雨丝的 alpha 混合）+ `DrawLensDrops()`；参数走 `RainConstants.LensParams`（尺寸/不透明度/启用） |
| 编辑器 | `EditorRainRenderSystem` 在 `rain.Draw()` 之后调用 `rain.DrawLensDrops()`（同一命令列表） |

参数：`RainRenderer::LensParams`（`enabled / count=28 / size=0.055 / opacity=0.55`），当前为代码默认值，
后续可并入 `sceneEnvironment.weather`（与 rain 同款四端）。

### 原始设计（历史，未采用）

**为什么最初没和雨丝放一起**：雨丝 pass 绑的是 sceneColor **RTV**（不能同时当 SRV 读），
镜头水滴必须"读屏幕色 → 折射偏移 → 写回"，要么先拷贝一份 sceneColor（SSR 的
`gSceneColorBase` 手法），要么走"拷贝 → 后处理 → 覆盖"的独立 pass。

**建议形态**（与用户建议一致的合并原则）：

- 新增 `WeatherPostProcess` 一个全屏 pass，参数打包进**一个 CB**（`gRain`/`gRipples`/`gLensDrop` 开关 + 强度 + 时间）；
- 输入：sceneColor 拷贝（或 LDR 链上处理）、主深度；输出：写回 sceneColor；
- 镜头水滴用**程序化噪声遮罩**（`Fog.hlsl` 里已有 `FogValueNoise`，可复用）而非纹理资产
  —— 与 `BlankTextureProvider` 的分工：它只提供 1x1 White2D / 1x1×6 BlackCube 兜底，
  **不提供噪声图**；若将来想要"预烘焙水滴图"，应扩展它（新增 `Noise2D` 条目）而不是各自硬编码；
- 性能：一个全屏 draw + 若干采样，1080p ≈0.2ms；低端可整体关掉。

## 十、解析雾进阶玩法：与现状对比与可行性（2026-12-03 评估）

四条"少数学换大观感"的建议逐条对照当前实现（`Shaders/Fog.hlsl` + `FogManager`），
结论（**2026-12-03 当日落地**）：**① 已实施 / ② 已实施 / ③ 已补齐 / ④ 保持可选**。

| 建议 | 当前状况 | 差距 | 成本 | 结论 |
|:--|:--|:--|:--|:--|
| ① 高度雾**多层叠加**（全局雾 + 极低空贴地雾） | 已有单层**指数高度雾**（`exp(-(y-y0)·falloff)`）+ 近地 `ApplyGroundMist`（高度带 × 噪声 × 向雾色 lerp） | 贴地雾目前是"**近景混色**"，不是真正的**第二层指数衰减 + 独立密度/颜色** → 做不到"地面浓、20 米高清晰"的干净分层 | 半天：`FogParams` 扩一个 `float4 MistLayer`（密度/falloff/颜色权重/开关）+ `ApplyAnalyticFog` 里算第二个 τ | **✅ 已实施（2026-12-03）**：`FogParams.MistLayerParams`（x 密度 / y falloff / z 层色权重 / w 开关）+ `ApplyAnalyticFog` 叠第二层 τ，两层按**光学厚度加权**混色（贴地层色偏冷灰蓝） |
| ② 视距/密度**时间平滑**（雨天过渡 3~5s） | `maxViewDistance` 每帧从 `FogManager::Params` **直读**，天气切换是瞬间的；剔除截断距离随之瞬间变化（远端 popping） | 缺"目标值 → 当前值"的 lerp 状态 | 半天：`FogManager` 内部存 `target/current` 两套（density / maxViewDistance），`Update` 里按 `1-exp(-dt/k)` 逼近；**平滑本身就顺带治好了截断硬跳** | **✅ 已实施（2026-12-03）**：`FogManager` 内 `m_currentDensity/m_currentMaxViewDistance` 指数逼近（τ=1.2s），上传常量与 `GetMaxViewDistance()` 都用**当前值** → 剔除截断距离随天气缓变、远端无硬跳 |
| ③ 太阳方向影响雾色（Mie 近似） | **已实现**：`ApplyAnalyticFog` 用 `FogPhaseHG(cosθ, g)` 相位函数 × 太阳色 → 逆光看雾更亮更暖 | 只差"背光时向 ambient 冷色偏移"这一档 | 几行（`FogParams` 里已有 `SunDirection`，ambient 需额外传入） | **✅ 已补齐（2026-12-03）**：逆光沿用 HG 相位散射；新增背光冷色偏移 `lerp(mixedFogColor, mixedFogColor*(0.78,0.88,1.05), backLit*0.35)`，零额外通道 |
| ④ 屏幕空间**噪声扰动**雾浓度 | 现有噪声是**世界空间 XZ**，且只作用于近地 `ApplyGroundMist`；远处雾浓度完全均匀 | 缺"全屏流动云雾"（会在远处显得塑料） | 1 天：`lighting.hlsl` 里用屏幕 UV + 时间做 2 层程序化噪声扰动 τ（**无需纹理**）；但 `sky.hlsl`/`water.hlsl` 的雾路径要同步，否则三处观感不一致 | **可选**（性价比不错，但要注意三处一致 + 与 TAA 的稳定性） |

### 雨天参数配方（现有参数即可表达，无需改代码）

1. `fog.color` 偏冷偏暗（如 `[0.42,0.47,0.55]`）、`fog.density` 加大（0.03~0.04）；
2. 贴地雾拉满：`mistEnabled=true`、`mistHeight≈2.0`、`mistDensity≈2.2`；高层靠 `heightFalloff` 快速衰减；
3. `fog.maxViewDistance` 与 `endDistance` 同步收紧（**必须 ≥ end**，例如 end=180 / maxView=200）；
4. 全局环境光调暗偏蓝、太阳强度减弱 → 走场景 `sceneEnvironment.ambient` 与方向光参数（美术侧，非雾代码）；
5. 远端截断的"生硬感"靠 ③ 的太阳散射（已实施）+ ② 的距离缓变（已实施）掩盖；④ 屏幕噪声仍可选。

### 落地状态（2026-12-03）

- **① 多层高度雾：✅ 已实施** —— `FogConstants.MistLayerParams`（密度/falloff/层色权重/开关）+ `ApplyAnalyticFog` 第二层 τ，两层按光学厚度加权混色。
- **② 时间平滑：✅ 已实施** —— `FogManager` 的 `m_currentDensity / m_currentMaxViewDistance`（τ=1.2s），常量上传与 `GetMaxViewDistance()` 都取当前值，剔除截断距离同步缓变。
- **③ 太阳方向影响雾色：✅ 已补齐** —— 逆光沿用 HG 相位散射（早已有），新增背光冷色偏移。
- **④ 屏幕空间雾噪声：仍可选、未做** —— 现有的近地噪声是**世界空间**；全屏流动云雾需同步 `sky/water` 的雾路径（1 天，看是否觉得塑料再定）。
- ①②③ 全程**没有新增 pass、没有增加带宽**：只扩了 `FogParams` 一个 `float4` + `FogManager` 的 C++ 平滑状态。

## 十一、动态环境 / 生态联动：7 条建议的现状与可快速推进项（2026-12-03 评估）

对照"湿地面 + 雨 + 雾 + 闪电"这套已落地的东西，7 条建议里结果如下：
**①②③④ 全部已实施（2026-12-03，均在已有 pass 内、零新增 pass）**，⑤ 需规划、⑥⑦ 待定。
**纹理依赖项一律搁置**（用户定案）：Puddle Mask 贴图、预烘焙水滴图、云贴图等方案不采用，
全部改为**程序化噪声**（复用 `FogValueNoise`）——这也顺带避免了新资产管线的开销。

| 建议 | 当前状况 | 差距 | 成本 | 结论 |
|:--|:--|:--|:--|:--|
| ① 湿地反射与**积水（Puddles）** | wetness 已实现（法线判定 → roughness↓ / albedo↓ / 轻微 metallic） | 缺"积水区域 = 镜面 + 强涟漪"的**遮罩** | 半天：`lighting.hlsl` 里用世界 XZ + 噪声阈值做程序化 puddle mask → 该区 `roughness→0`、涟漪幅度 ×2（**无需纹理**） | **✅ 已实施（2026-12-03）**：`lighting.hlsl` 里世界 XZ 两层噪声 → `smoothstep(0.52,0.64)` 阈值化成片水洼；水洼区 `roughness→0.015`、去金属、albedo 更暗偏水色，涟漪幅度 ×2.8 |
| ② 镜头特效（雨滴 + 湿镜头暗角） | 镜头水滴已实现（screen-space 贴片，与雨同 pass） | 缺"湿镜头暗角/通光下降" | 半天：同 pass 再画一个全屏 quad | **✅ 已实施（2026-12-03）**：`LensVignetteVS/PS` + 第三个 PSO（关深度），强度走 `LensParams.x`，边缘 `smoothstep(0.55,1.30)` 收口 |
| ③ 风与植被互动 | 树是公告牌代理（VS 展开四边形），`cbPass` 的 `gTotalTime` 在 billboard 着色器可用 | 无风摆 | 1~2 小时：Billboard VS 里按实例 hash 相位做 `sin(t·f + φ)` 顶部偏移（只影响上半段，根部不动） | **✅ 已实施（2026-12-03）**：Billboard VS 里相位 = 实例世界位置 hash，摆幅 ∝ 高度²（根部固定、树冠最大），`sin(t·1.7+φ)` 横向 + `cos(t·1.13+1.7φ)` 微倾 |
| ④ 闪电与动态光照 | **已实现**：`WeatherManager::TickLightning` → `LightManager::SetLightningFlash` → 方向光倍率 + 蓝通道偏冷 | 缺"闪电时雾/雾散射一起变亮" | 半小时：`flash` 值塞进雾常量空闲通道（`SunDirection.w`）→ 雾色/scatter 短暂提亮 | **✅ 已实施（2026-12-03）**：`flash` 走雾常量空闲通道 `SunDirection.w` → `Fog.hlsl` 里雾色 ×(1+1.5·flash)、太阳散射 ×(1+2·flash)，闪电瞬间整片雨幕提亮 |
| ⑤ **平面反射**（SSR 降级版） | 无实现（SSR 有，但水面接入停用；见 `SSR_Todo.md` 阶段 C） | 需镜像相机 + 低分辨率 RT + 材质采样 | 1~2 天；MX330 上比全屏 SSR 便宜、和湿路面/水面最搭 | **需规划**（记录方案，先不动手） |
| ⑥ 动态天空（FBM 乌云 + 天气联动） | `sky.hlsl` 只有地平线融雾 + 立方体贴图 | 缺程序化云层与"雨停放晴" | 半天~1 天：`FogValueNoise` 已可复用，做 2~3 层 FBM 云 + 按 `weather.rain` 调厚度/滚动速度 | **可快速做（中等）** |
| ⑦ 天气联动色调 / 景深联动 | Tonemap 的 `saturation/contrast` 来自 `GetHdrSaturation/GetHdrContrast`（renderer.json）；景深**未实现** | 色调缺"天气偏移"；景深缺整项 | 色调：半天（在 Tonemap 绑定处叠 weather 偏移）；景深：见 §四，1 天 | 色调**可快速做**；景深**依赖先行** |

### 本批落地状态（2026-12-03，四项全部完成 · 零新 pass · 零纹理资产）

| 项 | 落点 | 参数入口 |
|:--|:--|:--|
| **① 积水遮罩** | `lighting.hlsl`：世界 XZ 两层噪声 → `smoothstep(0.52,0.64)` 阈值化成片水洼；水洼区 `roughness→0.015`、去金属、albedo 更暗偏水色，涟漪幅度 ×2.8 | 代码常量（`pp = worldPos.xz * 0.11`、阈值 0.52/0.64） |
| **② 湿镜头暗角** | `Rain.hlsl` 的 `LensVignetteVS/PS` + `RainRenderer` 第三个 PSO（关深度）；同 pass 再画一次全屏 quad | `RainRenderer::LensParams::vignette`（默认 0.55，0 = 关） |
| **③ 树风摆** | `Billboard.hlsl` VS：相位 = 实例世界位置 hash，摆幅 ∝ 高度²（根部固定、树冠最大） | 代码常量（`0.045` 横摆 / `0.03` 微倾 / 频率 1.7、1.13） |
| **④ 闪电联动雾亮度** | `WeatherManager::TickLightning` → `LightManager::SetLightningFlash`（方向光）+ `FogManager::SetLightningFlash`（雾常量 `SunDirection.w`）→ `Fog.hlsl` 里雾色 ×(1+1.5f)、散射 ×(1+2f) | `WeatherManager::LightningParams`（`intensityMul=2.2`、间隔 8~18s） |

仍待推进（按成本）：⑥ 动态天空 FBM 乌云（半天~1 天，程序化、不需纹理）→ ⑦ 天气联动色调（半天）→
⑤ 平面反射（1~2 天，需镜像相机 + 低分辨率 RT）。景深（§四）仍是独立项。


