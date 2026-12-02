# 时域抗锯齿（TAA）

> 状态（2026-12-02 建档 · P1/P1.5/P2/**P3** 均已实施 · **TAA 已锁死**）：✅ **恒开启**（`taa.enabled` 开关已移除，
> 投影抖动恒开、系统无条件注册）。P2 含历史深度/法线失配剔除；契约规则⑤（SSR 掩码）同日接入；
> **P3 速度缓冲已落地**（G-buffer 第 6 槽 `Velocity`，见 §5.5）。
> 前置：`HdrPipeline.md`（HDR 是 TAA 的地基——时域累积必须在 float 缓冲上做，见该文 §0；HDR 已于同日**锁死**）。
> 目标：消除几何/着色锯齿与亚像素闪烁，并为 **stochastic SSR** 的噪点提供时域收敛手段（§8）。

---

## 1. 为什么要 TAA（以及为什么先 HDR）

- 静态几何用 MSAA/超采样代价高；动态内容（树叶、公告牌、水面）只能靠时域累积；
- **累积必须有 float 缓冲**：LDR UNORM 会把 >1 的高光截断，帧间能量丢失 → 亮部"呼吸"、抗锯齿反而引入闪烁；
- 因此顺序是：HDR 管线（已可用）→ TAA；`HdrPipeline.md` §0.1 已定案 **HDR 最终锁死**（不再作为开关）。

---

## 2. 前置条件核查（2026-12-02 实测）

| 项 | 现状 | 结论 |
|:--|:--|:--|
| 投影矩阵构建 | `CameraManager.cpp:206`（`Depth::PerspectiveFovLH`），`ViewProj` 在 `:213` | ✅ 抖动注入点明确 |
| 相机矩阵 → PassConstants | `Editor.cpp:613-615`、`EditorCameraSystem.cpp:309-311` 两处 `XMStoreFloat4x4` | ✅ 两处都要同步写 jitter |
| PassConstants 余量 | `float Pad[3]`（HLSL `float4 gPad[3]`）**全仓无任何 shader 使用** | ✅ 足够放 jitter/prevJitter/reset 标志 |
| 上一帧矩阵 | `Camera::PrevViewProjMatrix`，`CameraManager.cpp:41/69` 维护 | ✅ 重投影可直接用 |
| 深度 | `GetDepthSRV()` 可用（已有 `lighting`/SSR 在采样） | ✅ 邻域/失配剔除有依据 |
| G-buffer 速度通道 | **没有**（5 槽：Albedo/Normal/Material/WorldPos/Emissive） | ⚠️ 一期只做**相机重投影**，动态物体靠深度剔除 |
| 历史缓冲 | 无 | ⚠️ 需新增：两块 viewport 尺寸 `R16G16B16A16_FLOAT`（ping-pong） |

---

## 3. 方案（一期：相机重投影）

### 3.1 抖动（Jitter）

- 序列：**Halton(2,3)**，8 相位循环（`frameIndex % 8`）；
- 幅度：±0.5 像素 → 归一化后写入 **投影矩阵的 `_31/_32`（NDC 平移项）**：
  `Proj.m[2][0] += jitterX * 2/width`，`Proj.m[2][1] += jitterY * 2/height`（Reversed-Z 不影响 XY 平移）；
- 同时写入 `PassConstants`：`jitterX, jitterY`（当前帧）、`prevJitterX, prevJitterY`、`resetHistory` 标志
  （用 `gPad[0]`/`gPad[1]`，C++ 侧 `Pad[0..3]`，四端同步规则 13）；
- 注意：抖动只影响**主相机**的颜色渲染；阴影/反射探针的投影不要抖动（否则阴影边缘抖动）。

### 3.2 Resolve（累积）

对每个像素：

1. 历史采样位置 = **重投影后的未抖动位置 + 上一帧抖动**：`uvHist = prevUV + prevJitter`；
   反投影前也必须先去掉当前帧抖动（`uvUnjittered = uv - jitter`），否则世界点会偏一个亚像素；
2. 用 `PrevViewProj` 把当前世界坐标（由深度 + `InvViewProj` 重建）投影到上一帧屏幕 → 得到真实运动向量
   （相机重投影 = 只有相机运动，静态场景精确、动态物体有误差）；
3. **失配剔除**：历史深度（上一帧深度，需额外保存一份 R32_FLOAT 或复用 depth 历史）与当前重投影深度比较，
   超过阈值（相对误差 ~5%）则丢弃历史；
4. **邻域裁剪**：当前 3×3 邻域 RGB 的 min/max 构成 AABB，把历史裁剪进去（抑制鬼影）；
5. 混合：`out = lerp(history_clamped, current, alpha)`，`alpha ≈ 0.1`（静止时 10 帧收敛）；
   检测到相机静止时可降 `alpha`（更强累积），运动时提高（0.2）降低拖影。

### 3.3 相位排序（**TAA 已独立成相位**，2026-12-02 调整）

```
RenderPhase::TAA（独立相位）：
  EditorAutoExposureSystem（测 sceneColor，不含 TAA/Bloom → 稳定；先于 TAA）
  EditorTaaRenderSystem    ← 依赖 AE（AddDependency(taaId, autoExposureId)）

RenderPhase::LdrProcess（下一相位，此时可并行挂其它后处理）：
  EditorBloomRenderSystem  ← 采样 TAA 结果
  EditorTonemapRenderSystem ← 依赖 Bloom（t0=TAA 结果、t1=AE、t2=Bloom）
```

- 跨阶段顺序由 `FrameDriver` 的相位执行序保证（TAA 阶段 → LDR 处理阶段），不再需要跨阶段 `AddDependency`；
- TAA **必须在 Tonemap 之前**（在 HDR 空间累积），且 **早于平滑类后处理**（Bloom）；
- 自动曝光**测的是未 TAA 的 sceneColor**（有意：避免"TAA 收敛 → 均值变化 → 曝光抖动"的反馈环）。

---

## 4. 已知鬼影源与对策（一期）

| 源 | 现象 | 对策 |
|:--|:--|:--|
| alpha-clip 树 / 公告牌 | 树叶边缘拖影 | 深度+法线失配剔除（一期用深度阈值）；二期可加"着色变化检测" |
| 水面（动态法线/折射） | 波纹拖影 | 水面像素强制降低历史权重（可用 stencil 或材质标记，二期） |
| 快速相机旋转 | 边缘模糊 | 提高 `alpha`、必要时 `resetHistory`（视角跳变超过阈值时整帧重置） |
| SSAO/SSR 半分辨率噪点 | 时域收敛慢 | 二期让它们也走抖动序列（共享 jitter），TAA 顺带收敛 |

---

## 5. 分阶段

| 阶段 | 内容 | 关键风险 |
|:--|:--|:--|
| **P1 ✅ 已实施** | 抖动注入 + 历史 ping-pong + 相机重投影 + 邻域 AABB 裁剪 + 混合 | 拖影/抖动未对齐（jitter 符号错 → 画面"抖"）；历史缓冲状态管理 |
| **P2 ✅ 已实施** | 历史深度（`R32_FLOAT`）+ 历史法线（`RGBA16F`）+ 深度视差剔除 + 法线点积剔除；历史每帧写回 | 三套 ping-pong 的内存与描述符；水面/半透明仍只能靠深度剔除近似 |
| **P3 ✅ 已实施** | **速度缓冲**：G-buffer 第 6 槽 `Velocity`（`R16G16_FLOAT`，UV 空间速度），三个 MRT 着色器写入；TAA 以速度重投影、深度重建作回退 | 蒙皮动画缺"上一帧骨骼位姿"→ 其速度仅为相机运动；水面属透明 pass 不在 G-buffer 内 |

### 5.1 P1 实施记录（2026-12-02）

| 项 | 实现 |
|:--|:--|
| 抖动 | `CameraManager` 内 `HaltonSeq(2,3)` 8 相位，写进**渲染用投影**的 NDC 平移项；另存未抖动 `ProjectionUnjittered / ViewProjUnjittered / PrevViewProjUnjittered` 供重投影 |
| 开关 | **已锁死（2026-12-02）**：无 `enabled` 开关；`CameraManager::SetJitterEnabled(true)` 由 Editor 初始化时设定，抖动恒开 |
| 历史 | `TaaManager` 自带两块 viewport 尺寸 `R16G16B16A16_FLOAT`（ping-pong，SRV+UAV 各一，Resize 重建） |
| resolve | `Shaders/Taa.cs.hlsl`：`uvUnjittered = uv - jitter` → 深度 + 未抖动 InvViewProj 重建世界 → 未抖动 PrevViewProj 得 prevUV → 历史采样 `prevUV + prevJitter` → 3×3 邻域 AABB clamp → `lerp(history, current, blendWeight)` |
| 常量 | **44 dwords 根常量**（2×4x4 矩阵 + 尺寸 + 双 jitter + invSize + weight/tol/reset），**不改 PassConstants**（避免多份 HLSL 同步） |
| 顺序 | `RenderPhase::TAA`（AE → **TAA**）→ `RenderPhase::LdrProcess`（Bloom → Tonemap）；Tonemap 的 `t0` 从 sceneColor 切换为 **TAA 结果** |
| 自动曝光 | 仍测**未 TAA 的 sceneColor**（有意：避免"TAA 收敛 → 均值变化 → 曝光抖动"） |

**P1 已知局限**（P2 补）：无深度历史 → 只有邻域 AABB 裁剪，没有深度/法线失配剔除；动态物体（水面/公告牌）可能轻微拖影。

> **2026-12-02 首次运行的"发糊"修复记录**：初版把"抖动后的像素 UV"直接喂给**未抖动** InvViewProj 反投影，
> 等于让世界点整体偏一个亚像素，重投影永远错位 → 画面持续被历史糊掉。修正为：
> ① 反投影前先 `uv - jitter` 还原未抖动位置；② 历史采样位置改为 `prevUV + prevJitter`
> （上一帧该点被渲染到"未抖动位置 + 上一帧抖动"处）。修正后画面应明显变清晰。
>
> 若仍偏软，按代价从低到高：提高 `taa.blendWeight`（0.1 → 0.15~0.2，累积变弱、更锐但抗锯齿变少）
> → 加轻量锐化（resolve 后 5-tap unsharp，P1.5）→ 历史采样改 Catmull-Rom（代价略高、边缘更锐）。

### 5.2 P1.5：对齐大引擎的三处升级（2026-12-02）

| 环节 | 大引擎做法 | 我们的实现 |
|:--|:--|:--|
| 历史采样 | UE/Unity 用 **Catmull-Rom**（而非双线性）避免逐帧累积引入模糊 | `SampleHistoryCatmullRom()`：9-tap、按权重归一的双三次近似 |
| 邻域裁剪 | UE 用 variance clipping；HDRP 用 **YCoCg 空间 AABB**（色度与亮度分离，避免串色） | 3×3 邻域在 **YCoCg** 里取 `min/max ∪ (mean ± γσ)`，历史裁剪后转回 RGB |
| 清晰度 | UE 的 TAA `Sharpen` / HDRP 的锐化 | **细节恢复**：`result += (current - 邻域模糊) * sharpen`（把被累积抹掉的高频补回） |
| 动态重投影 | 速度缓冲（motion vectors） | ❌ 仍缺（P3，需 G-buffer 加 MRT，影响所有写 G-buffer 的渲染器） |
| 失配剔除 | 深度 + 法线校验 | ❌ 仍缺（P2，需历史深度） |

**新增参数（`renderer.json` 的 `taa` 段）**：

```jsonc
"taa": {
  "blendWeight": 0.30,    // 当前帧权重：0.05 强累积（更平滑/更糊）↔ 0.3 更锐
  "sharpen": 0.30,        // 细节恢复强度（0 = 关闭；0.2~0.5 常用）
  "varianceGamma": 1.0,   // YCoCg 方差裁剪系数（0 = 纯 min/max 框，越大越宽、越易含历史）
  "normalThreshold": 0.9  // 法线点积阈值（P2 失配剔除；< 该值丢弃历史）
  // 注意：`enabled` 已移除——TAA 锁死恒开（2026-12-02）
}
```

调参建议：糊 → 提 `sharpen`（0.3→0.5）或 `blendWeight`；鬼影 → 降 `varianceGamma`（1.0→0.5，更紧的裁剪）
> 以上参数**现可在编辑器「渲染设置」面板实时调整**（`RenderSettingsPanel`，2026-12-02；无需重启），
> `renderer.json` 仍作为启动初值。
或降 `blendWeight`；两者此消彼长，先定 `blendWeight` 再调 `sharpen`。

### 5.3 P2：深度/法线失配剔除（2026-12-02 实施）

| 项 | 实现 |
|:--|:--|
| 历史资源 | **三套 ping-pong**：颜色 `RGBA16F`、深度 `R32_FLOAT`、法线 `RGBA16F`（各 2 块，SRV+UAV，Resize 重建） |
| 深度剔除 | 当前世界点用 `gPrevViewProj` 投影得 `expectedPrevDepth`（Reversed-Z），与历史深度采样比较，`|Δ| > depthTol`（默认 0.02）即视为 disocclusion，丢弃历史 |
| 法线剔除 | `dot(normalize(当前法线), normalize(历史法线)) < normalTol`（默认 0.9）即丢弃历史 |
| 写回 | 每帧把当前深度/法线写入对应历史（即使失配也写，保证下一帧历史新鲜） |
| 常量/根签名 | 根常量 **48 dwords**（新增 `gNormalTol`）、根签名 **10 个参数**（6 张 SRV 表 t0~t5 + 3 张 UAV 表 u0~u2） |
| 参数 | `taa.normalThreshold`（默认 0.9）＋ 既有 `depthTol`（`TaaManager::Params`，暂未暴露到 JSON） |

**P2 后仍缺**：无速度缓冲 → 动态物体（水面/公告牌/角色）只能靠深度/法线剔除**近似**，快速移动时仍可能短暂拖影（P3 解决）。

### 5.4 主视口分辨率变化的连带影响（2026-12-02 核对）

TAA 让"分辨率"变成多处依赖，逐一确认：

| 依赖 | 处理 |
|:--|:--|
| **抖动 NDC 换算** | 新增 `CameraManager::SetJitterViewportSize(vpW, vpH)`，由编辑器**每帧**用 viewport 尺寸同步（只更新换算基准，不重算矩阵、不推进 Halton 相位，因此每帧调用安全） |
| **相机纵横比** | `EditorCameraSystem` 每帧按 `m_viewportWidth/Height` 更新 `camera.AspectRatio`（既有逻辑，line ~298-301） |
| **TAA 历史** | `EnsureHistory` 比对尺寸 → 变化时重建三套 ping-pong 并把 `m_historyValid=false`（首帧 `gReset=1`，直接丢弃跨尺寸历史，避免错位采样） |
| **Bloom 链** | `EnsureChain` 比对尺寸 → 变化时重建半分辨率 mip 链（内部已按 `chainW/chainH` 守卫） |
| **自动曝光** | 固定 64×64 与 1×1，与分辨率**无关**，无需重建 |
| **窗口 vs 视口** | `CameraManager::OnResize` 只由窗口事件调用（窗口尺寸）；viewpoint 尺寸走上面的新 setter——两者不再互相覆盖 |

### 5.5 P3：速度缓冲（2026-12-02 实施）

| 项 | 实现 |
|:--|:--|
| G-buffer | `kGBufferCount` 5 → **6**，新增 `GBufferSlot::Velocity = 5`（`R16G16_FLOAT`），清屏值 0 = 无运动 |
| 写入方 | `color.hlsl`(SV_Target5)、`skinned.hlsl`(SV_Target5)、`Terrain.hlsl`(SV_Target4)；RTV 绑定/屏障循环统一走 `kGBufferCount` |
| PSO | `Content/Renderers/opaque.renderer.json` variants → 6 靶；`SkinnedRenderer` 6 靶；`TerrainRenderer` G-buffer PSO 5 靶 |
| 速度计算 | `curUV = NDC(worldPos × ViewProj)`、`prevUV = NDC(worldPos × PrevViewProj)`，输出 `curUV - prevUV`（钳制 ±0.5） |
| TAA 消费 | `t8`；**优先** `histUV = uv - velocity`（速度已含两帧抖动差，无需额外 prevJitter 项）；速度无效（天空/未写）时**回退**深度重建路径 |
| 剔除策略 | 速度路径只需法线 + SSR 掩码剔除；**深度视差剔除仅用于回退路径**（速度路径已有精确对应） |

**为什么速度优于深度重建（远处抖动的主因）**：
- 速度用**顶点阶段 float32 世界坐标**算，不经过深度缓冲；深度重建则依赖 `R32_FLOAT` 深度 + 半精度 `WorldPos` 槽位
  （该槽位已知在 City 量级下 ULP ≈1 世界单位，故不适合做数据源，见 `WindowFrameResources.h` 注释）；
- 远处像素的深度重建误差最大，历史采样位置帧间跳动 → 细节"抖"；改用速度后该误差消失。

**已知限制**：
- **格式名映射**：G-buffer 第 6 槽的格式名 `R16G16_FLOAT` 必须存在于 `PSOFactory::ParseFormat` 映射表，
  否则 PSO 该槽会变成 `DXGI_FORMAT_UNKNOWN` 并在运行时触发 GPU Validation 报错
  （2026-12-02 实际踩过，见 `Docs/bugs/BugFix_PSOFactory_FormatMapping_20261202.md`）；
- `skinned.hlsl` 没有"上一帧骨骼位姿"，其速度退化为**相机运动**速度（当前工程动画管线未启用，暂可接受；
  将来启用动画需传上一帧骨骼矩阵块）；
- 水面/半透明不在 G-buffer 内（属 Transparent pass），其反射/折射的时域稳定仍靠深度剔除与 SSR 掩码近似；
- 速度仅覆盖主相机；阴影/反射探针等辅助相机不写该槽位（它们不参与 TAA）。

---

## 6. 代码落点（一期）

> 下表为 P1 建档时的记录（保留）；**实际落点见 §5.1~§5.5**，其中 `PassConstants` 最终**未改**
> （jitter 走 TAA 自己的根常量），速度缓冲见 §5.5。

| 文件 | 改动 |
|:--|:--|
| `Engine/Renderer/Scene/CameraManager.cpp` | `UpdateProjMatrix` 里按帧加 jitter（`frameIndex` 驱动 Halton） |
| `Engine/Renderer/FrameResources/Struct/FrameResourceTypes.h` + `Shaders/Common_PBR.hlsl`(与其它含 cbPass 的 hlsl) | `Pad[0..3]` → `JitterX/JitterY/PrevJitterX/PrevJitterY`（四端同步：C++ 结构 / HLSL cbuffer / 填充点 / 读取点） |
| `Editor.cpp:613`、`EditorCameraSystem.cpp:309` | 把 jitter 写入 PassConstants（两处都要改） |
| `Engine/Renderer/Effects/Taa/TaaManager.h/.cpp`（新） | 历史 ping-pong（`R16G16B16A16_FLOAT`，viewport 尺寸，Resize 重建）、resolve CS、SRV/UAV |
| `Shaders/Taa.cs.hlsl`（新） | resolve：重投影 + 邻域 AABB clamp + 混合 |
| `Engine/Scheduler/RenderPhase.h` 注释 + `EditorRenderPipelineSystems.cpp` | TAA 系统注册 + `AddDependency(tonemap, taa)`（**不新增相位**） |
| `EditorViewport` | 暴露 TAA 用的 depth SRV（已有 `GetDepthSRV`）与尺寸 |

---

## 7. 验证清单

1. **抖动生效**：RenderDoc 里 `PassConstants`（cbPass）的 jitter 字段逐帧变化、帧号 `% 8` 循环；
2. **历史正确**：TAA 的 SRV 绑定应为上一帧的 history（不是当前帧），ping-pong 每帧交换；
3. **静止收敛**：相机不动时画面应逐帧收敛（噪声/锯齿在 ~10 帧内明显减少），且**不应出现亮度漂移**（HDR 未截断的证据）；
4. **运动鬼影**：旋转相机时观察树叶/公告牌/水面，拖影应在可接受范围；快速甩视角时应触发重置而不是残影；
5. **锁死自证**：`renderer.json` 的 `taa` 段里不应再有 `enabled` 字段（TAA 恒开启）；若配置残留该键会被静默忽略。

---

## 8. SSR 与 TAA 的抖动绑定契约（2026-12-02 定案）

> **这是 TAA 存在的第二个理由**（第一个是抗锯齿）：随机采样型 SSR 的单帧结果是**噪点**，
> 必须靠 TAA 的时域累积收敛。两者因此是一对绑定关系，不是"两个独立特效"。

### 8.1 现状（2026-12-02 已落地随机采样）

- `Shaders/SSR.hlsl` 已改为**随机采样**：在粗糙度锥内抖动反射方向
  （相位 `gSsrFrameIndex & 15` = `FrameCount`，像素 hash 再打散；`gSsrConeScale` 控制锥角强度，
  为 0 时退回确定性单射线）；镜面（roughness→0）锥角为 0 仍确定性，粗糙表面靠 TAA 累积收敛；
- 输出通道不变：反射图 `RGB=反射色`、**`A=命中掩码 × 边缘淡出`**（半分辨率 RGBA8）；
- **掩码已接入 TAA**（契约规则⑤）：TAA 读 G-buffer 材质粗糙度，反光像素（< `ssrRoughnessThresh`，默认 0.15）
  若掩码 ≈0（SSR 未命中）则跳过历史混合，避免"反射 ↔ 环境回退"渗色；
- 相位顺序：`RenderPhase::SSR`（Lighting 后、Transparent 前）→ **`RenderPhase::TAA`**（AE → TAA resolve）
  → `RenderPhase::LdrProcess`（Bloom → Tonemap）；TAA 在平滑类后处理之前这一约束由相位序保证；
- **样本索引统一**：`CameraManager::SetSampleIndex(FrameCount)` 由 Editor 每帧喂入，
  TAA 的 Halton 相位与 SSR 的 `gSsrFrameIndex` 同源。

### 8.2 契约（未来做 stochastic SSR 时必须遵守）

| # | 规则 | 原因 |
|:--|:--|:--|
| ① | **样本索引单一来源**：SSR 的每帧随机相位取 `gFrameCount % N`（与 TAA 的 `Halton(phase+1, 2/3)` 同源） | 相位不共享 → TAA 累积的是互不相关的样本 → 噪点不收敛、出现脏污与闪烁 |
| ② | **必须调整样本数**：TAA 关闭时 SSR 必须提高每像素样本数（或用更多时间步） | 单帧随机采样的噪声在无 TAA 时不可接受；两者是"质量模式"联动 |
| ③ | **顺序固定**：SSR 在 TAA 之前、HDR 空间内 | 若在 TAA 之后，累积的是已 clamp 的 LDR 结果，能量/高光被截断 |
| ④ | **方差裁剪要宽容**：对 SSR 命中区域放宽 `varianceGamma` 或降低 clamp 强度 | SSR 单帧噪声方差大，过紧的 AABB 会把真实反射裁掉（变暗/闪） |
| ⑤ | **输出需带置信度**：SSR 结果应附带 命中/未命中/厚度失败 掩码，TAA 据此对未命中像素跳过历史混合 | 未命中像素（回退到环境）与命中像素混合会造成"反射渗色" |

### 8.3 落地状态（2026-12-02 全部完成）

1. ✅ SSR 采样引入 Halton 相位（`gSsrFrameIndex = FrameCount`）+ 像素 hash 打散，在粗糙度锥内抖动；
2. ✅ 命中置信度复用反射图 alpha（命中×边缘淡出），无需额外 RT；
3. ✅ TAA resolve 读材质粗糙度 + SSR 掩码：反光像素未命中 → 跳过历史混合（规则⑤）；
4. ⏳ 参数联动（`taa` 已锁死，规则②"TAA 关闭时提高 SSR 样本数"**不再适用**）；
5. ⏳ 后续可选：SSR 多采样与方差裁剪按 SSR 区域单独放宽（规则④，目前靠 `varianceGamma` 全局值近似）。

> 交叉引用：`Docs/todos/SSR_Todo.md`（SSR 路线与阶段 C）、`Docs/architecture/rendering/HzbChainModel.md`（HZB 射线链）。

