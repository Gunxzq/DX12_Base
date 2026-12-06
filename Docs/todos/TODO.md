# 待办总表（唯一活跃待办清单）

> **建档（2026-12-05 文档整理）**：`Docs/todos/` 下原有 10 份互相重叠的待办，现**收敛为这一份**。
> 原文件全部归档到 `todos/archived/`（不删除，顶部各有"已并入本文件"注记），历史与判据仍可回溯。
> 状态口径：`[ ]` 未做 / `[x]` 已完成 / `[~]` 部分完成 / `[!]` 待决策（需要用户拍板）。
> 项目规则：整理不删内容；被推翻的方向记入 `Docs/bugs/`，功能方向留在 `Docs/architecture/`。

---

## P0 — 正确性与稳定性（不解决则后续工作建立在错误基线上）

| # | 事项 | 说明 | 成本 |
|:--|:--|:--|:--|
| P0-1 | [!] 整批改动编译 + City / City4 冒烟 | 2026-12-05 已可运行（用户确认）。仍需一次确定性基线：新效果默认全开，低端机需确认观感/开销 | 一次编译 + 运行 |
| P0-2 | [!] `CullData.flags` 位域回归确认 | 语义由"非 0 即真"改为按 bit0 判（投射）；确认阴影正常、地形/map 块不被误剔、水面正常 | 半小时 |
| P0-3 | [!] 雾截断与实体 `cullDistance` 对齐 | City 实体 cullDistance 多为 50~150，而 `fog.maxViewDistance=260` → 雾截断几乎不触发；需明确策略（调小 maxView 或抬高 cullDistance） | 参数决策 |
| P0-4 | [~] **编辑器场景预览打通（2026-12-06 实测 → 当轮已修，待编译验证）** | 装配层本来就正常（`entities=8 geoMap=3 matMap=11` + 3 灯 + 11 材质 + `[ApplyTabState] entities=8, lights=3`）。断点在装配之后，两处**已修**：①**激活判据收窄**为"当前无活跃会话 → 自动激活"（`DocumentOpenService::OpenImmediate`，已有活跃会话不抢视图）+ `SceneEditor::SyncActiveSessionFromHost`（宿主激活同步场景侧记账，否则 `ActiveSceneIndex()` 恒无效）；②**环境交付闭环**：`ConstructIdentity.h` 共享 `MakeEnvironmentKey` + 编排器 Step 4b 入库 `WorldEnvironmentData` + `SceneEditor::OnConstructEvent` 写进归属会话 `environment`（此前 `MakeEnvironmentKey` 零调用点 → 环境算完即丢 → `skybox=false`/1208 条告警）。**第三条已撤回**：`[SpatialHashGrid] Build: entities=1` 是设计正确（块实体入格 + 成员靠展开），不是缺口。详见 `Docs/architecture/editor/documents/EditorDocumentModel.md §7.4` | 一次编译 + 运行验证 |
| P0-5 | [~] **场景首屏无内容/闪烁：诊断已做、根因未定（2026-12-06 阶段暂停，等新任务）** | **"最后一跳"已证伪**：加了 `[CacheDiag]` 一次性诊断后实测 `slotEntities=5 blockExpanded=1 culled=1 bucketEntries=26` —— 槽位表 5 实体、块展开 1 条、桶 26 条，**块成员 → 桶这条链是通的**；`[ShadowFogCull] casters=0` / `[Shadow] cmdCount=0` 属该帧无阴影批次的下游表现，不再作为断点依据。此前两项修复均已实测生效：①"装配后桶缓存置脏"（`SceneEditor::OnSceneConstructReady`）②预热 ①②（`Prepare` + `WorldController::SetWorld` 重置，日志 `[HzbManager] 内容重置为退化值: chains=3`）。**但用户实测画面问题（闪烁 / 可见性）仍然存在** → 说明预热与桶链路都不是（唯一）根因。已按用户 2026-12-06 指示**暂停本项推进**，不再叠改动；下一步方向（未验证，仅记录）：TAA 抖动相位/历史、自动曝光收敛、视口 RT 尺寸与 UI 刷新时序、呈现路径（Present/ImGui 合成）本身 | 等用户新任务 |

## P1 — 性能（前置：先有测量）

- [ ] **P1-0 建立帧时测量**（主循环帧时 + 关键系统 CPU 时间 + 可选 GPU 时间戳）—— 现状：代码里既没有 `[LoopHealth]` 也没有 GPU 时间戳查询，无数据不能定优化打点
- [ ] P1-1 TaskFlow 调度固定开销（方案 A 图缓存 / B 单图+precede / C 自管线程池，均未实施；方案 A 最小）
- [ ] P1-2 Builder 统一用 `entry` 缓存指针（`ShadowRenderItemBuilder` 已是范式）
- [ ] P1-3 雨/水滴 overdraw（12288 雨丝 + 28 水滴；半分辨率雨可作降级档）
- [ ] P1-4 光照 PS 新增 ALU 成本（湿润/积水/涟漪/贴地雾 → 低端档关噪声开关）
- [ ] P1-5 逐段 × 逐视口的全量评估浪费（可加 `CullData.segmentViewMask` 或按段 dispatch）

## P2 — 整合与架构债（不修会持续变贵）

- [ ] **P2-2 材质 Flag 体系（方案 A）**：`mat.a` 拆 6bit probe + 2bit flags → 湿地面/水洼/金属从"法线猜"升级为精确标记
- [ ] **P2-3 SSR 水面倒影（阶段 C）**：水面按自身法线/深度重算，三方案待决策（见"专项 · SSR"）
- [ ] **P2-5 点光/聚光阴影接入"段 + GPU 剔除"**：目前只有方向光走独立段机制
- [ ] 清理残留：孤儿文件扫描（Engine 下未进 CMake 的 cpp）、`deprecated` 符号引用计数归零后成对删除
- [x] 二进制 `.scene` 路径退役（2026-12-06 **已完成**）：`SceneLoader::LoadFromFileBinary` + `DxSceneFormat.h` 已删除，编辑器解析改走 JSON；`waterBlocks` 字段**保留**（`SceneConstructData` 属 C3 保留项、二进制专属，不参与 JSON 互转）
- [x] **P2-6 资产定义补全**（已完成）：`Engine/Asset/Definitions` 现有 `CharacterDescription.h` / `EnvironmentDescs.h` / `Metadata.h` / `SerializationTypes.h` + `Scene/` `Material/` `Mesh/` `Texture/`；动画剪辑类型在 `Resource/Skeleton/SkeletonData.h`（`AnimationClip`）。JSON 资产仍按 `Schemas/` 的约定校验
- [ ] **P2-7 ECS 架构债**：`Registry::AllEntities()` 实现为 `view<entt::type_list<>>`（空类型列表＝恒空 view，`aliveCount` 恒 0），需改为 enTT 正确 API（`view<entt::entity>` / `storage<entt::entity>`），公共 API 语义错误是隐患。（原 ②`SceneTagComponent` 条目已删除：该组件 2026-12-05 已退役，会话隔离改由"每会话一个 World"承担）
- [x] **P2-8 场景切换的非 ECS 驱动状态**（2026-12-06 **已完成**）：环境统一为会话数据 `EditorSession.environment`（`WorldEnvironmentData`）+ 控制器单例 `SetWorld(world, environment)`；切 Tab = 数据驱动注入，重置走 `ResetEnvironmentToDefaults()`，不再靠 `ApplyTabState` 逐个 `Clear`+`Apply`

## P3 — 功能储备（按需求取用，不做也不影响稳定性）

动态天空 FBM 乌云 · 天气联动色调 · 平面反射（镜像相机 + 低分辨率 RT） · 景深 · T0 屏幕雨幕（雨的低端降级）·
T2/T3 粒子系统（`.particle` + CS 模拟） · Froxel 体积雾（已定案暂缓，`CreateTexture3D` 已备） ·
ViewportAggregator（设计储备，见"专项"） · AdaptiveFarPlane 第二层（定案不推进）

- [ ] 头文件依赖分析小工具：CMake custom target + 脚本分析 `.d` 文件，输出头文件热度 Top 20，指导 PCH 与前向声明优化
- [ ] 动画管线（**口径已更新 2026-12-06**）：`AnimLoader` / `CharacterLoader` 已改为"资产层解析值"并接入角色链路（`LoadSkeletonFile` / `LoadAnimationFile` → `RegisterSkeleton` / `RegisterClip`），`AnimationManager` 只存值；**原"无限延期"作废**。剩余：`AnimationViewportPanel`（当前代码中已不存在，需重新规划）与蒙皮渲染统一（见 `../snapshots/AnimationSystem_Snapshot_20260801.md` §三）

> 具体功能设计不写在这里 —— 一律放 `Docs/architecture/` 对应主题文档（本表只留"要做/不做"的指针）。

---

## 专项 1 · SSR（来源：`archived/SSR_Todo.md`、`archived/SSR_Roadmap_20261130.md`）

- [x] 全屏 SSR 合成（`kSsrCompositeEnabled = true`）、分层 DDA、mip 链、粗糙度选层、双边滤波上采样、屏幕外 Cubemap 补偿
- [!] **水面倒影（阶段 C）**：三方案待决策
  - C1 解析平面水面（水面高度平面 + 解析法线反算世界位置，需知道"该像素是水"）—— 建议先评估
  - C2 水面写深度薄片（SSR 之前渲染一遍水面深度；打乱 Transparent 时序）
  - C3 平面反射相机 + 反射贴图（质量最高、每帧多一次场景渲染）
- [ ] 接触阴影（HZB 本帧第二消费者，`Nearest=max` 语义可直接复用）
- [ ] SSR 时域抗闪烁（需先有 TAA；空间域已就位，顺序不能颠倒）
- [!] 阶段 B 可选项：B2 多视口 HZB 扩展（每视口 `hzbIndex/hzbMipCount` + 链按 slice 扩容）、B3 严格多级下探、B4 R16_FLOAT 链

## 专项 2 · 阴影（来源：`archived/ShadowFlicker_Resource_Todo.md`、`archived/ShadowCameraFollow_Replan.md`）

- [x] 阴影频闪：**已关闭**（根因＝`Shadow.hlsl` 裸全局 `register(bN)` 被编进 `$Globals`→b0，见 `.atomcode.md` 规则 32）
- [ ] **相机数据移动前无效**（场景加载后静止即应有候选集）—— 频闪专项重开的**前提**
- [ ] `GridManager::UpdateAndUpload@158` Unmap 崩溃（已排除越界与悬垂；待资源生命周期专项或单帧步进定位）
- [ ] 每帧 Map 覆盖缓冲盘点：`bucketArgsUp`（SetBucketDrawArgs）、`shadowFrustumsUp` —— 与 CullData/bucketOffsetsUp 同类跨帧竞争风险
- [ ] 方向光阴影跟随相机 **4 项验收**（代码已落地：`SetShadowFollowCamera`/`m_shadowDistance=60`/`[ShadowFit]` 日志）：相机平移跟随 / 相机转动盒方向不变 / texel 对齐无抖动 / 盒边缘边界淡出无硬切

## 专项 3 · 公告牌（来源：`archived/BillboardManager_Replan.md`，**已按 2026-12-03 新方向重判**）

> 位置纹理 / 矩阵存纹理路线 ❌ 已判反模式（带宽放大、走不了实例缓冲、难调试），相关条目作废。
> 现行方向：`ShaderType::Billboard` 材质路由 + `BillboardComponent` + 单槽 `RenderSlot` + **VS 展开** + **实例缓冲**。

- [ ] 复合资产加载**重写**：保留"复合资产 + 组级参数（宽/高、mode、castShadow、instanceCount）"，**去掉 `positionTexture[4]`**，数据形态改实例缓冲
- [ ] 可见性剔除**重写**：思路沿用（CS 视锥判定 → `AppendBuffer` 存活 ID → 间接绘制 `DrawInstanced(0, 存活数)`），载体改为**实例缓冲 + 紧凑实例缓冲**
- [ ] `sceneEnvironment.billboardGroups` 字段按实例缓冲形态重新定义（内嵌位置仍合理）
- [ ] 编辑器：大纲改"组件/实例数据视图"（不再反序列化纹理）；选中 → 临时实体化 + 属性卡，回写组件/实例数据；按 `IEditorPanel` + Dock + 语言包接入（面板体系已定案，此条沿用）
- [~] City 树资产化：已按组件标签迁移（过渡形态）；"移出实体系统"仍未完成；`castsShadow=false` 已满足

## 专项 4 · 视口聚合器（来源：`archived/ViewportAggregator_Replan.md`，设计储备⚠️未实施）

- [x] 短期四步（纯函数即时取预测相机 + 主视锥正常注册）
- [ ] 中期六步：新增 `FrameViews`（Editor/Game 共用）→ 帧开头生成一次视图集合 → `CullView` 按三策略构造（位移/角度/远平面）→ `viewBit`/`hzbIndex`/`hzbMipCount` 分配收进聚合器 → 剔除层/构建器/拾取/后处理各取对应 View → 预测参数进 `renderer.json`
- [!] 接口草案未定稿（`FrameViews{main,cull,prev}` + `ViewportAggregator::BeginFrame/GetFrameViews/PushToSpatialIndex`）
- 已知缺口：无角度外扩 → 快速转头会漏剔

---

## 已关闭（保留为历史，不再派工）

| 项 | 结论 | 原文 |
|:--|:--|:--|
| 块展开缓存重规划 | ✅ 已实施完成 | `archived/BlockExpandCache_Replan.md` |
| 多视口输出分段（S7 Step 2） | ✅ 已实施（每视口独立资源） | `archived/MultiViewSegmentation_Plan_20261202.md` |
| 阴影频闪 | ✅ 根因＝着色器裸全局 register | `archived/ShadowFlicker_Resource_Todo.md`、`../bugs/` |
| 方向光阴影跟随相机（方案） | ✅ 已实施，仅剩验收 | `archived/ShadowCameraFollow_Replan.md` |
| 代码残留清理 批次 A/B | ✅ 已完成（4 处死代码 + 10 处注释订正） | `archived/CodeCleanup_20261202.md` |
| 天气参数统一入口 / 文档 checkbox 陈旧 | ✅ 2026-12-03 已完成 | `archived/Priority_20261203.md` |
| 公告牌「位置纹理」路线 | ❌ 作废（反模式），现行=实例缓冲 | `archived/BillboardManager_Replan.md` |
| 二进制 `.scene` 加载器 | ✅ 2026-12-06 删除（`LoadFromFileBinary` + `DxSceneFormat.h`），场景加载唯一入口 = JSON | 本文件 P2 原条目 |
| 骨架/剪辑旧加载入口 | ✅ 2026-12-06 删除（`SkeletonManager::LoadFromJSON` / `LoadFromM3d`、`AnimationManager::LoadFromJSON`）；改为资产层 `LoadSkeletonFile` / `LoadAnimationFile` + `Register*` | 本文件 P3 动画管线条目 |
| `SceneTagComponent` | ✅ 2026-12-05 退役（会话隔离改由"每会话一个 World"承担），相关 TODO 条目 2026-12-06 删除 | 本文件 P2-7 原 ② |
