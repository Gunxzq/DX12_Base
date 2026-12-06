# 管线预热与首帧稳定（PipelineWarmup）

> 日期：2026-12-06　状态：🟡 **①②已实施（实测在跑），但画面问题仍在 → 本阶段暂停（用户 2026-12-06 指示不再推进）**
> 范围：**CORE 渲染管线**（编辑器 / Game 共用，不是编辑器专有）
> 关联：`RenderPipelineSpecification.md`（五层模型）、`WindowFrameResources.md`、`HzbChainModel.md`、
> `TemporalAA.md`、`HdrPipeline.md`、`PipelineStateLifecycle.md`、`../culling/PerViewResources.md`
> 触发：打开场景后"一开始闪、逐渐稳定"；排查确认**不是装配层**（槽位/块/桶已正常），而是
> "资源惰性创建 + 时间型收敛 + 切换残留"三类问题被混成"首帧"一个概念。

---

## 〇、一句话定案

**预热 = 把"首次可见前的隐式成本"显式化，且分三件事做，不要混成一个"首帧"：**

| 事 | 手段 | 谁负责 |
|:--|:--|:--|
| 资源不迟到 | **A 类资源在视口尺寸就绪时一次建好**（只建不写：不跑着色器、不产生像素写入） | 视口 / 各 Effects Manager |
| 不继承上一个场景 | **切换前把 A 类"已写入内容"重置为无效值**（资源**不销毁**，等于 BlankTexture 式的退化值） | `WorldController::SetWorld`（CORE 收口点） |
| 收敛有上限 | **整帧预热（不 Present 的 N 帧）**；不做"首帧直出" | `FrameDriver`（CORE） |

---

## 一、边界：先划清什么**不是**预热

| 现象 | 判定 | 理由 |
|:--|:--|:--|
| 剔除 ring（CullData/CullSegTable/DrawCommands）未分配 | ❌ **不是预热问题** | 没数据不分配是**正常行为**（2026-12-06 用户定案）；强制预分配只会白占内存 |
| "打开场景"被当成首帧 | ❌ 概念错位 | 编辑器打开文档后**视口尺寸已确定**，依赖尺寸的资源此刻就可以建；场景内容到达是另一条线（异步构建） |
| 场景内容（几何/材质/实例/剔除数据/空间索引） | ❌ 不是"跨场景资源" | 它们随场景生灭，属于 B 类 |
| Bloom / HZB / SSR 链在 `Execute` 里惰性建 | ✅ 预热问题 | 与**内容无关**，只与**尺寸**有关 |
| TAA 历史首帧为空 | ✅ 首帧稳定问题 | 收敛型，需要要么写历史、要么预热帧 |
| 自动曝光从初始值爬坡 | ✅ 收敛型 | 用户定案：**保留渐变**，靠预热帧收敛（不做首帧直出） |

---

## 二、资源两分法（本设计的核心划分）

**判定规则**：**A 类不持有实体句柄、不含世界内容；B 类一定含。**

### A 类 —— 跨场景可复用（键 = 视口/设备尺寸 + 格式）

| 资源 | 现状 | 备注 |
|:--|:--|:--|
| HDR/LDR 输出、SceneColor/Depth、GBuffer | 随 `WindowFrameResources` 分配 | 尺寸就绪即建 ✅ |
| 方向光阴影图（固定 2048²） | `LightManager` 注册方向光时建 | 跨场景可复用，**内容**随光源 |
| HZB 链（`HzbManager`） | 视口尺寸确定后建 | 内容首帧无效值 |
| Bloom 链（`BloomManager::EnsureChain`） | **在 `Execute` 内惰性建** ❌ | 应提到 `Prepare(w,h)` |
| SSR 反射链 + HZB 射线链（`SsrManager`） | 视口尺寸确定后建 | 同上，建议统一 Prepare |
| SSAO、TAA 历史（`TaaManager`） | 随视口尺寸 | TAA 有 `m_historyValid` 语义 |
| 剔除 ring 缓冲、描述符槽 | 首次使用时分配 | **保留现状**（没数据不分配） |
| PSO | `PSOFactory::GetOrCreate*` 惰性（全仓 5 处） | 见 §四 |

**生命周期**：视口创建 / `OnResize` 时建或重建；**切场景不销毁，只清内容**。

### B 类 —— 场景 / 会话相关（键 = 场景或会话）

几何 VB/IB、纹理与 SRV、材质表与材质 buffer、LOD、静态烘焙缓冲（`precomputed`）、空间索引、
实例数据、天空盒句柄、剔除数据（`CullData` 内容）。

**生命周期**：随场景构建产生、随会话销毁释放（走 `GpuWorkItem` + fence，规则 11/26）。

---

## 三、时机表（谁在什么时候做什么）

| 时点 | 动作 |
|:--|:--|
| **视口创建 / `OnResize`**（尺寸落定） | 建/重建全部 A 类 —— **只建不写**（不跑着色器、不产生像素写入）：Bloom 链、TAA 历史、HZB 链、SSR 反射链；阴影图保持既有触发。这是唯一"建 A 类"的位置 |
| **打开文档（会话激活）** | 只做**尺寸就绪检查**：A 类缺失才补建；不因"打开"再建一遍（打开文档 ≠ 首帧） |
| **切换场景 / 切换会话** | 把 A 类**已写入内容重置为无效值**（资源不销毁）：HZB → 退化值（按 reduction 配对）、TAA → 历史作废、桶 → `ClearBuckets()`；曝光**不重置**（保持渐变）。B 类按会话销毁 |
| **场景构建完成** | 不新建 A 类；只 `MarkDirty`（桶/空间索引/槽位表重建），与 2026-12-06 已修的置脏点一致 |

> 为什么"切换前重置"必须显式做：A 类跨场景复用。若把上一场景的**写入内容**留着，新场景第一帧就会读到
> 上一场景的桶条目 / TAA 历史 / HZB 遮挡值 → 表现为残留、闪一下，甚至越界（已踩过 `Entry*` 悬垂）。
> 注意区分两件事：**资源不销毁**（建了就一直复用，只随尺寸变化重建）、**内容要作废**（重置为退化值）。

---

## 四、PSO 现状与预编译

**现状（2026-12-06 核实）**：真正经 `RendererManager::AddRenderer()` 实例化的只有 **`OpaqueRenderer`（"opaque"）** 一处；
其余渲染器（skinned / transparent / billboard / water）走 `PSOFactory::GetOrCreate*` **惰性创建**，
即"变体 PSO 在首次绘制时才编译"。

**定案**：`PSOFactory` 增加 `Precompile(rendererName)` —— 遍历 `RendererDesc.variants` 调
`CreateVariantPSO`，由各渲染器在 `Initialize()` 末尾调用（编辑器 Debug 全预编译；运行时可分批或延后）。

**注意边界**：PSO 预编译只消除"首次绘制卡顿"，**不解决画面收敛**（那是 §五 的事）。

---

## 五、收敛型效果：保留渐变，靠预热帧

| 效果 | 定案 | 待定细节 |
|:--|:--|:--|
| 自动曝光 | **不做首帧直出**（保留由暗到亮的渐变，用户 2026-12-06 定案） | — |
| TAA 历史 | history 无效帧不混合（现状）；建议**把当前帧写入历史**并把 jitter 相位归零 | 收益 1 帧，待评估改动面 |
| 整帧预热 | `FrameDriver::WarmupFrames(n)`：照常录制/提交但**不 Present**、**不推进动画与物理时间**；n 默认 2~4，可配（`renderer.json`） | 预热帧是否冻结 `MainTimer::gameTime` |

预热期间视口保持"加载中"占位，不显示半收敛画面；预热结束后进入正常帧循环，时间轴从原值继续。

---

## 六、验收清单

1. **打开场景**：视口可见的**第一帧**就没有"链刚建/资源迟到"的跳变（A 类已在尺寸就绪时建好）；
2. **切换场景**：无上一场景残留（桶 / TAA 历史 / HZB 内容已清），无悬垂条目；
3. **首次绘制不编译 PSO**：日志无新增 PSO 创建；
4. **预热帧可配**：预热期间不露出曝光爬坡痕迹，预热结束后时间轴连续；
5. **剔除 ring 行为不变**：没数据不分配（不因预热被强制分配）。

---

## 七、未决项

1. TAA 无效帧是否**把当前帧写入 history**（省 1 帧 vs 改动面）；
2. 预热帧是否冻结 `MainTimer` 的 gameTime（影响动画/物理首帧）；
3. PSO 预编译范围（编辑器全量 / 运行时分批）；
4. `FrameDriver::WarmupFrames(n)` 的开关与默认帧数（`renderer.json` 字段命名待定）。

---

## 八、实施记录（2026-12-06，① ② 已落地）

| 步 | 落点 | 内容 |
|:--|:--|:--|
| ①A | `BloomManager::Prepare(w,h)` | 只建 bloom 链（资源 + 槽），不写内容；`Execute` 内的 `EnsureChain` 保留作幂等兜底 |
| ①A | `TaaManager::Prepare(w,h)` | 只建历史纹理；新建即 `m_historyValid=false` → 首帧走无历史分支 |
| ①A | `Scene3DViewport::CreateRenderTarget`（尺寸落定处） | 调用上面两个 `Prepare` —— **只建不写**，不跑着色器；HZB 链与 SSR 反射链仍由各自 `Initialize/OnResize` 在尺寸就绪时建 |
| ②B | `HzbManager::ResetChainContent()` | 逐链重填退化值（按 `reduction` 配对：Farthest→0.0 / Nearest→1.0），**资源不销毁** |
| ②B | `TaaManager::InvalidateHistory()` | 历史作废（不销毁资源），下一帧重新累积 |
| ②B | `WorldController::SetWorld(...)`（CORE 收口点） | 换世界时：`HzbManager::ResetChainContent()` + `TaaManager::InvalidateHistory()` + `RenderSlotCache::ClearBuckets()` |

**为什么挂在 `WorldController::SetWorld`**：它是编辑器会话切换与 Game 场景切换的**共同收口点**（`SessionRegistry::Activate` / `Editor` 的激活回调都走它），
放在这里保证"换世界"这件事只有一处触发重置，不必在编辑器与 Game 各写一遍。

**未落地**：③整帧预热（`FrameDriver::WarmupFrames`）与 ④PSO 预编译 —— 见 §七。

---

## 九、实测反馈与阶段结论（2026-12-06）

**①② 确实生效（日志可证，run @ 18:32）**：

| 证据 | 说明 |
|:--|:--|
| `[HzbManager] 内容重置为退化值（切换兜底）: chains=3` | ②"切换时重置写入内容"已执行（3 条链全部重填退化值） |
| `[CacheDiag] rebuilt=1 slotEntities=5 blockExpanded=1 … bucketEntries=0` → 下一帧 `culled=1 bucketEntries=26` | 渲染数据链通：槽位表 5 实体、块展开 1 条、桶 26 条 |

**但用户实测：画面问题（闪烁 / 可见性）仍然存在。**

**阶段结论**：

1. **预热不是（唯一）根因** —— 资源创建时机与切换残留都已按本设计处理并跑起来，观感问题依旧；
2. 因此本阶段**暂停推进**（不再做 ③整帧预热 / ④PSO 预编译），避免继续在"收敛时长"上叠改动；
3. 待重新定位的方向（尚未验证，仅记录不结论）：TAA 抖动/历史相位、自动曝光收敛速率、
   视口 RT 尺寸与 UI 层刷新时序、以及"画面看起来在闪"是否来自呈现路径（Present/ImGui 合成）而非场景渲染本身；
4. 本文件的分层口径（A/B 类资源划分、只建不写、重置不销毁）**继续有效**，后续可作为约束复用。
