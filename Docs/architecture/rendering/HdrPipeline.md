# HDR 管线与色调映射（HDR + Tonemap）

> 状态（2026-12-02 建档，同日收敛）：✅ **可用**。Editor 侧现基线为 `hdr.enabled=true`
> （`exposure 0.35 / ev 0.5` → 有效 ≈0.495、`tonemap=ACES`、`saturation 1.12`、`contrast 1.08`、`srgbEncode=true`）；
> Game 侧仍 `enabled=false`。色彩空间由 **DDS 格式**携带（§7，已把 City 32 张颜色贴图标记为 `_SRGB`）。
> 关联：`ReversedZMigration.md`（深度约定）、`RenderPipelineSpecification.md`（5 层管线）、
> `BillboardSystemArchitecture.md`（另一个"渲染相位"扩展示例）。

---

## 0. 定位与动机（2026-12-02 纠正）

**HDR 的真正动机是 TAA（时域抗锯齿），不是"环境配置"也不是"画质调色"。**

- TAA 会在帧间累积历史样本：LDR（UNORM）缓冲会把 >1 的高光**直接截断**，累积时能量丢失 →
  画面抖动、亮部"呼吸"、抗锯齿反而引入闪烁；只有 float 缓冲（`R16G16B16A16_FLOAT`）才能保住能量；
- 同理，Bloom / SSR / 未来的 SSR 反射与体积雾都**必须**在 HDR 空间做；
- 因此 HDR 不是"可选特效"，而是**后处理链的地基**。

### 0.1 定案：HDR 已锁死（2026-12-02 执行）

> 2026-12-02 定案并**已执行**：HDR **锁死为始终启用**，`hdr.enabled` 开关已移除。
> 对齐大型引擎（UE/Unity HDRP 的 scene color 恒为 float），并为依赖 HDR 的后处理（TAA/Bloom/SSR）提供强制前提。

| 项 | 执行结果 |
|:--|:--|
| 配置 | `HdrConfig` 删除 `enabled` 字段并从序列化列表移除；两份 `renderer.json` 的 `"enabled"` 键已删除（旧配置残留也会被 from_json 静默忽略） |
| 格式 | `GetSceneColorFormat()` **恒返回** `R16G16B16A16_FLOAT`；写 sceneColor 的 PSO 无需再分支 |
| 运行时开关 | `IsHdrEnabled()` **恒 true**（API 保留以免大面积改调用点）；`SetHdrEnabled()` 与 `mHdrEnabled` 成员已删除 |
| 历史路径退役 | `enabled=false` 的"线性直出"路径不再可达；`EditorViewport` **恒创建** LDR 输出靶，ImGui 恒采样 Tonemap 结果 |
| 系统守卫 | 自动曝光 / Bloom / Tonemap 系统里的 `IsHdrEnabled()` 判断已清理（锁死后为冗余） |
| 端 | Editor 与 Game 配置同步（Game 侧不再有开关） |

---

`Editor/Config/renderer.json` 与 `Game/Config/renderer.json`：

```jsonc
"hdr": {
  "exposure": 1.0,          // 线性曝光倍率（sceneColor 已恒为 float，无需开关）
  "ev": 0.0,                // EV 补偿：**有效曝光 = exposure × 2^ev**（+1 = 亮一档，对齐大引擎 EV 语义）
  "tonemap": "ACES",        // ACES（拟合版）/ Reinhard / Clamp
  "saturation": 1.0,        // 饱和度补偿（ACES 会压饱和；1.0 = 不变）
  "contrast": 1.0,          // 显示空间对比度（1.0 = 不变）
  "srgbEncode": true,       // tonemap 后做 LinearToSRGB（LDR 靶为 UNORM 时必须开）
  "debugOverRange": false   // 过曝可视化（>1 红 / >4 黄），见 §6
}
```

> ⚠️ `hdr.enabled` **已移除**（HDR 锁死，见 §0.1）。旧配置里残留该字段会被 `from_json` 静默忽略，
> 不会导致启动失败，但也不再有任何效果。

> 🎛️ **参数现在可在编辑器「渲染设置」面板实时调整**（`RenderSettingsPanel`，2026-12-02）：
> 曝光/EV/算子/饱和/对比度/sRGB 编码/过曝可视化、自动曝光七项、Bloom 四项、TAA 四项、SSR 锥抖动。
> `renderer.json` 仍作为**启动初值**（改文件需重启，改面板即时生效）。

**曝光语义**：`D3D12DeviceContext::GetHdrExposure()` 返回 `exposure × 2^ev`，着色器仍只吃一个标量，
所以 `ev` 是"档位"、`exposure` 是"细调"——换场景时优先用 `ev` 做整档调整（±1、±2），可迁移性好过拍一个裸系数。

**色彩空间（2026-12-02 修正，重要）**：`backBufferFormat` 是 `R8G8B8A8_UNORM`（**非** `_SRGB`），
而整条着色器链没有任何 sRGB 编码——线性值直接写进 UNORM 靶、再由 ImGui 当显示颜色采样，
等于缺了 OETF → 画面整体偏亮、对比偏低、饱和度衰减（即观感上的"洗白/发灰"）。
Tonemap pass 现在在曲线之后显式 `LinearToSRGB`（`srgbEncode=true`），流程为：

```
HDR(sceneColor, float) → ×exposure → 色调映射（ACES 拟合 / Reinhard） → 饱和度 → sRGB 编码 → 对比度 → LDR 靶
```

- **ACES 用拟合版**（Stephen Hill 的 `ACESInputMat → RRTAndODTFit → ACESOutputMat`），
  而非此前的 Narkowicz 简版——后者会明显压饱和、把高光推白；
- `saturation`/`contrast` 默认 1.0：先不动观感基准，需要时再调（ACES 压饱和时可 1.05~1.15）。

| 项 | 锁死后的固定行为 |
|:--|:--|
| `sceneColor` 格式 | **恒** `R16G16B16A16_FLOAT` |
| `preWaterSceneColor` | 同 sceneColor（`CopyResource` 要求同格式） |
| 写 sceneColor 的 PSO `RTV[0]` | 恒 `GetSceneColorFormat()`（= float 格式） |
| `RenderPhase::LdrProcess` | **恒执行**（2026-12-02 起：TAA/AE 在独立相位 `RenderPhase::TAA`，本相位只剩 Bloom → Tonemap） |
| ImGui 采样 | 恒采样 **LDR 输出靶**（`EditorViewport` 的 `m_ldrColor`，恒创建） |

**单一事实来源**：`D3D12DeviceContext::GetSceneColorFormat()`（锁死后恒返回 `R16G16B16A16_FLOAT`）。
任何写 sceneColor 的 PSO 都必须用它作 `RTVFormats[0]`，否则 PSO/RTV 格式不匹配。

### 1.1 HDR 时代的环境数据基线（2026-12-02 重标定）

**原则：材质 albedo 不改，改的是"光照强度 / 环境光 / 曝光 / 天空亮度"。**

LDR 时代照明被 clip 到 1.0、曝光不存在，所以当年的 `intensity = 5`、`ambient = 0.3` 是没有物理含义的
"调到好看为止"；进入 HDR 后同一组数值在不同天空/曝光下观感完全不同，必须重标定一次。
大型引擎的做法（同样的问题，同一套解法）：

| 机制 | UE | Unity HDRP |
|:--|:--|:--|
| 物理光照单位 | 方向光 lux（晴天日 ~100k、阴天 1~10k） | Physical Light Units + EV100 |
| 曝光是一等公民 | EV100 + 曝光补偿 + 自动曝光（眼睛适应） | Camera/Volume Exposure（Fixed/Automatic）+ 补偿 |
| 环境光由天空驱动 | SkyLight 抓天空 Cubemap → SH/环境光 | 从 Skybox 生成 ambient/SH |
| 精度保护 | Pre-Exposure（写 G-buffer 前乘曝光） | HDRP 同类处理 |

本项目**不引入物理单位**（改动面太大），改用"经验基线 + EV 曝光"：

| 参数 | 推荐范围 | City 现基线 | 说明 |
|:--|:--|:--|:--|
| 方向光 `intensity` | **8 ~ 15** | **12** | 让受光面进入 2~5，ACES 才有可压缩的高光 |
| `ambient.w`（环境光强度） | **0.10 ~ 0.25** | **0.18** | HDR 下环境光相对直射占比更低，过高会让阴影发死 |
| `hdr.exposure` | **0.22 ~ 0.35** | **0.28** | 与光照强度 + 是否做 sRGB 编码强相关（见下方标定） |
| `hdr.ev` | −2 ~ +2 | 0 | 整档微调，换场景优先动它 |

> **为什么曝光比直觉低很多（0.28 而不是 0.6+）**：加入 sRGB 编码后，同一线性值显示出来会明显变亮
> （`0.60 线性 → 0.80 显示`）。旧管线是"线性直出"（缺 gamma），当年看着合适的亮度在正确编码下会过曝。
> 定量标定（`srgb` 编码 + ACES 拟合）：
>
> ```
> 目标曝光 ≈ ACES⁻¹(inv_sRGB(目标显示值)) ÷ (Sun × albedo × NdotL / π)
> ```
>
> 以静态场景受光面（Sun=12、albedo≈0.5、NdotL≈0.8）还原旧观感 0.60 为例：`inv_sRGB(0.60)=0.319` →
> 反解 ACES 得输入线性 `0.425` → ÷ (12×0.5×0.8/π = 1.53) ⇒ **exposure ≈ 0.278**。
> 曝光对照：0.65→显示 0.81（过曝）、0.45→0.73、0.35→0.66、**0.28→0.60**（原观感）、0.22→0.53（偏暗）。

配合 `debugOverRange` 复核（目标：画面出现 2~5 量级受光面、少量黄色高光）。
**注意**：`hdr.enabled=false` 时上述数据同样生效（照明线性直出），历史观感会随之变化——这是重标定的既有代价。

---

## 2. 链路

```
renderer.json(hdr)
  → RendererConfig::HdrConfig            (Engine/Core/Config/ConfigTypes/RendererConfig.h)
  → Bootstrap: params.hdrEnabled/hdrExposure
  → D3D12DeviceContext::mHdrEnabled/mHdrExposure  + GetSceneColorFormat()
  → WindowFrameResources::Desc.sceneColorFormat = GetSceneColorFormat()   (EditorViewport.cpp)
  → 5 个 PSO 的 RTV[0]（Lighting / Sky / Billboard / Water / Terrain）

渲染帧：
  … → SSR → Billboard → Transparent → PostProcess → 【Tonemap】 → FSR3_Upscale → UI
                                                      │
                                       HDR sceneColor(SRV) ──► LDR 输出靶(RTV)
                                                      │
                                             ImGui::Image(LDR SRV)
```

相位顺序（`RenderPhase.h` / `FrameDriver.cpp`）：`Tonemap` 插在 `PostProcess` 与 `FSR3_Upscale` 之间——
必须在超分与 UI 之前，否则浮点靶会直接进超分或被 ImGui 采样（未色调映射 → 偏暗/发白）。

---

## 3. 代码位置

| 环节 | 文件 |
|:--|:--|
| 配置结构 | `Engine/Core/Config/ConfigTypes/RendererConfig.h`（`HdrConfig`） |
| 设备上下文 | `Engine/Renderer/RHI/D3D12DeviceContext.h/.cpp`（`GetSceneColorFormat`、`IsHdrEnabled`、`GetHdrExposure`、`SetHdrEnabled`/`SetHdrExposure`） |
| 配置注入 | `Engine/Boot/Bootstrap.cpp` |
| sceneColor 格式 | `Editor/EditorLib/Scene/EditorViewport.cpp`（`desc.sceneColorFormat`） |
| LDR 输出靶 | `EditorViewport::CreateLdrOutput/ReleaseLdrOutput`（`m_ldrColor`，RTV+SRV 在 `HeapTag::EditorViewport`） |
| ImGui 采样切换 | `EditorViewport::AllocateOutputSRV`（HDR 时指向 LDR 靶） |
| Tonemap 渲染器 | `Engine/Renderer/Pipeline/TonemapRenderer.h/.cpp`（全屏三角形、无深度、`CullMode=NONE`、RTV=backBufferFormat） |
| 着色器 | `Shaders/Tonemap.hlsl`（`VS` 由 `SV_VertexID` 生成；`PS` = 曝光 → ACES/Reinhard） |
| 相位与系统 | `Engine/Scheduler/RenderPhase.h`、`Engine/Scheduler/FrameDriver.cpp`、`Editor/EditorLib/Core/Systems/EditorRenderPipelineSystems.cpp`（`EditorTonemapRenderSystem`） |
| Editor 持有 | `Editor/EditorLib/Core/Editor.h/.cpp`（`m_tonemapRenderer`） |

约束（项目既有规则在本 pass 上的落地）：
- 规则 4：全屏 pass 必须显式 `RSSetViewports` / `RSSetScissorRects`；
- 规则 5：`CullMode = NONE`（`SV_VertexID` 三角形绕序逆时针）；
- 规则 6：根签名必须声明着色器用到的静态采样器（s0 线性 CLAMP）；
- 规则 10：入口 `COMMON→(PSR / RENDER_TARGET)`，出口恢复 `COMMON`；
- 规则 26：`hdr.enabled=false` 的早退发生在 `Acquire*` **之前**（否则命令池/分配器每帧泄漏）。

---

## 4. 已知遗留

1. ✅ **覆盖层 PSO 已跟随 sceneColor 格式（2026-12-02 修复）**——此前开启 HDR 会报
   `#613 RENDER_TARGET_FORMAT_MISMATCH_PIPELINE_STATE`（PSO=UNORM，RTV=float）：
   - `GridRenderer` — 直接用 `m_context->GetSceneColorFormat()`；
   - `WireframeManager` — `Initialize(device, depthFormat, colorFormat)` 新增格式参数（Editor 传入 `GetSceneColorFormat()`）；
   - `SsrRenderer` 合成 PSO — 新增 `SetSceneColorFormat()`，由 `SsrManager::Initialize(..., sceneColorFormat)` 在
     `SsrRenderer::Initialize()` 之前注入；
   - `SkinnedRenderer`(5 MRT) 与 `TerrainRenderer` 第二 PSO(4 MRT) 写 G-buffer，**不需要改**；
     `TonemapRenderer` 的 `RTVFormats[0] = GetBackBufferFormat()` 是**LDR 输出**，正确。
2. **Tonemap 必须先绑描述符堆**（2026-12-02 修复）——`t0` 是描述符表，只在 `DrawInstanced` 前 `SetGraphicsRootDescriptorTable`
   而不 `SetDescriptorHeaps` 会报 `#708 SET_DESCRIPTOR_TABLE_INVALID`。现在 `TonemapRenderer::Render` 先
   `SetDescriptorHeaps(CBV_SRV_UAV, m_heapTag)`；Editor 侧注入 `m_context->DescriptorHeaps` + `HeapTag::EditorViewport`（规则 17）。
3. **运行时切换未做**：PSO 的 RTV 格式是创建期烘焙的，`SetHdrEnabled` 之后必须重建相关 PSO 与 RT（Unity 的 "Allow HDR"
   也是这个代价）。当前只支持**配置级开关（重启生效）**。
4. ✅ **自动曝光已实施（2026-12-02，见 §9）**：全 GPU 三段式（亮度降采样 → 对数均值 → 1×1 时域适应），
   结果作为 `t1` 叠乘进 Tonemap；由 `hdr.autoExposure` 开关控制，默认关闭（关闭时相位空转、系统不注册）。
5. ✅ **`tonemap` 字段已接线（2026-12-02）**：`HdrConfig::PostLoad()` 把字符串解析成算子枚举
   （`ACES`→0、`Reinhard`→1、`Clamp/None`→2）→ `InitParams.hdrTonemapOperator` →
   `D3D12DeviceContext::GetHdrTonemapOperator()` → `TonemapRenderer::Render(..., operator)`。
   **切算子只需改 `renderer.json` 重启，无需重新编译**——便于做 A/B 对照。

## 5. 验证清单

1. `hdr.enabled=false` 跑一遍：画面应与改动前逐像素一致（`GetSceneColorFormat()` 回落 UNORM，Tonemap 相位空转）；
2. `hdr.enabled=true` + 补齐第 4 节第 1 条后：日志应出现 `[EditorViewport] HDR LDR output created`；ImGui 里应能看到正常（不再偏暗/发白）的画面，且 `exposure` 调整立刻生效；
3. RenderDoc：`EditorTonemapRenderSystem` 一次 `DrawInstanced(3,1,0,0)`，LDR 靶格式 = backBufferFormat，sceneColor 为 `R16G16B16A16_FLOAT`。

---

## 6. 调试与可视化（2026-12-02）

### 6.1 过曝可视化开关 `hdr.debugOverRange`

```jsonc
"hdr": { "debugOverRange": true }   // 默认 false
```

开启后 `Tonemap.hlsl` 在**色调映射之前短路返回**（不参与曲线与 sRGB 编码）：

| 曝光后像素值 `max(r,g,b)` | 输出 |
|:--|:--|
| `> 4.0` | **黄**（强高光，如太阳/镜面） |
| `> 1.0` | **红**（超过 LDR 上限，属于"有 HDR 内容"的证据） |
| 其余 | 原样（线性 HDR 值，未编码） |

判读方式：

- **整屏没有红/黄** → 场景本身没有 HDR 内容（动态范围只有 ~1.x）。问题在**光照/天空盒亮度**，不在 tonemap；
- **大片红、少量黄** → 有 HDR 但都在 1~4 区间，ACES 在该区间接近线性 → 观感差异小，可下调 `exposure` 让高光进入压缩区；
- **大量黄** → 动态范围充足，此时若画面仍"发灰/发灰白"，才回去查曲线/饱和度/对比度。

> 注意它是**诊断开关**：开启时画面不代表正常输出（红色/黄色是标记，不是色调映射结果）。

#### 实测结果（2026-12-02，City 场景，980×546 导出图统计）

| 区间 | 像素数 | 占屏比 |
|:--|--:|--:|
| 红（`max>1`，有 HDR 内容） | 24479 | **4.58%** |
| 黄（`max>4`，强高光） | 0 | **0%** |
| 其余（≤1） | 510601 | 95.42% |

其余像素的 `max(r,g,b)`：均值 **0.527**、最大 1.000；分布峰值在 0.5~0.6（中性灰区），0.1~0.3 有一撮暗部堆积。

**结论**：当前场景 HDR 上限约在 **1~2.x**、没有任何 >4 的像素（太阳也只在红档）。
ACES 在 1.0 附近压缩率仅 ~24%，所以色调映射"看不出来"是**动态范围不足**导致的，不是曲线问题。
要验证色调映射真正生效，必须先把高光推上去：提高方向光强度（现在约 2.5）、把天空盒换成真正 >1 的 HDR 值
（当前 `StandardCubeMap.dds` 是 BC7_UNORM，值域 ≤1，天顶不可能亮），再用 `exposure` 平衡整体亮度。

> 若需要更细的分档观察，可在调试分支里把档位改密（如 1/1.5/2/4 四档配色），比二档更容易看出范围。

#### 判读补充（2026-12-02 二次实测：整屏只有太阳是红黄）

**"几乎无红黄、只有太阳" = 场景没有 HDR 内容**，不是 tonemap 的问题。此时：

- 曲线（ACES / Reinhard / Clamp）在 `≤1` 区间差异很小，换算子看到的只是"轻微明暗/饱和"差异；
- 画面观感由**曝光**主导，调曲线救不了动态范围；
- 要看到真正的滚降，必须让受光面进到 2~5 区间（提高光照/天空亮度，见 §1.1）。

#### 关于三条常见误判的核实（数值为 `ACES 拟合 + sRGB 编码` 下的实测）

| 说法 | 核实结论 |
|:--|:--|
| "对比度写在 sRGB 编码之后会毁颜色" | 默认 `contrast = 1.0` 时公式是**恒等**（`(c-0.5)*1+0.5 = c`），不参与观感；且影调分级在显示参考空间是业界常规做法（线性空间用同一公式会以线性 0.5≈感知 0.73 为轴，反而压暗偏色） |
| "注释掉 ACES 输入/输出矩阵更好" | 本管线输出是 **Rec.709 原色的线性值**，Hill 拟合适配的正是这一空间；去掉矩阵等于把曲线用在 AP1 拟合空间之外，**色相/饱和偏移更大** |
| "ACES 把 0.2 压到 0.1，应把 exposure 拉到 2~10" | `0.20 → ACES 0.123 → **sRGB 显示 0.386**`（该说法把线性输出当成了显示值）；曝光拉到 2.0 / 10.0 时受光面显示 **0.943 / 0.995**，是直接过曝 |

### 6.2 后续方向：可视化载体（线框渲染器**不适用**）

2026-12-02 实测结论：**不能用线框渲染器来做这个可视化**。原因：

| 维度 | 说明 |
|:--|:--|
| 数据形态 | 超范围信息是**逐像素的屏幕空间数值**（HDR 亮度掩码），不是世界空间几何 |
| 线框能力 | `WireframeManager` 只支持世界空间线段 / AABB（`AddLine` / `AddAABB`），没有逐像素或屏幕空间绘制通路 |
| 结论 | 硬套线框需要先把像素聚成屏幕空间包围盒/等值线，精度与成本都不划算 |

**替代方案（按成本递增）**：

1. **伪彩色分档**（当前 `debugOverRange` 的扩展）：全屏 PASS 里按 HDR 亮度分档上色 + 图例，零额外基础设施；
2. **独立调试全屏 PASS**：与 Tonemap 解耦的 `HdrDebugView`，输出亮度直方图/热力图，产品路径零分支；
3. **统计类诊断**：CPU 侧对一帧做 readback 统计（>1 / >4 占比、均值、最大值），把结果写日志——适合回归监控而非实时观察。

原则不变：**调试可视化应集中在调试路径，不长期驻留在产品 PASS 里**；只是载体从"线框渲染器"改为"调试全屏 PASS"。

---

## 7. 色彩空间与纹理格式（D1：由 DDS 格式携带 sRGB）

### 7.1 为什么必须区分

旧管线是"**两错抵消**"：贴图按线性直接乘光（偏亮 ≈2.3×）+ 输出不做 gamma 编码（也偏亮），
在 `light ≈ 1` 时两者逐值相同（实测 0.20/0.35/0.50/0.70 → 偏差 **0.0%**），所以当年看着正常。
HDR + 输出 sRGB 编码之后，抵消被打破，只剩"贴图当成线性"这一条 → 中调偏亮约 2×、暗部被抬平
（albedo 字节 0.20 显示成 0.137，正确值 0.012）。

### 7.2 规则（照 glTF/PBR 规范，与大引擎一致）

| 槽位 | 色彩空间 | 允许的格式 |
|:--|:--|:--|
| `baseColor` / `emissive` | **sRGB** | `BC1/BC2/BC3/BC7_UNORM_SRGB`、`R8G8B8A8_UNORM_SRGB` |
| `normal` / `metallicRoughness` / `ao` / `height` | **线性** | `BC4/BC5`（无 sRGB 变体）、`BC7_UNORM`、`R8G8B8A8_UNORM` |
| 天空盒 cubemap | **sRGB**（颜色） | `BC7_UNORM_SRGB` / `R8G8B8A8_UNORM_SRGB` |

- 判定不看文件名，**只看 DDS 里的 DXGI 格式**（D1 方案）；文件名规则不重要。
- `alpha` 永远线性——硬件 sRGB 视图只解码 RGB，正好符合"颜色要 gamma、透明度不要"。
- 引擎侧**没有**运行时转换：`TextureLoadTask.h:159` 的 `srvDesc.Format = rDesc.Format` 直接继承资源格式，
  所以"把资产转成 `_SRGB`"就是唯一的开关动作。

### 7.3 转换要点（工具侧）

| 源格式 | 操作 | 说明 |
|:--|:--|:--|
| `BC1/BC2/BC3/BC7` **带 DX10 头** | **只改 DX10 头的 `dxgiFormat`** → `*_UNORM_SRGB` | 压缩块数据完全不变，**零重压缩、零质量损失** |
| 旧 `fourCC`（`DXT1`/`DXT5`，无 DX10 头） | 必须重写为 **DX10 头** + `BC1/BC3_UNORM_SRGB` | `DDSUtils::GetDXGIFormat` 走 fourCC 分支时**永远返回 UNORM**；不换头就永远是线性 |
| `BC4/BC5`（法线/粗糙度单通道） | **不转** | 没有 sRGB 变体，转了也不合法 |

### 7.4 转换记录：已用 `AssetTool dds-srgb` 完成（2026-12-02）

本次采用**纯头部补丁**（零重压缩，见 `Docs/tools/AssetTool.md`），未用外部压缩工具：

| 统计 | 结果 |
|:--|:--|
| 已标 sRGB | **32 张**：City 纹理 29 张（含 `asfa/asfa2`、`build02/03/04/06/085/085_2/123`、`metal00`、`BuildingsHigh01~04`、`buildingsIndustria00`、`fence`、`gairoju`、`grs`、`isi`、`kabe17`、`road/road2/Road3`、`sea`、`tree`、`wall/wall13/wall14`、`biru_001`）＋ 共用 3 张（`StandardCubeMap`、`bricks2`、`checkboard`） |
| 保持线性 | 19 张：全部 `*_normal` / `*_mr` / `*_ao` ＋ `bricks2_NRM`（复核：被误标 sRGB 的数据贴图为 **0**） |
| 附带修复 | `asfa.dds`、`checkboard.dds` 的 `dwMipMapCount=0` → 按实际数据量反推为 `1`（原先会被当"完整链"解析而加载失败） |
| 二次运行 | 幂等：全部 `skip（已经是 sRGB）` |

坑位记录：mask 格式改 DX10 头时**必须同步 `ddspf.dwFlags = DDPF_FOURCC` 并清空 RGB 掩码**，
否则加载器仍走掩码分支读成线性 `R8G8B8A8_UNORM`，sRGB 标记等于白写（`biru_001.dds` 踩过，工具已修）。

### 7.5 转换后必须重标定曝光（⚠️ 待执行）

贴图线性化会让 albedo 整体变暗约 2×，理论上需要把有效曝光抬到 ≈1.2。**但实测推翻了理论值**：

| 阶段 | 有效曝光 | 实测观感 |
|:--|--:|:--|
| 转换前（linear 贴图 + 0.28） | 0.28 | 偏暗、发灰 |
| 转换后（sRGB 贴图 + 0.28 × 2^0.5） | 0.396 | **比之前亮**（已可接受，仅"略淡"） |
| 理论外推（0.85 × 2^0.5） | 1.202 | 未采用——按上一步的实测，这会再亮 3 倍，只会更"白" |

**最终基线（2026-12-02）**：`Editor/Config/renderer.json` →

```jsonc
"hdr": { "enabled": true, "exposure": 0.35, "ev": 0.5,
         "tonemap": "ACES", "saturation": 1.12, "contrast": 1.08, "srgbEncode": true }
```

- 有效曝光 = `0.35 × 2^0.5 ≈ 0.495`（比"可接受"的那次 +25%），**曝光是粗调，`ev` 是细调**；
- `saturation 1.12` / `contrast 1.08`：补 ACES 在**低动态范围内容**上的饱和度与层次损失（这两项在 §6.1 的实测下正是"发淡"的主要来源）；
- **`tonemap` 不要用 `Clamp` 出力**：那是调试对照算子（无曲线、纯线性压缩），画面必然发平发淡，
  仅用于判断"输入/编码是否正确"。

调档参考（改 JSON 重启即可，无需重编译）：

| 目标 | 配置 |
|:--|:--|
| 更暗 | `exposure: 0.28` + `ev: 0.5`（≈0.40） |
| **当前基线** | `exposure: 0.35` + `ev: 0.5`（≈0.50） |
| 更亮 | `exposure: 0.35` + `ev: 1.0`（≈0.70） |
| 更浓（减灰） | `saturation: 1.15~1.20`、`contrast: 1.10~1.15` |

贴图线性化会让 albedo 整体变暗约 2×，`hdr.exposure` 需从 **0.28 → ≈1.2**（等效 `ev ≈ +2.1`）。
只转资产不调曝光，画面会明显偏暗。

### 7.6 引擎侧校验

`SceneConstructor` 在组装材质时会检查 `baseColor`/`emissive` 槽引用的纹理格式，
若不是 sRGB 就打印（每张纹理只报一次）：

```
[SceneConstructor][ColorSpace] 材质 'mat_xxx' 的 'baseColor' 槽引用了**线性**格式纹理 'build03'（DXGI 98）：
颜色纹理应为 _SRGB 格式（DDS DX10 头），否则采样偏亮、暗部被抬平
```

### 7.7 内容层提醒（引擎修不了的部分）

旧时代资产的 albedo 里**烘焙了当年的光照/暗部**。色彩空间修正后，这些烘焙阴影会与实时光照叠加，
观感会偏"脏"。这是**内容问题**：只能重做 albedo（或用去光照工具处理），不能靠渲染管线补偿。

---

## 8. 色彩空间规范（项目规范议题 · 待讨论，本轮不实施）

> 2026-12-02 记录：本节是**规范层面**的议题——不同团队要求不同、涉及资产管线和美术流程，属较大话题。
> **本轮只落实了一件事**：色彩空间由 DDS 格式携带（§7）。命名规则、导入预设、加载器强制拦截**均未实施**。

### 8.1 三层规则（业界做法：UE / Unity / Godot）

| 层 | 内容 | 本轮状态 |
|:--|:--|:--|
| ① **文件命名后缀** | 强制约定：颜色 `_BaseColor/_Albedo/_Diffuse/_Emissive`；数据 `_Normal/_NRM/_Roughness/_Metallic/_Mask/_AO/_MR`。加载器按后缀自动定色彩空间 | ❌ 未实施（当前**不靠命名猜**，只看 DDS 格式） |
| ② **导入预设 / 资产元数据** | 材质编辑器里每张纹理有 `sRGB` 勾选框（导入器按命名预勾选，特例可手改且显式可见） | ❌ 未实施（材质纹理槽目前没有 sRGB 属性） |
| ③ **后端 SRV 格式声明** | sRGB → `*_UNORM_SRGB`；数据 → `UNORM`；法线/高度**绝不** `_SRGB` | ✅ 已由 DDS 格式携带（§7） |
| ④ **Shader 不手工解码** | 不在 shader 里写 `pow(c, 2.2)`；硬件采样 `_SRGB` 时已解码 | ✅ 现状即如此（全仓无输入侧手工解码） |

### 8.2 一个需要澄清的点（不是 bug）

`Tonemap.hlsl` 里的 `LinearToSRGB` 是**输出端编码**——LDR 靶是 `R8G8B8A8_UNORM`（非 `_SRGB`），
必须显式编码，否则画面发灰。它不是"双重转换"：`grep "pow(.*2\.2|SRGBToLinear" Shaders/` 为空，
输入侧没有任何手工解码。

### 8.3 若要落地（待讨论，建议顺序）

1. 材质纹理槽加 `srgb` 元数据 → 四端一致性（`MaterialTextureSlots` + from_json/to_json + 加载 + SRV 创建）；
2. 同一资源提供**两种视图**（linear + sRGB），由槽位选择，而不是改建资源格式；
3. 命名后缀规则先做**导入期警告**（不强制拦截），让存量资产逐步规范；
4. 材质面板显示并允许覆盖，让"特例"可见（对应上面第 ② 层）。

---

## 9. 自动曝光（全 GPU 三段式，2026-12-02 实施 · 默认关闭）

### 9.1 开关与参数

```jsonc
"hdr": {
  "autoExposure": false,      // 默认关闭：纯手动（历史行为）
  "autoKey": 0.18,            // 目标中灰亮度（越小整体越亮）
  "autoMinScale": 0.25,       // 自动倍率下限（防过曝）
  "autoMaxScale": 4.0,        // 自动倍率上限（防过暗）
  "autoSpeedBrighten": 1.5,   // 场景变暗→提亮（暗适应，慢）
  "autoSpeedDarken": 5.0,     // 场景变亮→压暗（亮适应，快）
  "autoDeadbandEV": 0.08,     // 死区：|ΔEV| 小于它就不动（抑制每帧微调/抖动）
  "autoMaxStepEV": 0.25       // 每帧最大变化（EV），防跳变
}
```

与手动曝光的关系（**手动仍是艺术控制，自动只做眼睛适应**）：

```
最终曝光 = exposure × 2^ev × clamp(autoKey / 平均亮度, autoMinScale, autoMaxScale)
```

> 2026-12-02 调优记录（"频繁调整、过渡不平滑"）：① 单像素亮度在降采样端**截断到 [0.02, 8.0]**，
> 防止天空/太阳主导整帧均值；② 适应在 **EV(log2) 空间**做，死区 + 每帧步进限幅抑制抖动；
> ③ 速度**非对称**（亮适应 3.0 快 / 暗适应 1.0 慢），符合人眼；④ 三者叠加后不再需要额外的测量 EMA
> （适应本身即一阶低通）；⑤ 测光改**中心加权**（中心 1.0、四角 0.25），视角转动时天空占比变化不再拖跳均值；
> ⑥ 管理器对参数做**防御性钳制**（速度上限 6.0、倍率 [0.05,8]、死区 [0,2]、步进 [0.01,2]），
> 极端配置不会再让画面"每秒剧烈跳"。

> ⚠️ **2026-12-02 排查结论（重要）**：曾出现"参数怎么调都没变化"——根因是着色器**两次编译失败**
> （`AutoExposure.cs.hlsl` 里不同 cbuffer 出现同名全局变量：先 `gLumSize`、后 `gPad`，报 `X3003 redefinition`），
> 管理器初始化失败 → 系统从未注册 → 自动曝光实际**从未运行**。教训：
> ① 同一 HLSL 文件内所有 cbuffer 的变量名必须唯一（`gOutSize`/`gLumSize`、`gPadAvg`/`gPadAdapt`）；
> ② 改完着色器先用 `fxc /T cs_5_0 /E <entry>` 做语法校验，再看引擎日志里的 `[AutoExposure] 编译 ... 失败`。

### 9.2 链路

```
RenderPhase::TAA（2026-12-02 起独立相位，AE 与 TAA 同相位用依赖声明排序）
  EditorAutoExposureSystem（先执行）
    ① LuminanceDownsample : sceneColor(HDR) → 64×64 对数亮度（UAV，单像素亮度已截断）
    ② LuminanceAverage    : 64×64 → 1×1 几何平均亮度（单 group + groupshared）
    ③ AdaptExposure       : 1×1 时域适应（ping-pong，EV 空间 + 死区 + 步进限幅）
  EditorTaaRenderSystem（依赖前者：AddDependency(taaId, autoExposureId)）
        ↓ AE 结果作为 t1 传给下一相位的 Tonemap
RenderPhase::LdrProcess：Bloom → Tonemap
  全屏 PS 叠乘自动倍率 → LDR 靶
```

| 组件 | 位置 |
|:--|:--|
| 着色器（3 个 entry） | `Shaders/AutoExposure.cs.hlsl` |
| 管理器（资源/PSO/派发） | `Engine/Renderer/Effects/AutoExposure/AutoExposureManager.h/.cpp` |
| 顺序保证 | AE 与 TAA 同属 `RenderPhase::TAA`（`AddDependency(taaId, autoExposureId)`）；Tonemap 在 `RenderPhase::LdrProcess` |
| Editor 侧初始化 / 系统 | `Editor.cpp`（`AutoExposureManager::GetInstance().Initialize`）、`EditorRenderPipelineSystems.cpp`（`EditorAutoExposureSystem`） |
| 消费 | `Tonemap.hlsl`（`t1` = 1×1 适应亮度）+ `TonemapRenderer`（16 dwords 常量含 auto 四项） |

### 9.3 实现要点（踩坑记录）

- **SM5.0 安全**：1×1 归约用"单 group + `groupshared` 树形归约"，**不用 float 原子加**（FL11 下 R32_FLOAT 原子不可用）。
- **纹理 UAV 必须走描述符**：根 UAV（`InitAsUnorderedAccessView`）只支持 buffer，纹理要用 UAV 描述符表。
- **首帧不读未初始化内存**：第一帧把"本帧测量值"当作 prev（`m_firstFrame`），适应从真实亮度起步。
- **状态对称**（规则 10）：三段内部 `COMMON→UAV/PSR→COMMON` 全部由管理器自己收尾；Tonemap 读 `t1` 前由系统做 `COMMON→PSR`，读完转回。
- **早退早于 Acquire**（规则 26）：系统里所有就绪检查都在 `Acquire*` 之前。
- **关闭时零成本**：`autoExposure=false` 时相位不注册系统，Tonemap 的 `t1` 用 hdrSRV 占位（着色器不采样）。
- 固定尺寸（64×64 与 1×1），与窗口无关，**Resize 不需要重建**。

### 9.4 注意

自动曝光只调**曝光**，不会改变光照分布或材质。

2026-12-02 起天空已可超过 1（`skybox.intensity`，City=2.5，见 §10.5），所以"没有高光可压缩"的前提已部分解除——
但天空变亮同时会抬升整屏均值，让自动曝光**压暗场景**，两者必须一起标定（`autoKey` / `ambient.w`，见 §10.4）。

#### 实测验证（2026-12-02 03:40 日志）

```
[AutoExposure] initialized: lum=64x64 key=0.18 scale=[0.5,2] speed=(brighten 1, darken 3) deadband=0.1EV maxStep=0.2EV
[Editor] AutoExposureManager initialized (autoExposure=true)
```

说明三段落着色器编译通过、系统已注册、**自动曝光真正在跑**（此前因 `X3003` 编译失败而从未运行，见 §9.1 排查记录）。

---

## 10. 天空 HDR 路线（2026-12-02：A 方案已实施 · B/C 备用）

### 10.1 现状

- `Sky.hlsl:62` 是 `return gEnvMap.Sample(...)`，**没有任何亮度乘子** → 天空上限 = 贴图值；
- `SkyboxManager::CreateCubeSRV` 直接在资源上建 `TEXTURECUBE` 视图（`Format = rDesc.Format`），
  所以"HDRI 换素材"要求 DDS 本身是 **6 面 cube**（不是 cross 布局）；
- 现有 `StandardCubeMap.dds` = `BC7_UNORM`（≤1），所以天顶/太阳在物理上不可能 >1。

### 10.2 大引擎怎么做的

| 引擎 | 做法 | 对我们可迁移的部分 |
|:--|:--|:--|
| **Unity** | Skybox 材质有 **`_Exposure`（EV）** 乘子；HDR 天空按 HDR 导入；环境光从天空生成 SH | 最便宜的"强制转 HDR 使用"就是 **强度/曝光乘子** |
| **UE** | `SkyAtmosphere` 物理散射（天生 HDR）+ `SkyLight` 抓天空做环境光 | 程序化天空是"真 HDR"的终态；环境光应由天空驱动 |
| **Godot** | 天空材质 `energy` 乘子 + panorama sky | 同 Unity：乘子是标准逃生口 |

结论：**天空在成熟引擎里恒为 HDR**；对 LDR 天空素材，业界通用的兜底就是**一个强度/曝光乘子**
（Unity `_Exposure`、Godot `energy`），而不是让天空永远卡在 ≤1。

### 10.3 三方案对比

| | **A 强度乘子** | **B 程序化 HDR 天空** | **C HDRI 立方体资产** |
|:--|:--|:--|:--|
| 做法 | `Sky.hlsl` 输出 × intensity（场景 JSON `skybox.intensity` 或 EV）；根签名加 1 个 root constant | 解析式：天顶渐变 + 太阳盘（高斯/幂次），太阳亮度参数化并与方向光方向一致 | 6 面 cube DDS（`BC6H_UF16` / `R16G16B16A16_FLOAT`），走现有 TEXTURECUBE 路径 |
| 成本 | **极小**（1 处乘 + 四端配置） | 中（新着色器 + 参数 + 替换/并存于 SkyRenderer） | 依赖资产与转换；引擎侧几乎零改动 |
| 效果 | 天空整体 >1，ACES 有东西可压；但**没有真实太阳盘** | 真高光 + 与光照一致，最接近 UE/Unity | 最真实（真实 HDRI） |
| 风险 | 天空变亮会让自动曝光**压暗全场景**，须同时重标定 `ambient` 与 `autoKey` | 需要设计参数（太阳亮度/角径/大气），且与现有 cubemap 天空二选一或混合 | 素材来源、授权与体积；cube 面布局需转换 |
| 建议 | **已实施（2026-12-02，走 A 路线）**，见 §10.5 | 想要"真 HDR 天空"时做 | 有合适素材时按资产替换 |

### 10.4 与自动曝光的关系（重要）

天空一旦 >1，整屏几何平均亮度上升 → 自动曝光会**压暗全场景**来"保护"高光
（LDR 天空 ≈1 与地面 ~0.1 交替主导均值，正是"曝光频繁摆动"的另一半原因）。
落地天空 HDR 时必须同时：

1. 重标定 `hdr.autoKey`（天空变亮后可适当调大，避免整体被压得过暗）；
2. 环境光 `ambient.w` 与天空亮度**联动**（理想是天空驱动环境光，见 §8 与 §1.1）；
3. 用 `debugOverRange` 复核：目标是出现 2~5 的受光面与少量黄色高光。

### 10.5 已实施：天空亮度乘子 `skybox.intensity`

场景 JSON（`sceneEnvironment.skybox`）：

```jsonc
"skybox": {
  "intensity": 2.5,           // 1.0 = 原样；>1 让 LDR 天空进入 HDR 区间（City 现 2.5）
  "color": [0.76, 0.84, 0.94, 1.0],
  "geometry": { "type": "cube" },
  "texture": "Sky"
}
```

链路（四端一致，规则 23）：

```
SkyboxDesc.intensity (SceneDescription.h: 结构体 + from_json/to_json)
  → SceneConstructor: SkyboxManager::SetIntensity(sb.intensity)
  → EditorViewport: SkyRenderer::SetIntensity(skyMgr.GetIntensity()) → BeginFrame 绑 root constants(slot3, b2)
  → Sky.hlsl: return gEnvMap.Sample(...) * gSkyIntensity
```

- 根签名由 3 参数扩到 **4**（新增 `slot3: InitAsConstants(1, 2, 0, PIXEL)`，即 b2 `gSkyIntensity`）；
- `Sky.hlsl` 的 VS/PS 已用 `fxc` 校验通过；
- `SetIntensity/GetIntensity` 在 `SkyRenderer` 与 `SkyboxManager` 的 **public** 段（曾误放 private → C2248，已修）。

#### 实测验证（2026-12-02 03:40 运行日志）

```
[SceneConstructor] Skybox set via SkyboxManager: tex='default_sky' geo=procedural(cube) intensity=1
[SceneConstructor] Skybox set via SkyboxManager: tex='Sky'          geo=procedural(cube) intensity=2.5
[AutoExposure] initialized: lum=64x64 key=0.18 scale=[0.5,2] speed=(brighten 1, darken 3) deadband=0.1EV maxStep=0.2EV
[Editor] AutoExposureManager initialized (autoExposure=true)
[EditorViewport] HDR LDR output created (980x546, fmt=28)
```

结论：① 默认场景 `default_sky` 用 1.0，City 切到 **2.5**，切换即时生效；
② 整轮运行 **0 error / 0 D3D12 error / 0 ColorSpace 告警**；6 条 warning 全是既有噪声
（"SkyboxManager not valid yet (async load pending)" ×3、默认场景未指定 geometry ×1、Tab 不匹配 ×1、空公告牌批次 ×1）；
③ 观感上"天空 2.5 + AE(default)"已可接受，**推荐区间 1.5~4.0**（再高会让 ACES 把天空压成一片白）。

> 联动提醒：天空变亮会抬升整屏均值 → 自动曝光压暗场景。若整体偏暗，按 §10.4 调 `autoKey`
> （0.18 → 0.25~0.35）或 `ambient.w`，而不是回头压天空强度。

---

## 11. HDR 配置的归属（规划：环境化 · **2026-12-02 延后**）

> **状态更新（2026-12-02）**：本节方向**延后**，不再作为近期目标。
> 原因：HDR 的真实动机是 **TAA**（见 §0），而不是"环境配置"；在 TAA 落地之前，
> 把 HDR 参数搬进环境地图收益有限。待 TAA 完成、且 HDR 按 §0.1 锁死后，再评估是否需要环境级覆盖。
>
> **原结论（保留作历史）**：HDR 是环境地图（environment / 场景）的属性，不应长期停留在
> `renderer.json` 的全局配置里；当前实现是"引擎级开关 + 全局参数"，属于阶段性妥协。

### 11.1 为什么（原本）要考虑环境化

| 维度 | 全局配置（现状） | 环境化（目标） |
|:--|:--|:--|
| 数据归属 | 整个引擎共用一份 `hdr{...}` | 每个场景/环境地图各有一份（白天/夜晚/室内各不同） |
| 保存方式 | 改 JSON 文件 + 重启 | 随场景一起保存/加载（`sceneEnvironment.hdr`） |
| 与其它环境数据的关系 | 与 `ambient`、`skybox.intensity`、光照强度**脱节**（实际是同一套曝光体系） | 同处一个环境描述里，可一起标定 |
| 编辑器 | 无界面，只能手改配置 | `Environment` 面板统一编辑（`EditorPanelSystem.md` §九） |
| 多场景切换 | 切场景后参数不变，得手动改全局 | 切场景自动带上该环境的曝光/天空设定 |

### 11.2 迁移清单（四端一致性 + 运行时应用）

1. **数据层**：`HdrConfig` 的内容迁到 `SceneEnvironmentDesc.hdr`（如 `EnvironmentHdrDesc`），字段不变：
   `enabled / exposure / ev / tonemap / saturation / contrast / srgbEncode / debugOverRange /
   autoExposure / autoKey / autoMinScale / autoMaxScale / autoSpeedBrighten / autoSpeedDarken /
   autoDeadbandEV / autoMaxStepEV`；
2. **序列化**：`SceneEnvironmentDesc` 的 `from_json / to_json` 增加 `hdr` 段；若存在独立的 `Parse*` 解析
   函数需同步（规则 23 四端：Desc + 序列化 + 解析 + 导出）；
3. **导出**：`EditorSceneManager::ExportToDescription` 把当前生效值写回环境 Desc；
4. **运行时应用**：`SceneConstructor` 载入后把环境 `hdr` 写入 `D3D12DeviceContext`（或独立的
   `EnvironmentSettings` 单例），`TonemapRenderer` / `AutoExposureManager` 照旧从那里读——
   这样渲染端代码零改动；
5. **兼容回退**：场景未提供 `sceneEnvironment.hdr` 时，仍读 `renderer.json` 的全局值（现有场景不改也能跑）；
6. **编辑器**：`Environment` 面板（规划见 `EditorPanelSystem.md` §九）作为唯一编辑入口。

### 11.3 分阶段

| 阶段 | 内容 | 风险 |
|:--|:--|:--|
| P1 | 数据层迁移 + 全局回退（无 UI，场景可覆盖） | 低（纯数据/加载路径） |
| P2 | `Environment` 面板（曝光/天空/AE 可视化编辑） | 中（新面板 + 语言包 + Dock） |
| P3 | 环境级联调：`ambient` / `skybox.intensity` / `autoKey` **同一环境内一起标定**，并作为模板沉淀 | 低 |

**注意**：`hdr.enabled`（HDR on/off）涉及 PSO / RT 的格式重建（见 §4 遗留 3），
面板上必须标注"**重启生效**"，避免出现"勾了没反应"的误解。

---

## 12. Bloom（HDR 泛光，2026-12-02 实施 · 默认关闭）

### 12.1 开关与参数

```jsonc
"hdr": {
  "bloom": false,              // 关闭 = 不生成链、Tonemap 不采样 t2（零成本）
  "bloomThreshold": 1.0,       // 亮度阈值（HDR 单位；天空 2.5 时 1.0 合适）
  "bloomSoftKnee": 0.5,        // 软膝宽度（避免阈值处硬边）
  "bloomIntensity": 0.35,      // 合成权重（0.2~0.5 常用）
  "bloomUpsampleWeight": 0.85  // 逐级累加权重（越大光晕越强，0.7~0.95）
}
```

**前置条件**：HDR 管线开启（`hdr.enabled=true`）。天空/自发光能超过 1 时 Bloom 才有内容可泛，
所以它通常与 `skybox.intensity`（§10.5）配合使用。

### 12.2 链路

```
RenderPhase::LdrProcess（同相位、依赖排序；TAA/AE 已在上一相位 RenderPhase::TAA 完成）
  EditorBloomRenderSystem（Tonemap 依赖它：AddDependency(tonemapId, bloomId)；源 = TAA 结果）
    ① BrightPass : TAA 结果(HDR) → bloom mip0（软阈值预滤，**半分辨率**）
    ② Downsample : mip i → mip i+1（逐级 2×2，最多 5 级）
    ③ Upsample   : 粗层 → 细层（tent 双线性，累加）
  EditorTonemapRenderSystem
        ↓ t2 = bloom mip0
    PS: hdr *= exposure; hdr += bloom * bloomIntensity; → 色调映射
```

| 组件 | 位置 |
|:--|:--|
| 着色器（3 个 entry，已 fxc 校验） | `Shaders/Bloom.hlsl` |
| 管理器（链/描述符/PSO/派发） | `Engine/Renderer/Effects/Bloom/BloomManager.h/.cpp` |
| 顺序 | Bloom 与 Tonemap 同属 `RenderPhase::LdrProcess`，Tonemap 依赖 Bloom；AE 与 TAA 在上一相位 `RenderPhase::TAA` |
| 消费 | `Tonemap.hlsl` 的 `t2` + 常量 `gBloomEnabled/gBloomIntensity`（cbuffer 20 dwords） |
| Editor | `Editor.cpp` 初始化（参数来自 DeviceContext）、`EditorRenderPipelineSystems.cpp` 注册系统 |

### 12.3 实现要点与性能

- **半分辨率起点 + 最多 5 级**：链格式 `R16G16B16A16_FLOAT`（HDR 安全），每帧 dispatch 数为
  `1 + (N-1) + (N-1)`，N=5 时 **9 个小组 dispatch**，代价远低于全分辨率方案；
- **整链一次状态切换**：`COMMON → UNORDERED_ACCESS` 做完整条链，再 `→ COMMON`
  （所有 mip 在链内都是 UAV 读写，见 `SsrMip` 的同类做法）；逐 pass 之间插 **UAV barrier**；
- **纹理 UAV 必须用描述符**（根 UAV 只支持 buffer），所以每级 mip 各占一个 UAV 槽 + mip0 一个 SRV；
- **依赖窗口尺寸**：链按 `viewport/2` 重建，`EnsureChain` 只在尺寸变化时重建（Resize 安全）；
- **不会反馈进自动曝光**：自动曝光测的是 **sceneColor（不含 bloom）**，bloom 只在 Tonemap 内部叠加，
  所以不会形成"bloom 抬高均值 → 压暗 → bloom 变弱"的振荡链——这是有意设计；
- 关闭时零成本：系统不注册、链不生成、Tonemap 的 `t2` 用 hdrSRV 占位（着色器不采样）。

### 12.4 调参建议

1. 先把自动曝光关掉（`autoExposure=false`）调 Bloom，稳定后再开 AE；
2. `bloomThreshold` 与天空强度绑定：天空 2.5 时用 **1.0**；天空 4.0 时可提到 1.5~2.0；
3. `bloomIntensity` 0.2~0.5；过大会让画面发"雾"（ACES 之后尤其明显）；
4. `bloomUpsampleWeight` 控制光晕半径：0.7 偏收敛、0.95 偏扩散；
5. 预期观感：天空/太阳/自发光周围出现柔和光晕，暗部保持干净（阈值以下的像素不参与）。

### 12.5 验证

- 日志（正常路径）：`[Bloom] initialized: threshold=... knee=... intensity=... upWeight=...`、
  `[Bloom] chain created WxH mips=5`；
- 日志（**"系统存在但没有 Dispatch"** 的排查，2026-12-02 增加一次性告警）：
  - `[Editor] BloomManager initialized (bloom=false)` → **配置没开**（`hdr.bloom` 仍为 false），系统压根不注册；
  - `[BloomRender] 跳过：bloomInit=... viewport=... hdr=...` → 系统注册了但管理器/视口/HDR 未就绪；
  - `[Bloom] Execute 跳过：管理器未初始化 / 视口尺寸非法 / sceneColor SRV 为空 / bloom 链创建失败 / 取不到 CBV_SRV_UAV 堆`
    → 分别对应 PSO 创建失败、尺寸为 0、SRV 空、描述符不足、堆域不匹配；
- RenderDoc：`RenderPhase::LdrProcess` 段内先 **9 个 Dispatch**（BrightPass 1 + Down 4 + Up 4），
  随后 `DrawInstanced(3,1)`；Tonemap 的 `t2` 应指向 `Bloom_Chain`（`R16G16B16A16_FLOAT`），不再是 sceneColor 占位；
- 关闭 `bloom` 后：日志不再出现 chain created、Dispatch 数为 0、画面回到无泛光。
