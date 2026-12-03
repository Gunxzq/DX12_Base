# Docs 文档索引

引擎设计文档按类别组织，避免重复设计已在计划中的模块。

---

## 📐 架构设计 (`architecture/`)

> 目录按主题划分 7 簇：`core/`（基础设施）、`rendering/`（渲染管线）、`culling/`（剔除系统）、`assets/`（资产体系）、`scene/`（场景与实体）、`editor/`（编辑器）、`animation/`（动画）。

### 🏗️ core/ — 基础设施与总览

| 文档 | 内容 | 状态 |
|------|------|------|
| **EngineConstraints** | 引擎开发约束：系统调度、多线程安全、GPU 屏障规则、对齐要求 | ✅ 活跃 |
| **EngineOverview** | **ECS 统一数据源 + Manager 打包器设计（ECS Registry 唯一数据源，Manager 不持私有数据）** | ✅ 活跃 |
| **DirectoryStructure** | 目录结构划分原则 | ✅ 活跃 |
| **InitializationOrder** | 基础设施初始化顺序 | ✅ 活跃 |
| **Frame** | 帧循环与 BufferSegment 分配器 | ✅ 活跃 |
| **EventSystemAndDataLayer** | 事件系统四层架构 + 数据层（ECS / SharedDataStore）关系 | ✅ |
| **SnapshotSystem** | **操作快照 + 文件变更检测 + 热重载** | ✅ 活跃 |
| **AsyncPipelineResponsibilities** | 异步管线职责划分 | ✅ 活跃 |
| **ProjectConfigSystem** | 项目配置系统 | ✅ 活跃 |
| **config** | JSON/INI 格式策略讨论 | ✅ 活跃 |
| **InputSystem** | 输入系统（声明式推送模式） | ✅ 活跃 |
| **SingleFrameStep** | **单帧步进调试（2026-08-11）：暂停/步进一帧 + ImGui 控制 + 错误帧转储 + 无输入步进（相机命令记录/回放，命令序列与录制功能紧密联系——SnapshotSystem L3 同模式）。原目标（拿错误帧定案移动闪烁根因）已达成（L2c 已修复）、实现已回退，保留为通用调试工具设计储备** | 📁 设计储备 |

> - **重要**：Snapshot System L1 `FileSnapshot` 已提供文件级变更监听能力，任何需要热重载的模块（如 ConfigManager）应订阅其事件，不要重新设计文件监听器。
> - 配置系统相关模块：**ConfigManager**（配置加载器）、**ErrorReporter**（错误报告器）。完整架构见 `Docs/notes/configSystem.md`。

### 🎨 rendering/ — 渲染管线

| 文档 | 内容 | 状态 |
|------|------|------|
| **RendererDataDriven** | **渲染器数据驱动与绑定架构：PSO 集合描述（几何条件共享+变体各一）、静态描述/动态绑定分离、BeginFrame(pass)/Draw(item) 拆分、渲染项统一（全可能大渲染项 + bindings 模式 §4.2a1）、槽位全声明（§2.2，含 Constants32/CBV 数据源判别）、RenderContext 外观（get 透传+占位兜底）、几何/材质条件校验、特殊渲染器保留管理器、大型引擎（UE FMeshDrawCommand/Unity SRP）比对** | 📋 新设计 |
| **pass** | 渲染 Pass 组织方式 | ✅ 活跃 |
| **shadow** | 阴影贴图演进方向 | ✅ 活跃 |
| **BlockBaking** | **区块烘焙方案（2026-08-16 / 2026-08-27 / 2026-12-01 更新）：FrameSync 每帧重复计算（桶编号/DrawArgs/bucketMap/桶偏移/阴影派生）场景加载时烘焙固化。⚠️ 烘焙必要性大幅降低——2026-08-18 无桶流程定案后回调同步只需拼接、两张段表运行时生成、实例数据独立，各 Phase「已实施」的桶相关优化已随无桶流程回退/移出；无界描述符表基础设施（纹理侧 UINT_MAX range）早于 GPU 驱动剔除已存在、仍保留。区块现行定位 = CPU 空间划分粗筛单元（非烘焙数据）。**2026-12-01：文档中"静态实例一次上传"那条线（持久 source 池）经复核暂不实施——与三阶段紧缩有四处冲突（紧凑拷贝不可省/单源绑定/srcSlot 语义/构建器并行），且该链路已非瓶颈（实测合并上传 0.20~0.33ms），实际收敛为"持久化需要计算的数据"（StaticComponent 的 cachedWorld 等）。BlockBaker 未实施，全文保留为设计储备** | 📁 设计储备 |
| **ThreePassCompact** | **三阶段 GPU 紧缩（2026-12-01 建档，补 CS 注释长期引用的缺失文档）：阶段一剔除+计数（groupCounts/visibleList）→ 阶段二前缀和（groupOffsets）→ 阶段三按 srcSlot 把可见实例拷进紧凑列表并回填命令参数；VS 读 `gCompactInstanceList[gStartInstance + instanceID]`。含段表（CullSegTable/BatchSegTable）定位、CData/InstanceData/命令 56B 布局、五条硬约束（gStartInstance 走 CONSTANT 而非 StartInstanceLocation、t12 绑 0 危险、越界防护、命令缓冲必须 UAV、srcSlot≠groupId），以及与"持久实例大池"的关系** | ✅ 现行实现 |
| **StaticEntityPersistentBuffer** | **静态实体持久化 v2（方案定稿）：三数据源 = StaticComponent（worldDirty/cachedWorld/cachedWorldInvTranspose/cachedWorldBounds）+ RenderSlotCache + sceneEnvironment.precomputed；铁律：持久资源必须走 `GpuResourceManager::CreateBuffer`(committed)，禁止用 FrameResourceManager RingBuffer / FrameScratchAllocator（早期失败根因：被 Reclaim → 地址失效）。**2026-12-01 §六：GPU 侧持久实例缓冲（persistentInstanceAddress）未实施且暂不做**——实际收敛为"持久化需要计算的数据"，CPU 缓存矩阵已被 OpaqueRenderItemBuilder 直接消费** | 🚧 方案定稿（CPU 侧已落地） |
| **HdrPipeline** | **HDR 管线 + 色调映射（2026-12-02 可用 · HDR 已锁死）**：`renderer.json` 的 `hdr{exposure,ev,tonemap,saturation,contrast,srgbEncode,debugOverRange,auto*,bloom*}` 参数；**HDR 锁死（2026-12-02 执行）**：`hdr.enabled` 开关已删除、sceneColor 恒为 `R16G16B16A16_FLOAT`、Tonemap 相位恒执行、LDR 输出靶恒建 + `RenderPhase::LdrProcess`（ACES 拟合 + 饱和度 + sRGB 编码）。单一事实来源 `GetSceneColorFormat()`（含 Grid/Wireframe/SSR 合成已全部跟随）。**色彩空间由 DDS 格式携带**：`AssetTool dds-srgb` 已把 City 32 张颜色贴图标记 `_SRGB`、19 张数据贴图保持线性，曝光基线 `exposure 0.35 × 2^0.5 ≈ 0.495`。**遗留**：运行时切换需重建 PSO+RT、§8 色彩空间规范（命名/导入预设/加载器拦截）属待讨论议题。**§9 自动曝光**（2026-12-02 已验证运行）：全 GPU 三段式（64×64 亮度 → 1×1 对数均值 → ping-pong 时域适应，EV 空间 + 死区 + 步进限幅 + 中心加权测光），结果作 t1 叠乘进 Tonemap；与 TAA 同属独立相位 `RenderPhase::TAA` 并由 `AddDependency` 排序（Tonemap 在 `RenderPhase::LdrProcess`）（此前两次 `X3003` 着色器编译失败导致它从未运行，已修）。**§10 天空 HDR**：A 方案（`sceneEnvironment.skybox.intensity`）已实施并验证——City 2.5、推荐 1.5~4.0，天空进入 HDR 区间；B 程序化 HDR 天空 / C HDRI 立方体列为后续可选，天空与 `autoKey`/`ambient` 的联动见 §10.4。**§11 规划（2026-12-02 定方向；**2026-12-03 已实施**：`sceneEnvironment.hdr`（`HdrDesc` + `autoExposure` + `bloom`）四端闭环——Desc/容错序列化/`SceneConstructor` 应用/`EditorSceneManager` 导出；面板由 `RenderSettingsPanel` 改名为 **`EnvironmentPanel`**；TAA/SSR 仍留 `renderer.json` 作**引擎全局**）**：HDR 参数应从 `renderer.json` 全局迁到 `sceneEnvironment.hdr`（**环境地图级**），**HDR 定位（2026-12-02 纠正）**：真实动机是 **TAA**（时域累积需要 float 缓冲，LDR 会截断高光导致抖动/能量损失），Bloom/SSR 同样依赖；**定案 HDR 应锁死为始终启用**（对齐 UE/Unity HDRP），本轮暂不执行；§11 环境化**已延后**。配套 `Environment` 面板（`Docs/architecture/editor/EditorPanelSystem.md` §九）统一编辑 ambient/skybox/HDR/AE。**§12 Bloom**（2026-12-02 实施 · 默认关闭）：半分辨率 5 级 `R16G16B16A16_FLOAT` 链（BrightPass 软阈值 → 逐级 Downsample → tent Upsample 累加），Tonemap 采样 `t2` 做 `hdr += bloom*intensity`；同相位依赖排序（Tonemap 依赖 Bloom 与 AE）；不反馈进自动曝光（AE 只测 sceneColor） | ✅ 可用 |
| **LOD** | LOD 系统 | ✅ 活跃 |
| **AmbientOcclusion** | 环境光遮蔽 | ✅ 活跃 |
| **PipelineStateLifecycle** | **PSO 数据驱动与生命周期状态机（2026-12-03 记录 · 低优先级 · 未实施）**：现状引擎内约 **20 处** `CreateGraphicsPipelineState`（Shadow 5 / Rain 3 / PSOFactory 2 / Tonemap 2 / Terrain 2 / Ssao 2 / SSR 2 / Grid 1 / Water 1…），`renderer.json` 无 `pipelines` 段，`OnResize` 内重建逻辑分裂（`LightingRenderer` 甚至空实现）。设计：`PipelineStateRegistry` 作唯一入口，**缓存键 = 着色器入口 + 输入布局 + RTV/DSV 格式 + 状态哈希 + 根签名**（覆盖规则 16 的 DSVFormat 不匹配、规则 6 的静态采样器缺失、规则 7 的输入布局错位三个历史坑）；`renderer.json` 增 `pipelines` 段；生命周期 `Requested→Compiled→Active→Stale→Rebuilt/Released`，失效事件来自格式变化/质量档/热重载。阶段 S0 统一入口+3 试点 → S1 数据驱动 → S2 状态机 → S3 全量迁移+统计挂 MonitorHub | 📋 记录（未实施） |
| **EnvironmentLayer** | **大气环境层（2026-12-03）**：`Engine/Renderer/Environment/`（`EnvironmentLayer` + `Fog/` + `Weather/` + `Water/`），**层而非管理器**——只做聚合入口与命名，不持有状态/GPU 资源、**不合并 CB**、不做状态机；**层负责内部模块初始化**（`Initialize(device)` → Fog 环缓冲 + Water 波浪环缓冲；Weather 纯数据）。成员保留各自频率（雾=每帧 / 天气=低频 / 水=每帧）。入口 `EnvironmentLayer::Get()` 与 `SceneManager::GetAtmosphereLayer()`（注意与 `GetEnvironment()` 返回 `EnvironmentDesc` 区分）。同批完成 **S0 借通道清理**：`FogConstants` 增 `SurfaceParams`（x=湿润度 y=闪电倍率），`CameraPos.w`/`SunDirection.w` 不再借用。迁移：目录/include 全量更新；**消费者调用点已全收敛**（上层 19 处 `XxxManager::GetInstance()` 全部改为经层，仅剩三个管理器自身实现文件内的自引用） | ✅ 已落地 |
| **FogSystem** | **雾效（2026-12-03）：解析距离雾 + 高度雾 + 太阳前向散射**（保底档：零额外 pass、零显存，`lighting`/`sky`/`water` 共用一套参数与同一 `ApplyAnalyticFog`；天空仅地平线带融雾）。**参数单一来源 `FogManager`**（`FogConstants`；**2026-12-03 起为 144B**：新增 `SurfaceParams`（x=地表湿润度 / y=闪电倍率），取代此前借用 `CameraPos.w`/`SunDirection.w` 的做法；自带 UPLOAD 环缓冲，根签名槽位 lighting=slot13/b3、sky=slot4/b3、water=slot11/b4）。**与剔除系统协同（opt-in，2026-12-03 修正）**：`GetMaxViewDistance()` 是唯一来源，但**只对显式声明了可见距离（`transform.cullDistance > 0`）的对象生效**——不透明构建器 CPU 侧取 `min(cullDistance, maxViewDistance)` 为权威，GPU 阶段一按 `CullData.flags` 的 `bit1`（`kCullFlagFogCullOptIn`）兜底复核，阴影段同样仅对这类对象裁剪；**没有 `cullDistance` 的连续几何（地形/map 区块/山/程序化地面/水）天然豁免**（此前全局截断误剔了 City 381 个地块，抬高度会露洞）。`CullData.castsShadow` 已扩为 `flags` 位域（bit0=投射 / bit1=雾截断 opt-in，尺寸仍 64B）。可观测日志 `[CullingLayer][Diag] fogDist=` / `[ShadowFogCull] fogCulled=`。**Froxel 体积雾设计保留但暂缓（2026-12-03 用户定案）**；`GpuResourceManager::CreateTexture3D` 已备好 | ✅ 现行（体积雾暂缓） |
| **VfxRoadmap** | **VFX 路线图（2026-12-03 规划）：雨粒子浅→深四档**（T0 屏幕雨幕 0.5~1 天 / T1 GPU 实例化雨丝 1~2 天 / T2 CPU 粒子系统 v1 3~5 天 / T3 GPU 驱动粒子 1~2 周）+ **雨 Tier1 文件级落地清单**（`Rain.hlsl` / `RainRenderer` / 持久实例缓冲 / 透明相位接线 / fog=b3、rain=b2 槽约定 / soft-particle 深度渐隐）+ **景深三档与插入点**（PostProcess 之后、TAA 之前；CoC 来源由"线性深度阈值→镜头参数→与 TAA 共享 jitter"递进）+ **质量档位/降级表**（Low=T0、Medium=T1+景深浅、High=T1+景深中、Ultra=T3+景深深+Froxel）。**✅ T1 已实现并运行时验证（2026-12-03，效果明显）**：`Shaders/Rain.hlsl`（`SV_VertexID` 四边形 + **PS 程序化雨丝轮廓，无纹理资产** + soft-particle + 复解析雾）、`RainRenderer`（根签名 b0 参数/t0 实例根SVB/t1 深度/b3 雾、`CULL_NONE` + 深度测试开写关 + 反向 Z `GREATER_EQUAL`）、透明相位水之后、对称屏障。**雨参数已接场景文件 `sceneEnvironment.weather`**（`RainDesc` 容错解析 → `WeatherManager` 单例 → 雨系统每帧拉取 → 导出回写），字段表与调参指引见文档 §三.5 ；**§十 解析雾进阶玩法（2026-12-03 已实施）**：①多层高度雾=✅已实施（`MistLayerParams` 第二层 τ，两层按光学厚度混色）②视距/密度时间平滑=✅已实施（`FogManager` τ=1.2s 指数逼近，剔除截断距离同步缓变）③太阳方向影响雾色=✅已补齐（逆光 HG + 背光冷色偏移）④屏幕空间噪声扰动=可选未做（需 sky/water 同步） | ✅ T1 现行；解析雾 ①②③ 已实施（T0/T2/T3、景深与 ④ 待定） |
| **Reflection** | 反射探针系统 | ✅ 活跃 |
| **AdaptiveFarPlane** | 自适应远平面（双视锥体已落地；空间哈希/动态远平面**2026-12-01 定案：仅适用狭窄空间，列为设计储备·不推进**，FarPlane 维持固定 2500/剔除 4500；含 HZB 俯仰误剔 P0/P1 移除归档） | ✅ 第一层实现 / 📋 第二层储备 |
| **FormatConsistency** | DXGI 格式一致性 | ✅ 活跃 |
| **TemporalAA** | **TAA（2026-12-02 P2+P3 已实施 · 已锁死恒开）**：`CameraManager` 内 `HaltonSeq(2,3)` 8 相位抖动写进渲染用投影（另存未抖动 `ProjectionUnjittered/ViewProjUnjittered/PrevViewProjUnjittered` 供重投影），**`taa.enabled` 已移除**（抖动恒开、系统无条件注册），相位由统一 `SetSampleIndex(FrameCount)` 确定性给出；**抖动 NDC 换算跟随 viewport**（`SetJitterViewportSize`，每帧同步不重算矩阵）；`TaaManager` **三套 ping-pong**：颜色 `RGBA16F` + 历史深度 `R32_FLOAT` + 历史法线 `RGBA16F`；`Shaders/Taa.cs.hlsl` 按 UE/HDRP 常规做「`uv-jitter` 还原 → 深度重建世界 → 未抖动 PrevViewProj 重投影 → `prevUV+prevJitter` 采样（**Catmull-Rom 9-tap**）→ **YCoCg 方差裁剪** → **深度视差 + 法线点积失配剔除** → **反光像素 SSR 未命中跳过历史** → lerp → **细节恢复锐化**」并写回历史深度/法线；**52 dwords 根常量、根签名 12 参数、不改 PassConstants**；**相位拆分（2026-12-02）**：TAA 独立成相位 `RenderPhase::TAA`（AE → TAA resolve），其后 `RenderPhase::LdrProcess` 内只剩 **Bloom → Tonemap**（可并行挂其它后处理；Bloom 采样 TAA 结果）。参数 `taa{blendWeight, sharpen, varianceGamma, normalThreshold}`。**P3 速度缓冲**：G-buffer 扩到 **6 槽**（新增 `Velocity` = `R16G16_FLOAT`，UV 空间速度），`color/skinned/Terrain` 三着色器写入 `curUV − prevUV`（float32 世界位置 × 两帧 ViewProj，含抖动差）；TAA 以 `t8` 速度**优先** `histUV = uv − velocity`，深度重建仅在速度无效时回退（远处不再受深度重建误差影响）。**仍缺/限制**：蒙皮无上一帧骨骼位姿（速度退化为相机运动）；水面属透明 pass 不在 G-buffer 内 | ✅ P2+P3 可用 |
| **ReversedZMigration** | **Reversed-Z 深度约定迁移（2026-11-30，待编译验证）：约定（近=1 远=0 / 清除 0 / GREATER / 天空判近 0）+ 16 处投影构造收口到 `Depth::*`（`Engine/Renderer/RHI/DepthConvention.h`，无开关）+ RHI 比较与清除全覆盖 + HZB 语义联动（**归约 max→min**、远值填 0、objNear 取 max、剔除比较翻转）+ 着色器阈值；未接驳：阴影 `compareDepth` 编码与 `DepthBias` 符号（阴影未启用）** | 🚧 待验证 |
| **HzbChainModel** | **HZB 链模型定案（2026-11-30，部分实施）：管理器语义无关（不引入 type，改为链描述元数据 reduction/format/resolution/sliceCount/cadence/depthSourceId）；始终数组（对外单元素数组，shader 一律 `Texture2DArray`+slice）；分辨率差异走 **mip**（消费方按需取层级）而非 slice；频率与格式解耦（剔除链 OnDemand / 射线链 EveryFrame；构建可双 UAV 合并不强制，**不影响剔除 dispatch 数**）；阵营归属：min=遮挡剔除、max=SSR/SSGI/接触阴影/体积雾。**2026-12-01 现行**：链内容为**深度图原样 NDC**（构建端不线性化，消费端比较时 `LinearizeNdc`）；`SsrManager` 持有 `Nearest(max)` 链，SSR 以**分层 DDA**（粗层整格空域跳过 + mip0 逐 texel 精判）消费；严格多级下探与 R16 为可选项，多视口 slice 扩展待做** | ✅ 已实施 |
| **FrameResourceManager** | 帧资源分配器职责与配置化方向 | ✅ 活跃 |
| **RenderDataAccess** | 渲染管线数据访问规则 | ✅ 活跃 |
| **SceneRenderingFlow** | **场景渲染全链路（2026-12-02 建档）**：把**剔除系统**与**管线层**串在一条时间线上——①CPU：L1 空间粗筛（`SpatialHashGrid::QueryAllFrustums`，多视锥含光源）→ `CulledSet` → `RenderSlotCache::Dispatch` 按 `ShaderType` 分桶（块展开走 `m_blockExpanded`）→ 各 Builder `ForEachBucket("<renderer>")` 精筛 + `BatchKey` 批次聚合 → 间接命令；②GPU：`EditorInstanceCullingSystem`（`RenderPhase::Dispatch`）三阶段剔除（多视锥 + HZB 遮挡 → 前缀和 → 紧凑拷贝 + 写 DrawCommands）；③各 Pass 录制（Opaque 绑 6 靶 → `ExecuteIndirect`）。含**相位 → 系统 → 输入输出表**（15 个相位）、**剔除三层对照**（L1 实体粒度 / L2 实例粒度 / L3 HZB，且 HZB 消费的是上一帧）、**渲染器选择链**（shaderType → `MaterialRoute` → 桶 → Builder → PSO 变体 → 绘制方式）、跨层约束与五项缺口 | 📋 现状梳理 |
| **PipelineLayer** | **管线层（数据驱动）模块与依赖（2026-12-02 建档）**：`Engine/Renderer/PipelineLayer/` 六个模块——`BindSlot.h`（语义槽位 `BindSlot`/`BindType`/`BindValue`/`BindList`/`RootParamDesc`）、`PSOFactory`（`renderer.json` → `RendererDesc` → 根签名 / PSO 集合 / 线框 PSO，含格式名映射与未知格式告警）、`RendererManager`（`AddRenderer` 驻留 + `RendererInstance{desc,rootSig,psoSet,slotToIndex}` + `BuildBindings`/`ApplyBindList`）、`ShaderRoute`（`shaderType` → 渲染器/变体路由）、`RenderSlotCache`（ECS → 材质槽表 → 按 `shaderType` 分桶）。内部依赖无环（`BindSlot←PSOFactory←RendererManager`、`ShaderRoute←RenderSlotCache`）。**数据驱动边界**：PSO 集合/根签名/绑定映射已数据化，渲染流程与多数渲染器（skinned/terrain/sky/water/billboard）仍手写。含六条硬约束（格式名必须可解析、靶数 = `kGBufferCount`、静态采样器需声明、语义槽 ≠ 物理索引等） | 📋 现状梳理 |
| **RenderPipelineSpecification** | **渲染管线规范（5 层模型：ECS → 材质槽桶 → Builder → Renderer → FrameDriver；材质槽机制/水实体规范/扩展 5 步/铁律）。2026-08-27 更新：5 层模型主体活跃（标准构建器/管线属早期模式）；§10.6 桶编号/偏移铁律**整节失效**（2026-08-18 无桶流程取代，保留为历史）；RenderPhase 以 Engine/Scheduler/RenderPhase.h 为准（新增 Dispatch/DerivedCollect）；合批键 = 5 字段 BatchKey（CullData 不合批、间接命令按 key 合批）；公告牌环境管线废弃、Billboard 阶段保留；§11 仅剩 #2（Game 透明消费，未实现·搁置）/#6（水持久 CB 旁路）未修复，其余已修复删除** | 📋 规范 |
| **SubMeshMaterialSlots** | 子网格材质槽模式（#22/#23/#24） | ✅ 活跃 |
| **EngineCoreFixedOverhead** | **引擎 CORE 固定开销记录（2026-08-10 存档）：TaskFlow 调度（dispatch ~10ms/每 Phase 重建+8 次 run+wait）、EditorBuilderUpload 执行体（块展开已引用化）、空场景 60 帧 = DWM/Vsync 同步锁、偶发 ~100ms 尖峰（资源 Purge）、Builder getComp 结论修正——下次排查帧率跳过指南** | ✅ 存档 |
| **BillboardSystemArchitecture** | **公告牌系统架构（2026-08-15 定案 / 2026-12-01 更新：P0+P1 已落地）**：二分法（LOD 代理 vs 环境装饰——City 树=环境装饰公告牌，视为资源非实体）；**几何展开已由 GS 改为 VS**（每实例 12 顶点 = 2 平面 × 6 顶点，PSO 去 GS、`DrawInstanced(12, N)`；原 GS 为龙书教学写法）；**桶模式**（`ShaderType::Billboard` + `SceneConstructor` 建 BillboardComponent/RenderSlotComponent + Builder 走 `ForEachBucket("billboard")`）；新增 `EditorBuildBillboard` / `EditorBillboardRenderSystem`（`RenderPhase::Billboard`，深度只测不写）；**直接绘制**，不涉及 `ExecuteIndirect`；纹理改走材质 `BaseColorTexIndex`（专用 Texture2DArray 无供给链）。**2026-12-01 补充：数据驱动迁移 + 视觉三修**——公告牌是**组件标签 + JSON 校验配置**（`components.billboard`，schema 已加 `mode: xcross`、尺寸可推导、`minDistance/maxDistance`、`mesh` 可与 billboard 共存但 `mesh.materials` 必须为空），`SceneConstructor` 不按 geometry 名硬编码；**深度**改 Reversed-Z（`DepthFunc=GREATER` + 写深度 + 屏障 `DEPTH_WRITE`）；**比例**改用 `.dxmesh` 头 AABB 的显式单片尺寸，`tree5`（横向树列，X=7.62/Y=1.76）**回退网格**，当前转换 1674 个实体（tree+tree2），数据副本 `City.scene.billboard.json` 待人工替换；**颜色**已定位为"公告牌绕过延迟光照"（缺 SSAO/环境反射 + opaque 不 clip 而公告牌 clip + 树材质 emissive=0.54），修法待定（补光照项 / 改写 G-buffer）。**2026-12-01 三次修正**：① VS 改**底部对齐**展开（`offset.y=(1−uv.y)×H`，修"半棵树埋地"）；② 光照结论按现代引擎——树应 Lit 但不需要 SSAO/反射，保留独立 lit PS 属合理简化，**颜色主因是树材质 `emissive=0.54` 误判 → 已置 0**；③ **按纹理识别全部树公告牌化**（凡用 `mat_5754a57993d4` 即视为树）：tree/tree2 原地转（1.671×1.770 / 1.309×2.288），**tree5 是横向树列（120 顶点=5 棵×24）→ 拆 5 个实体**（位置按 quaternion×scale 叠加），billboard 共 **12139**、仍走网格的树 **0**、实体数 6854→**15226**（彻底解法=P3 实例化）。**公告牌管理器目前不存在**（属 P3 资产化）。⚠️ 方案四曾实施内容 2026-08-26 已回退（帧率根因实为 CPU 侧 FrameSync 参数预备）；**4 行矩阵位置纹理判错误方向**（正确：灰度图/高度图→CPU/离线→标准几何数据） | 🚧 P0/P1 已落地 |
| **WaterSystemArchitecture** | 水体系统架构 | ✅ 活跃 |
| **WindowFrameResources** | 窗口帧资源（G-buffer/SceneColor/DepthStencil） | ✅ 活跃 |

### 🎯 culling/ — 剔除系统

> 2026-08-27 整理：各文件已加**阶段定位**头（现行无桶流程阶段模型 S1~S7，基于
> `Editor/EditorLib/Core/Systems` 实证）；目录内 `README.md` 为总览（链路阶段图 + 文件→阶段映射）。
> 注：`GPU-Drive` 原误列于 rendering/ 簇（文件物理在 `culling/`），已移入本簇。
> 文件已按阶段重命名（2026-08-27）：总览类不编号（`CullingBlueprint`/`CullingPipeline`）、
> 具体阶段文档编号（`S1_SpatialCulling`/`S5_HZBOcclusion`/`S7_ShadowCulling`）；各文件内部按阶段重排（阶段索引）进行中。

| 文档 | 阶段 | 内容 | 状态 |
|------|:--:|------|------|
| **README**（目录总览） | — | **剔除链路阶段图（S0 蓝图 → S1 粗筛 → S2 材质分桶 → S3 CPU 构建器 → S4 拼接上传 → S5 GPU 剔除 CS → S6 间接绘制 → S7 阴影剔除）+ 文件→阶段映射表** | ✅ 活跃 |
| **CullingBlueprint** | S0 | **GPU Driven 剔除分层蓝图（总览/历史蓝图）：L1/L2/L3 三层模型（2026-08-06 定稿，2026-08-11 §4.3 终版）：L1 CPU 块级粗筛（✅）+ L2 GPU 实例级剔除（蓝图期数据流已被 2026-08-18 无桶流程取代，标历史）+ L3 遮挡（✅ TwoPassHZB）；集群（BlockComponent）= 纯剔除豁免器（暂缓）；区块 = 块 ECS 组件；不预展开（CulledSet 简洁引用）；块配置化 blockConfig（阶段 0 ✅）——日志实证 City 53-60 / City4 39-51 FPS** | 📋 历史蓝图 |
| **CullingPipeline** | S1~S5 总览 | **实例剔除管线总架构（2026-08-10，2026-08-11 修订）：剔除系统 = 管道/生产者（空间哈希粗筛 → 预测视锥粗块候选 → 统一上传 → 剔除 CS → 剔除结果），渲染管线 = 消费者（块展开/ExecuteIndirect/材质槽/LOD）；中间层接口解耦；LOD 选择归属构建器（不跟随 CS 输出）；动态实体 <50 CPU 视锥 + GPU 化预留；三层抽象规划。⚠️ 桶接口（GetBucketMapSRV/GetBucketOffsets）已随 2026-08-18 无桶流程废弃（→ SetCullData + SetSegmentTables 两张段表），正文桶流程标注过时** | ⚠️ 部分过时 |
| **S5_HZBOcclusion** | S5 | **两趟 HZB 遮挡剔除（L3 遮挡层）：确认当前架构即标准两趟（早期/晚期 HZB）形态、无需 PrePassDepth；2026-08-13 朴素化（P0/P1/fovea/三档联动移除，仅 kHZBNearPlane=0.5 写死 + 4 采样比较 + 首帧/场景切换远值 1.0 兜底 + NDC→UV Y 翻转/角点守卫/空数据防御修复）。2026-08-27 验证：✅ 剔除能力完全正常化（运行时无异常，City 稳定 60 FPS / City4 未做块分割稳定 50 FPS），帧率复测关闭；SSR 生成链路已恢复（详见 `BugFix_SSR_WaterGrayAndTrace_20261130` / `SSR_Roadmap_20261130` 阶段 B；现行：HZB 内容为深度图原样 NDC，剔除链 `Farthest(min)`、射线链 `Nearest(max)`，空域跳过由 SSR 分层 DDA 消费射线链实现）** | ✅ 活跃 |
| **PerViewResources** | **独立视口独立资源设计（2026-12-02 设计稿·未实施）**：替代"共用同一命令资源的不同段"——每个视口各自拥有 `DrawCommands_v` / `GroupCounts_v,Offsets_v,Atomic_v` / `CompactInstanceList_v`，**每视口一次 dispatch（A1）**，索引里不再出现"视口×批/视口×实例"乘法；`CullParams` 增 `viewIndex`（四端同步）；共享只保留输入侧（`CullData`/`gVisibleList` 带掩码/`gVisibleCount`/`ViewFrustumData[]`）。含数据模型表、资源生命周期（每视口帧资源条目 + 独立描述符槽）、CS 三阶段改造、CPU 侧 `CullingPassContext[v]`、消费端改造、四条不变量、M1~M3 分阶段迁移与验收标准。**历史三坑（NumElements 单视口/段容量单视口/未扣 FirstElement）在新结构下结构性消失**；§〇 定义**多视口层（ViewRegistry / 多视口管理器）**：视口登记（role/index/bit/相机/光源/HZB 链/depthSourceId）+ 每视口资源租约 + 每视口一次 dispatch 调度 + 消费端查询 + 每视口健康度日志，并明确其与 `CullingLayer`/`CullingResourceManager`/`FrameResourceManager` 的分层边界。**HZB 多视口 slice 扩展（`sliceCount ≥ 活跃视口数`）由此层统一填表** | 📝 设计稿 |
| **S7_ShadowCulling** | S7 | **✅ 2026-08-27 改造定案：gViewMask 统一 32 位掩码（mainViewMask/shadowViewMask 合并，一个 CullData 结果以掩码位表达多视口可见性）+ ViewFrustumData 每视口数组（视锥/ViewProj/lightPosRange/hzbIndex/hzbMipCount/viewBit）+ CullParams 瘦身（移除 gViewPlanes[6]/gPlanes[6]，仅传数组大小，单次 dispatch 逐实例全视口循环）+ HZB 改 Texture2DArray（Slice=视口索引）+ 掩码随 gVisibleList(u2) 三元组（groupId,srcSlot,viewBit，uint2→uint3）承载——待实施**； **GPU 驱动阴影剔除方案（2026-08-13）：三阶段剔除架构（主视口/阴影/光源）+ 大一统候选集（GTA 合并，输入一份共享）+ 每光源独立输出 + 阴影剔除输入=全量实例（相机背后投影物不缺失）+ 多光源多次 dispatch（行业标准）+ Editor 接入路径。⏸ 2026-08-27：尚未回归——2026-08-18 无桶流程重构后 dispatch 循环 + 阴影渲染整块注释停用（CS 阴影分支保留）；文中"材质桶段"等桶相关内容已标历史**；**2026-12-03 已回归**：恢复独立阴影构建器 `ShadowRenderItemBuilder`（每几何一条**整索引区间**命令 + 每实体一条实例 + 每实例一条 CullData，`castsShadow` 过滤，不做 CPU 侧视锥剔除），作为段表**第三段**（opaque / billboard / shadow）追加；阴影 pass 按 `[段表[idx-1], 段表[idx])` 只消费 view1 本段命令；同日修正方向光采样侧（`SampleDirShadow` 未使用 `Bias`、`NormalBias` 沿 lightDir 而非法线）→ 详见 `bugs/BugFix_ShadowBuilderSegment_20261203.md` | ✅ 已回归 |
| **S1_SpatialCulling** | S1 | **八叉树空间划分 + 剔除管线 + Raycaster 统一架构（原 cull.md/Raycaster.md 已合并入本文并删除，要点见 §8）。⚠️ 历史设计方案（2026-07-25 实施前设计）——核心思路已落地：空间哈希 = `SpatialHashGrid`（原 OctreeSystem 改名）、双轨制 Build/AddEntity、粗筛候选集、Raycaster 可见集驱动** | ⚠️ 历史设计 |

### 📦 assets/ — 资产体系

| 文档 | 内容 | 状态 |
|------|------|------|
| **AssetSpecification** | **资产规范：原子资产（Mesh/Material/Texture/Skeleton/Animation 五元组）、复合资产（Character/Scene/Terrain/ParticleSystem）、加载器注册表、文件格式规范** | 📋 新设计 |
| **AssetTypeDefinition** | **资产类型定义（AssetType）——新增类型时需同步修改的部分清单** | 📋 新设计 |
| **AssetArchitecture** | 资产体系架构设计思路、与几何系统子类型的关系、迁移步骤 | 📋 新设计 |
| **AssetFormatStrategy** | 资产文件格式策略 | 📋 新设计 |
| **AssetLoaderImprovement** | 资产加载器改进（Godot ResourceFormatLoader 注册表模式） | 📋 设计定案 |
| **CharacterAsset** | **角色复合资产（`.character`）：骨架 `.bone` + 网格 + 材质槽 + 动画剪辑 `.anim` 打包，可跨场景复用** | 📋 新设计 |
| **SkeletalMeshAssetPipeline** | 骨骼网格资产管线 | 📋 新设计 |
| **AssetPreviewSystem** | 离屏渲染预览系统（文件图标 / 资产缩略图 / 实时编辑预览） | 📋 新设计 |
| **ResourceManager** | 资源管理器架构、AssetManager 设计 | ✅ 活跃 |

> 相关模块：**BackgroundExecutor**（TaskGraph 后台执行器）、**AssetLoader**（文件读取）、**AssetDataManager**（CPU 数据中转）

### 🌍 scene/ — 场景与实体

| 文档 | 内容 | 状态 |
|------|------|------|
| **World** | **ECS 绝对源头：单一 World + 逻辑分区（Editor 端），SceneManager 降级为场景序列化器** | 📋 新设计 |
| **SceneManager** | **场景管理器架构：核心 SceneManager 设计（场景序列化器 + 环境状态容器）、Game/Editor 双端特化、子场景模块体系、场景生命周期、加载器体系** | 📋 新设计 |
| **SceneFileAndLoading** | 场景文件格式 + AssetManager 加载管线 + 场景构造 | 📋 新设计 |
| **SceneStateMachine** | **场景状态机与实体生命周期：场景=扁平纯容器、独立全局状态机文件、输入上下文栈、角色跨场景持久实体层** | 📋 新设计 |
| **SceneSnapshot** | 场景快照 | 📋 新设计 |
| **RelationshipModel** | **实体关系模型：扁平 JSON + ID 引用，关系类型（parent/socket/group/follow），引擎 CORE 只存不处理** | 📋 新设计 |
| **PrefabAndGenerator** | Prefab 与生成器 | 📋 新设计 |
| **EntityTemplates** | 实体模板（Outliner 创建菜单，JSON 驱动） | 📋 新设计 |

### 🛠️ editor/ — 编辑器

| 文档 | 内容 | 状态 |
|------|------|------|
| **Editor** | 编辑器/发布双模式架构 | ✅ 活跃 |
| **EditorPanelSystem** | **编辑器 Panel 体系（IEditorPanel 接口、EditorLayout 职责、Panel Draw 规范）**；**2026-12-02 实施「渲染设置」面板**（`RenderSettingsPanel`：曝光/色调映射、自动曝光、Bloom、TAA、SSR 参数可视化，改完即时生效；Dock `Right`，语言 key `render_settings`/`rs_*`）。**2026-12-03 改名改造**：`RenderSettingsPanel` → **`EnvironmentPanel`**（文件/类/窗口名 `Environment###Environment`/语言包 key `environment`/`DockWindowId::Environment`）；曝光/自动曝光/泛光改存**场景级** `sceneEnvironment.hdr`，TAA/SSR 改为**引擎全局只读**（不随场景保存） | ✅ 活跃 |
| **EnvironmentPanel** | **环境属性卡（2026-12-03）**：参考 UE `World Settings`+`PostProcessVolume` / Unity `Lighting`+`Volume` 做**参数归属划分**——环境光/天空/雾/天气/曝光/泛光进**场景文件**，TAA/SSR/质量档留 `renderer.json`（**引擎全局**）。含 `HdrDesc`/`AutoExposureDesc`/`BloomDesc` 结构与**四端一致性**清单（Desc + 容错序列化 + SceneConstructor 应用 + EditorSceneManager 导出）。**2026-12-03 补全**：面板新增 **光照与大气**（环境光 → `LightManager::SetAmbientLight`，置脏、由场景数据同步点上传）、**雾**（`FogManager::Params` 逐项编辑，含第二层高度雾/贴地雾）、**天气**（雨参数/地表湿度/闪电）；三者即时生效并随场景保存。**单向数据流（2026-12-03 修复）**：环境光此前被每帧从场景描述回灌导致面板改动立即被覆盖；现在 `LightManager` 自持 `m_ambientLight` 作为**运行期唯一来源**（`ResetLightData` 的 memset 后回填），加载时由 `SceneConstructor` 注入一次、运行中不回灌、导出以 `GetAmbientLight()` 写回 `sceneEnvironment.ambient` | ✅ 已实施 |
| **ComponentEditorSystem** | 组件属性卡编辑系统（ECS 组件驱动注册制） | ✅ 活跃 |
| **ViewportToolbar** | 视口工具栏 | ✅ 活跃 |
| **WireframeDebugDraw** | **引擎级调试线框渲染（WireframeManager，Game/Editor 共用，管理器模式 + GS 展开 + 深度）** | ✅ 活跃 |
| **IconResourceManager** | ❌ 已合并到 **AssetPreviewSystem**（见 `Docs/architecture/assets/AssetPreviewSystem.md`） | ❌ 废弃 |

### 🎬 animation/ — 动画

| 文档 | 内容 | 状态 |
|------|------|------|
| **SkinnedAnimation** | 蒙皮骨骼动画系统（AnimationAdvancer + AnimationStateMachine） | ✅ 活跃 |
| **AnimationAsset** | 动画资产格式规范（`.anim`，格式规范见 AssetTool 注释引用） | 📋 新设计 |
| **AnimationViewport** | 动画视口（预览/调帧） | 📋 新设计 |

---

## 🐛 Bug 修复记录 (`bugs/`)

| 文档 | 内容 |
|------|------|
| **BUGS** | 已知问题汇总 |
| **BugFix_DescriptorSlotAllocator_DoubleAlloc** | 描述符槽双分配修复 |
| **BugFix_LightingPass_RootSigSampler** | 光照 Pass 根签名采样器修复 |
| **BugFix_ReflectionProbe_ResizeTDR** | 反射探针 Resize TDR 修复 |
| **BugFix_RenderDoc_UnboundedTable_CaptureFail** | 无界表 RenderDoc 捕获失败修复 |
| **BugFix_SSAO_AmbientResourceStateMismatch** | SSAO 资源状态不匹配修复 |
| **BugFix_CityRender_UVWindingTintClamp** | City 渲染视觉异常四连修复（UV 镜像/绕序/baseColor 黑 tint/平铺 clamp） |
| **BugFix_TextureSRV_HeapTag_CrossHeap** | 纹理 SRV 跨堆错配（Default vs EditorViewport）导致 gTextureMaps 越界修复 |
| **BugFix_HZB_NDC_UV_YFlip** | **HZB 遮挡剔除 NDC→UV Y 轴翻转缺失（2026-08-13）：上半/下半恒定被剔 + 远处散落块——D3D NDC Y 向上 vs 纹理 V 向下未翻转；修复后 HZB 剔除绝对稳定（含同批：相机背后角点守卫 + 空数据/极端值防御）** |
| **terrain_debug** | 地形调试记录 + CBV 256 对齐说明 |
| **BugFix_Editor_StaticDirtyState_And_OutlinerIssues** | 编辑器问题清单（静态实体编辑无视觉变化 worldDirty 修复 + Outliner 虚拟列表 + 未解决的首次 Tab 大纲异常） |
| **BugFix_Refactor_CullingRegression_20261102** | **剔除系统重构后重大回归六连（2026-11-02）：视锥体生命周期悬垂指针（闪烁根因）/ 阶段一分发线程组数用 segmentCount（只跑 64 线程，大场景 99% 实例未剔除）/ CullData 跨界限布局 HLSL 数组填充错位 / 视锥平面按行提取退化 / 偏移双通道 / HZB 遮挡剔除断电（hzbIndex 恒 0xFFFFFFFF + SRV 非数组视图与 CS Texture2DArray 不匹配）** |
| **ShadowDirectDiag_20261202** | **阴影直绘诊断模式（2026-12-02）**：用于把"阴影异常"归因到**GPU 剔除链路**还是**阴影图本身**——`EditorShadowDirectDiagSystem`（`RenderPhase::PrePass`）绕过三阶段剔除与 `gShadowAppend` 间接索引，用 `DirShadowVS` + 自建实例缓冲逐物体 `DrawInstanced` 直绘最多 16 个对象到同一张阴影图；共用同一 LightViewProj/PSO 状态/清除值，只改变"画哪些实例"。判读：直绘正常→剔除问题；直绘也异常→阴影图问题（矩阵/深度/PSO/采样）。开关 `kShadowDirectDiagEnabled` | 🧪 诊断工具 |
| **BugFix_PSOFactory_FormatMapping_20261202** | **格式名映射缺失导致 G-buffer 第 6 靶 UNKNOWN（2026-12-02）：`ParseFormat` 缺 `R16G16_FLOAT` → 速度缓冲槽格式变 `DXGI_FORMAT_UNKNOWN`，GPU Validation 报 "slot 5 does not match (pipeline state = UNKNOWN)" 但 `numRenderTargets` 实为 6（易误读为少一靶）。修复：补 7 个格式映射 + 未知格式名显式告警 + 示例 JSON 对齐 6 靶；同批附带：地形槽位改 `SV_Target5`/6 靶、四处 G-buffer 屏障改 `kGBufferCount`、靶数不变量检查、`RendererManager` 加载诊断。附《G-buffer 新增槽位六处联动清单》** | **水面全灰 + SSR 图斑马纹 + 反射拉伸（2026-11-30）三症状五根因：①跨着色器光照判别两套约定并存（`ComputePBR` 用 `FalloffEnd>0` 猜类型，方向光携带 falloff→进点光分支→距离衰减归零；Terrain 因 `pos=(0,0,0)` 走 NaN 分支）→ 光源计算大一统（单一 `ComputeLightContribution` 按 `Type` 分派，`FalloffStart/End` 只服务点/聚光衰减，方向光侧 C++ 归一置 0）②SSR 在水面像素用的是水下地面数据（水面单 RTV + `DepthWriteMask=ZERO` + SSR 在 Transparent 之前）③命中判定用 NDC 步进增量当容差 → 掠射角逐像素翻转（斑马纹）→ 改线性视空间深度 + 距离缩放厚度 ④命中校验失败即放弃整条射线 + 固定 8px/64 步（512px 覆盖）→ 符号翻转即候选 + 失败继续步进 + 世界行程/几何增长步长 ⑤采样 uv 与深度射线点不同源（透视非仿射）→ 每步投影射线点。附：调试直出 ×2 提亮被 UNORM RTV 截断造成"灰变纯白"的观测陷阱** |

---

## 📝 开发笔记 (`notes/`)

| 文档 | 内容 |
|------|------|
| **configSystem** | 配置系统完整架构（格式、加载器、热重载现状） |
| **MemoryAllocStrategy** | 内存分配策略 |
| **TexGeoMat** | 纹理·几何·材质关系 |
| **texArray** | 纹理数组 vs 材质数组 |
| **instanceData** | 实例数据处理 |
| **asyncResource** | 异步资源加载 |
| **performance** | 性能优化记录 |
| **picking** | 拾取系统 |
| **book** | 参考书目 |
| **P2P** | P2P 网络同步 |
| **TTimerManager** | 计时器管理器 |

---

## ✨ 特效笔记 (`effects/`)

| 文档 | 内容 |
|------|------|
| **WaterRenderingTechniques** | **大型引擎水渲染技术调研：UE WaterZone/WaterInfoTexture/Gerstner、Unity HDRP Water Mask 纹理/多频带模拟、岸线深度渐隐、区域差异化、落地路径（P1-P4）** |
| **ScreenSpaceDistortion** | 小纹理平铺扰动特效（屏幕空间扭曲核心技术） |

---

## 📋 待办清单 (`todos/`)

| 文档 | 内容 |
|------|------|
| **remaining_issues** | 全局待办清单（当前所有活跃 TODO 集中于此，含 ANI 解析器；**§四 GPU Driven 分层剔除：阶段 0~L2b 已落地（✅ 2026-08-06~07，含 L2c readback 验证链路），阶段 5 完整间接绘制 ⏸️ 延后 GS 阶段、L3 遮挡 🔭 远期**；**§4.2 InstanceCulling RingBuffer 内存增长 + GPU TDR：✅ fmt/句柄池/扩容多段修复已落地，⚠️ 问题仍存待查**——快照见 `snapshots/GPUDriven_Snapshot_20260806.md`、`snapshots/InstanceCulling_MemoryGrowth_TDR_Snapshot_20260808.md`；**2026-08-11 追加：块展开缓存终版落地 + 单帧步进调试功能**——快照见 `snapshots/BlockECS_FrameStep_Snapshot_20260811.md`；**2026-08-17 追加：bindless 合并（几何-PSO 桶完整化）——桶键 {geometry,shaderType} + mergedArgs + 方案 D（每桶固定段区）已实施，⚠️ 主视口仍异常 + 阴影暂缓，后续需重新规划**——快照见 `snapshots/BindlessMerge_Snapshot_20260817.md`；**2026-08-27 追加：waterBlocks[] 已废弃（旧二进制 .scene 格式极落后、不考虑兼容性）+ 水实体按 JSON 标准实体模式落地；Editor 端 waterBlocks 遗留循环非标准行为已清理（N11 ✅，含 JSON 解析/序列化删除），二进制格式退役无限延期（N12 ⏸）**） |
| **BlockExpandCache_Replan** | 块展开缓存重新规划（✅ **2026-12-01 查证关闭**：2026-08-11 终版已实施——块 = ECS 组件 + 展开缓存归渲染管线侧（`RenderSlotCache::m_blockExpanded`，`RenderSlotCache.cpp:24-84` 仍在正常工作）+ 不预展开 + 查询 O(命中格)；文档§二"失效现象"已不存在、全仓无残留告警；帧率以 2026-08-27 复测 **City 60 / City4 50 FPS** 为准，大场景帧率不再是问题）。**实现细节（2026-12-01 复核）：Rebuild 由 `MarkDirty()` 驱动（CRUD/网格变更/场景切换，非每帧）、粒度是整体重建非增量、成员资格无"仅静态"过滤（Phase C 用 `view<TransformComponent>` 分组，动态实体同样是块成员；StaticComponent 只用于判断是否复用 cachedWorld）** | ✅ 已实施 |
| **ViewportAggregator_Replan** | 视口聚合器 / FrameViews 重新规划（📋 待办，2026-11-01 讨论定案）：预测相机 = **主相机的衍生视图**（不再放 `GameContext`，改为纯函数即时取用）；目标形态 `Camera` → `FrameViews`（Main / Cull / Prev / Light）+ 聚合器统一分配 `viewBit`/`hzbIndex`；必须分清"剔除延迟补偿"（CullView 保守外扩）与"历史重投影"（PrevView），预测值**只进剔除不进渲染**。**已知缺口**：①FOV/角点外扩随重构丢失 ②旋转零补偿（只补位移） ③预测因子未配置化（已收敛为 `kDefaultPredictionFactor=2.0`）。短期四步已于 2026-11-01 落地（改名 `GetPredictedCamera`、消费方即时取用、`SetFrustum` 包装方法化、主视锥 key=0 注册恢复、删除 `EditorCullingCameraUpdate` 系统） |
| **SSR_Roadmap_20261130** | **SSR 三阶段路线（2026-11-30 建立，2026-12-01 对齐）：阶段 A 全屏 SSR——✅ 已完成 mip 链 + 粗糙度选层 + 联合双边上采样 + 屏幕外补偿（`(1−A)` 混环境 Cubemap）+ 全屏合成重开 + 合成权重改 Fresnel 驱动（移除非金属固定折扣）；**剩余 A6 = 时域抗闪烁**（噪点最终收口）。阶段 B HZB 扩展——射线链 `Nearest=max` 已接入 + 分层 DDA 空域跳过已实现；多视口 slice 扩展待做；严格多级下探与 R16 为可选项。阶段 C 水面特殊处理——SSR 拿不到水面法线/深度，三方案：解析平面水面 / 水面写深度薄片 / 平面反射相机；**水面 SSR 现已 `#if 0` 停用** |
| **SSR_Todo** | SSR 待办与实施记录（2026-12-01 对齐）：已实现——分层 DDA 遍历、反射图 mip 链、粗糙度选层、双边上采样、屏幕外补偿、HZB 射线链、**全屏合成已开启**（`kSsrCompositeEnabled = true`，无"颠倒/变灰"）、合成权重 Fresnel 驱动；**水面 SSR 已 `#if 0` 停用**（待阶段 C 重做）。剩余优化项：P2 接触阴影 / P4 时域抗闪烁 |
| **CodeCleanup_20261202** | **代码残留清理记录（2026-12-02）**：按注释标记（`保留作参考`/`稳定后移除`/`旧系统`/`迁移：`/`已废弃`）普查后——**批次 A 删除死代码 4 处**（注释掉的 `m_viewportInput` 关闭块 ×2、注释掉的成员声明、AO 下悬空的"法线绘制 PSO"分区注释）；**批次 B 订正 10 处注释**（7 处 OctreeSystem"保留作参考"过期承诺 + `EntityDesc::children` 与 `WaterComponent::waveParamIndex` 两处与事实不符的"已废弃" + `SwitchScene` 空路径分支措辞）。**明确保留**：`deprecated`(13 文件)/`legacy`(16)/`临时\|暂不`(25) 多为有意保留，需逐条评审；二进制 `.scene`/`waterBlocks` 按既定定案单独立项。附后续方向：孤儿文件扫描、符号级引用计数、二进制路径退役 | ✅ 本轮完成 |
| **todo6** | 历史待办（遗留条目） |
| **todo-10** | 渲染构建器并行化与多缓冲 |
| **archived/water_entity_analysis** | 水实体重构阶段 1-2 分析清单（2026-08-04，✅ 已投入/归档）：水实体现行主路径 = **JSON 标准实体模式**（`procedural://` URI + `water` 组件，Engine SceneConstructor 标准构建流，非 MeshDesc.procedural 字段方案）；**`waterBlocks[]` 已废弃**（2026-08-27 定案：旧二进制 .scene 格式极其落后、不考虑使用、不考虑兼容性），Editor 端 waterBlocks 消费循环 = 不走标准构建流的非标准遗留路径、清理候选（remaining_issues N11）；schema 缺口（water 组件/waterBlocks/cullDistance 定义）未补 |

---

## 使用原则

1. **新增文档前，先扫索引**——确认要设计的模块是否已在 Snapshot System、ResourceManager 等现有设计中存在
2. **跨文档引用**——在文档头部注明相关内容定位，如 `参见 Docs/architecture/core/SnapshotSystem.md L1`
3. **状态标记**——`✅ 活跃` / `📋 计划` / `❌ 废弃`
