# BugFix: PSOFactory 格式名映射缺失（R16G16_FLOAT → UNKNOWN）导致 G-buffer 第 6 靶不匹配

> 日期：2026-12-02
> 范围：`Engine/Renderer/PipelineLayer/PSOFactory.cpp`（`ParseFormat` + 未知格式告警）、
> `Content/Renderers/opaque.renderer.json`、`Schemas/examples/opaque.renderer.json`
> 关联：`Docs/architecture/rendering/TemporalAA.md` §5.5（P3 速度缓冲引入该格式）、
> `Docs/architecture/rendering/FormatConsistency.md`（格式一致性总则）、《G-buffer 新增槽位检查清单》见 §五

---

## 一、症状

开启 D3D12 GPU-Based Validation 后，`ExecuteIndirect`（不透明 G-buffer 绘制）每帧报：

```
ID3D12CommandList::ExecuteIndirect: The render target format in slot 5 does not match that specified by
the current pipeline state. A null view must be bound when the pipeline state render target format is
UNKNOWN. (pipeline state = UNKNOWN, RTV = 'WindowFrameResources_GBufferVelocity')
```

同时伴随两条屏障状态不匹配（`Before state COMMON does not match previous RENDER_TARGET / PIXEL_SHADER_RESOURCE`）
——那两条是**另一个独立缺陷**（见 §四）。

## 二、误导过程（值得记录）

错误信息读起来像"PSO 只有 5 个靶"，于是排查方向先后是：

1. 检查是否有 5 靶 PSO 残留 → 全仓 `NumRenderTargets = 5` 已清零；
2. 地形当时确实错位（5 靶 + 速度写 `SV_Target4`）→ 修成 6 靶 + `SV_Target5`（**真 bug，需保留**）；
3. 屏障循环只处理槽 0..4（手写枚举而非 `kGBufferCount`）→ 补齐（**真 bug，需保留**）；
4. 仍报错 → 加了三处诊断（`RendererManager` 打印实际加载的 JSON 与各变体靶数/格式、G-buffer 参与者日志、
   `OpaqueRenderer` 靶数不变量）。

关键证据来自第 4 步的日志：

```
13:11（修复前）[RendererManager] 变体 'gbuffer': numRenderTargets=6 rtvFormats=[28,10,28,10,26,0]
13:15（修复后）[RendererManager] 变体 'gbuffer': numRenderTargets=6 rtvFormats=[28,10,28,10,26,34]
```

`numRenderTargets=6` 说明**靶数是对的**，但第 6 个格式是 **0 = `DXGI_FORMAT_UNKNOWN`**。
也就是说：PSO 有 6 个靶，只是第 6 靶格式未知 → 校验层的措辞"pipeline state = UNKNOWN"指的是**格式**未知，
不是靶数缺失。此前按"少一个靶"排查，方向本身就偏了。

## 三、根因与修复

`PSOFactory::ParseFormat` 的字符串→`DXGI_FORMAT` 映射表**没有 `R16G16_FLOAT`**（P3 速度缓冲新引入的格式），
找不到就返回 `DXGI_FORMAT_UNKNOWN`，且**没有任何告警**。

| 修复 | 内容 |
|:--|:--|
| 补映射 | `R16G16_FLOAT`(34)、`R16_FLOAT`、`R32G32_FLOAT`、`R8_UNORM`、`R8G8_UNORM`、`R16_UINT`、`R32_UINT`（映射 9 → 16 项） |
| 防复发 | `rtvFormats[i]` / `dsvFormat` 解析出 UNKNOWN 且字符串非空时打 `Warn`，明确指出"变体 / 槽位 / 原始字符串"，并提示去补 `ParseFormat` |
| 配置对齐 | `Schemas/examples/opaque.renderer.json` 仍是 5 靶（示例文件，不参与运行时加载）→ 同步为 6 靶 |

修复后日志稳定为：

```
[RendererManager] 变体 'gbuffer': numRenderTargets=6 rtvFormats=[28,10,28,10,26,34]
[OpaqueRenderer] gbuffer PSO 靶数校验通过 (6 靶)
```

DXGI 枚举值对照（便于读日志）：`28=R8G8B8A8_UNORM`、`10=R16G16B16A16_FLOAT`、`26=R11G11B10_FLOAT`、
`34=R16G16_FLOAT`。

## 四、附带修复的独立缺陷（G-buffer 第 6 槽引入后暴露）

| 缺陷 | 后果 | 修复 |
|:--|:--|:--|
| 地形 G-buffer PSO 只有 5 靶，且速度写 `SV_Target4` | 全局 RTV 顺序是 `[4]=Emissive [5]=Velocity`，槽 4/5 全错位 | `NumRenderTargets=6`，`RTVFormats[4]=R11G11B10_FLOAT`（地形不写但仍需声明）、`[5]=R16G16_FLOAT`；着色器改 `SV_Target5` |
| `barrierBack`（RT→COMMON）与 `barrierToCommon`（PSR→COMMON）手写 0..4 | Velocity 停在 RT/PSR 不复位 → 下一帧入口/出口屏障的 before 态与声明不符（GPU Validation 报 barrier 不匹配） | 四处 G-buffer 屏障/绑定循环统一改为 `WindowFrameResources::kGBufferCount` |

## 五、G-buffer 新增槽位检查清单（本次教训沉淀）

新增/调整一个 G-buffer 槽位时，以下**六处必须同时改**，缺一处就会出现"局部正确、全局错位"：

1. `WindowFrameResources.h`：`kGBufferCount` + `GBufferSlot` 枚举 + `Desc::gbufferFormats[]`
2. `WindowFrameResources.cpp`：`kGBufNames[]`（资源调试名）
3. 写 G-buffer 的着色器：`SV_TargetN` 输出（**槽序必须与全局 RTV 顺序一致**，不是各渲染器自己的第 N 个靶）
4. 各渲染器 PSO：`NumRenderTargets` + `RTVFormats[0..N-1]`（不写的槽也要声明格式）
5. 配置文件：`Content/Renderers/*.renderer.json` 的 `numRenderTargets` / `rtvFormats`
   **且格式名必须存在于 `PSOFactory::ParseFormat` 的映射表**（本次踩坑点）
6. G-buffer 的屏障/绑定循环：一律用 `kGBufferCount`，禁止手写 `0..4`

配套硬性约束：

- `OpaqueRenderer::Initialize` 已加**靶数不变量检查**（JSON 的 `numRenderTargets` vs `kGBufferCount`，不一致直接 Error）；
- `PSOFactory` 已加**未知格式名告警**（防"写了引擎不认识的格式名"静默通过）。

## 六、验证

- 日志：`rtvFormats` 末位由 `0` → `34`；无 `slot 5` 报错；无"不被识别"告警；`gbuffer PSO 靶数校验通过 (6 靶)`；
- 整轮运行 `0 error`，warning 均为既有噪声（天空异步未就绪、默认场景无 geometry、Tab 不匹配、空公告牌批次）。
