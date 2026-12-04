> **状态（2026-12-05 文档整理）：位置纹理路线已作废（反模式），按新方向重判后的待办并入 [`TODO.md`](../TODO.md) 的「专项 3 · 公告牌」；本文件归档保留为历史（含作废判定依据）。**

# BillboardManager Replan（公告牌管理器后续待办）

> 2026-08-15 会话定案：公告牌复合资产序列化已落地（Schema + 复合资产 JSON + 位置纹理 DDS），
> 后续按以下待办推进。关联快照：`../snapshots/BillboardAsset_Snapshot_20260815.md`。

> **状态（2026-12-01）：P0+P1 已落地；下方列表需按新方向重读。**
>
> **状态（2026-12-03，用户定案）：⚠️ 本文档的「位置纹理 / 矩阵存纹理」路线已判为失败方向，作废。**
> 具体：L62-63、L68-70、L76-77、L84-86 描述的"4 张行纹理存 4×4 矩阵 + GS/VS 采样重组矩阵"
> 属**反模式**——把实例矩阵这类高频、带宽敏感的数据放进纹理、再在着色器里解码，带来
> 带宽放大、无法走实例缓冲的硬件路径、调试困难三宗代价。正确方向（对齐 2026-08-26 定案）：
> 数据纹理只承载**灰度图/高度图**这类由 CPU 或离线工具消费的数据，产出**标准几何/实例缓冲**；
> 实例矩阵就该走 StructuredBuffer / 实例缓冲。现行实现已走「组件标签 + JSON（`components.billboard`）
> + 薄实例数据」路线，本文档保留为历史记录，**后续如重启公告牌资产化，须按新方向重新规划**。
> - 已完成：`ShaderType::Billboard` 材质路由 + `SceneConstructor` 构建路径（BillboardComponent +
>   RenderSlotComponent 单槽）+ Builder 桶模式 + `EditorBuildBillboard` / `EditorBillboardRenderSystem`
>   接线 + 着色器 **VS 展开替换 GS**（详见 `BillboardSystemArchitecture.md` 顶部状态）。
> - **下方 P1「位置纹理引擎加载支持」与 P2 里的 4 行位置纹理 / 紧凑目标方案全部作废**：2026-08-26 已判定
>   "数据纹理 → 着色器解码"是错误方向；现行数据形态是**实例缓冲**
>   （`StructuredBuffer<BillboardInstanceData>`，t12 space1），与 `Billboard.hlsl` 一致。相关条目保留为历史。
> - 仍有效：P2 的「可见性剔除」思路可继续（改为**实例缓冲 + CS + 间接绘制**，不是位置纹理）、
>   P2 编辑器环境视口、P3 City 树迁移。
>
> **2026-12-01 补充：City 树已按「组件标签」方式迁移（A 阶段过渡形态）**
> - 方案：**不在 SceneConstructor 里按 geometry 名硬编码识别**（组件系统应只认组件）；改为场景数据里给树实体
>   加 `components.billboard = { mode: "xcross", material: "mat_5754a57993d4" }` 并清空 `mesh.materials`
>   （mesh 保留只为包围盒/回退；有材质会被 PBR 槽抢占、公告牌不生效）。
> - 尺寸：`billboard.width/height` 留空（=0）→ 运行时按 `MeshComponent.localBounds × |scale|` 推导。
> - 距离：`billboard.minDistance/maxDistance` 由数据给；树按原网格路径语义保真
>   （`transform.cullDistance = 50`（3767 个全部）× maxScale → `maxDistance ≈ 50`），
>   否则默认 500 会凭空多画远处树。
> - schema 已同步：`mode` 增加 `xcross`；`texture` 不再必填（纹理由材质提供）；`width/height` 默认 0=推导；
>   新增 `minDistance/maxDistance`；放开 `mesh` + `billboard` 共存但要求 `mesh.materials` 为空；
>   公告牌不再强制 `transparent` 标签。
> - 数据产物：`Content/City/Scenes/City.scene.billboard.json`（3767 树实体转换、差异仅限树实体、
>   非树实体 0 误伤、JSON 自校验通过）；需人工确认后替换 `City.scene.json`（源文件未被脚本改动）。
> - 这仍是**过渡**：树依然是 ECS 实体（3767），只是绘制改为公告牌；"移出实体系统"仍属 P3 资产化。
>
> **2026-12-01 二次修正（实测视觉三问题，详见架构文档同名小节）**
> 1. **深度**：PSO `DepthFunc` 由默认 LESS 改为 Reversed-Z 的 **GREATER**（`Depth::kDepthFunc`），
>    `DepthWriteMask` ZERO → **ALL**；`RenderPhase::Billboard` 深度屏障改 `DEPTH_WRITE`（对称）。
>    原因：深度测试方向反了 → 遮挡关系全错。
> 2. **比例**：`tree5` 的 AABB 是 X=7.617 / Y=1.764（顶点确认是**横向树列**，约 10 棵并排），
>    单张 XCross 必然拉扁 → **`tree5`（2093 实体）回退网格渲染**；`tree/tree2` 改用 `.dxmesh` 头 AABB
>    的显式单片尺寸 `tree 1.671×1.770` / `tree2 1.309×2.288`。当前转换覆盖 **1674** 个实体。
>    `tree5` 的彻底方案 = 按片拆成多实例（P3 资产化一并做）。
> 3. **颜色（待决策）**：公告牌绕过延迟光照 → 缺 **SSAO 乘子** 与 **环境反射项**；opaque 路径不 alpha clip
>    而公告牌 `clip(a-0.1)`；树材质 `emissive=0.54` 灰（疑转换误判）让树泛灰、在浅蓝天空上像"混色"。
>    修法二选一：(a) 给公告牌 PS 补 SSAO(t16)+环境反射(t10)；(b) 公告牌改**写 G-buffer 五通道**，由 Lighting
>    统一着色（现代引擎做法，颜色天然一致 + 自动接入 SSAO/SSR/雾）。
>
> **2026-12-01 三次修正（"纹理色 × 光照" + 全部树公告牌化）**
> 1. **垂直对齐**：VS 改**底部对齐**（`offset.y = (1−uv.y)×height`），修掉"半棵树埋进地面"
>    （网格原点在树根，此前按中心展开）。
> 2. **光照结论**（UE Foliage 写 G-buffer 吃全光照 / Unity SpeedTree billboard 默认 Lit）：
>    树应被 ambient+方向光照射，但不需要 SSAO/反射 → 保留独立 lit PS 属合理简化。
>    **颜色主因是数据**：树材质 `emissive = 0.54` 灰（疑转换误判）已置 **0**。
> 3. **全部树公告牌化（按纹理识别，不按 geometry 名）**：凡使用 `mat_5754a57993d4`（baseColor=tree）即视为树，
>    覆盖 tree 1393 + tree2 281 + tree5 2093。
>    - `tree5` 是**横向树列**（120 顶点 = 5 棵×24，单张 XCross 会扁）→ 按棵**拆 5 个实体**，
>      位置按 quaternion×scale 叠加。**实体数 6854 → 15226**（+2093×4）；彻底解法属 P3 实例化。
>    - 校验：billboard **12139**、仍走网格的树 **0**；源文件未改（产物 `City.scene.billboard.json` 待替换）；
>      源文件自带 1 个重复 `persistentId`（`0000000000001be9`），非本次引入。

## 逐条状态（2026-12-03 对齐，避免继续按作废路线派工）

| 条目 | 判定 | 说明 |
|:--|:--|:--|
| P1 · 新开终端确认 node 可用 | 🗑 前提失效 | 位置纹理产线不再需要，该自检与本方向无关 |
| P1 · node 重写树序列化脚本（生成复合资产 + 4 张位置纹理 DDS） | ❌ 作废 | "矩阵存纹理 + 着色器解码"已判反模式（带宽放大/走不了实例缓冲/难调试） |
| P1 · 输出与 perl 版一致（`*_pos_row0~3.dds`） | ❌ 作废 | 产物形态不再存在 |
| P1 · DDS `RGBA32F` 读取支持 | ❌ 作废 | 数据纹理只承载灰度/高度图，由 CPU/离线工具消费 |
| P1 · 位置纹理采样接口（GS 采样 4 行重组矩阵） | ❌ 作废 | 矩阵走实例缓冲（`StructuredBuffer<BillboardInstanceData>`，t12 space1） |
| P1 · 数据纹理设置（禁压缩/过滤/mipmap） | ❌ 作废 | 无数据纹理依赖 |
| P2 · 复合资产加载（`billboardGroups` + `positionTexture[4]`） | 🔁 重写 | 保留"复合资产 + 组级参数（宽/高、mode、castShadow、instanceCount）"概念；**去掉 `positionTexture[4]`**，数据形态改实例缓冲 |
| P2 · 可见性剔除（Compaction） | 🔁 重写 | 思路有效：CS 视锥判定 → `AppendBuffer` 存活 ID → 间接绘制 `DrawInstanced(0, 存活数)`；**载体改为实例缓冲 + 紧凑实例缓冲**（原 4×`RWTexture2D<float4>` 目标作废） |
| P2 · GS XCross 采样衔接 | ❌ 作废 | 现行实现是 **VS 展开**（已替换 GS），且位置纹理路线作废 |
| P2 · `sceneEnvironment` 内嵌 `billboardGroups` | 🔁 待确认 | 内嵌位置仍合理；需按实例缓冲数据形态重新定义字段 |
| P2 · 大纲视口（纹理反序列化数据视图） | 🔁 重写 | 数据视图改为**组件/实例数据视图**，不再反序列化纹理 |
| P2 · 选中 → 属性卡（临时实体化，双向回写纹理） | 🔁 重写 | 临时实体化 + 复用属性卡仍可行；"回写纹理"改为回写组件/实例数据 |
| P2 · 按 `EditorPanelSystem` 模式接入 | ✅ 沿用 | 面板体系已定案（`IEditorPanel` + Dock + 语言包），此条无需改动 |
| P3 · City 树 → 公告牌复合资产（移出实体系统） | ⚠️ 部分完成 | 2026-12-01 已按**组件标签**迁移（A 阶段过渡形态，见下文"补充"）；"资产化 / 移出实体系统"仍未完成 |
| P3 · 树 `castsShadow=false` 保持 | ✅ 已满足 | 现行数据已设，无需动作 |
| （现行实现参考） | — | `ShaderType::Billboard` 材质路由 + `BillboardComponent` + 单槽 `RenderSlot` + **VS 展开** + 实例缓冲；详见 `../architecture/rendering/BillboardSystemArchitecture.md` |

## 待办列表

### P1：node 重写序列化脚本（新终端 PATH 可用）

- [ ] 新开终端（PATH 自然包含 node——D 盘）确认 `node --version` 可用
- [ ] 用 node 重写树序列化脚本（替代 perl 备用方案）：解析 City.scene.json → 筛选树（geometry=tree/tree2/tree5）→ 生成复合资产 JSON + 4 张位置纹理 DDS（行主序 float4x4 拆 4 行）→ **aspectRatio 直接存实际宽高 [width, height]**（2026-08-15 定案：非宽高比，组级参数；包围盒由 CS 端按宽高推算——统一球 r = sqrt(2W²+H²)/2，无需转换器写半径资产）
- [ ] 输出与 perl 版一致（city_trees_billboard.json / city_trees_pos_row0~3.dds）
- **关联**：快照 §三（node PATH 可用性说明）

### P1：位置纹理引擎加载支持

- [ ] DDS RGBA32F（R32G32B32A32_FLOAT）读取支持（TextureManager 加载路径）——4 张行纹理各为 16B/纹素原生格式
- [ ] 位置纹理采样接口（GS 按纹素索引采样 4 次重组 float4x4——纹素=实例；row3 位置行供剔除单独采样）
- [ ] 数据纹理设置（禁用压缩/过滤/mipmap——对齐 UE 数据纹理；SRV 仅 MipLevels=1）
- **关联**：BillboardSystemArchitecture.md 位置纹理定案（解耦/容量/紧凑化/4 行纹理）

### P2：公告牌管理器实施

- [ ] 复合资产加载（billboardGroups：texture/positionTexture[4]/aspectRatio/mode/castShadow/instanceCount——原子资产依赖先加载）
- [ ] 可见性剔除（**路线 1 Compaction（主选）**：CS 读 row3 位置行 → 视锥判断 → AppendBuffer 存活 ID → Compact 4 行矩阵到紧凑目标 → `DrawInstanced(0, 存活数)`——IndirectArgs 单命令 `[0..N-1]` 连续区间，GS 顺序采样缓存完美；每帧 ~239KB copy 微秒级。**路线 2 分块连续（流式加载启用）**：位置纹理空间有序布局 + 视锥覆盖区块每块连续命令——见架构文档"连续区间策略"）——**紧凑目标载体定案（2026-08-15）**：4 张 `RWTexture2D<float4>` 复用 64×64 容量零重建（GPU 效率实测为准，不达标再评估迁移 StructuredBuffer）；**包围盒定案（2026-08-15）**：aspectRatio=宽高 [W,H]（非比例，组级参数），CS 端按宽高直接推算统一球包围盒 r = sqrt(2W²+H²)/2（无需转换器写半径）
- [ ] GS XCross 采样衔接（位置纹理采样 → 双交叉平面展开，尺寸=宽高 [W,H]（非比例），实例矩阵旋转生效）
- [ ] sceneEnvironment 内嵌（billboardGroups 与天空盒同级，扁平内嵌）
- **关联**：BillboardSystemArchitecture.md 公告牌管理器编辑器模式 + **连续区间策略（2026-08-15 用户定案：路线 1 当前主选 / 路线 2 流式加载用）**
- **进度（2026-08-15）**：管理器骨架已实现（`Engine/Renderer/Scene/BillboardManager.h/.cpp`：复合资产 JSON 解析 + 4 张位置纹理 SRV + sceneEnvironment 接入），场景构建器接入已完成；剔除/渲染链路待实施

### P2：编辑器环境视口

- [ ] 大纲视口（纹理反序列化数据输入——非 ECS 驱动，数据视图；参照 AnimationViewport 资产级大纲）
- [ ] 选中 → 序列化 ECS 驱动属性卡（临时实体化，复用属性卡；双向同步回写纹理）
- [ ] 按 EditorPanelSystem 模式（IEditorPanel + Dock 布局 + 语言包）
- **关联**：BillboardSystemArchitecture.md 公告牌管理器编辑器模式

### P3：树迁移

- [ ] City 树（3767，27.5% 实体）→ 公告牌复合资产（sceneEnvironment），移出实体系统
- [ ] 树 castsShadow=false 保持（billboard 树不投射）
- **关联**：快照 §一（City 树 = 环境装饰公告牌）

## 关键约束（来自会话定案）

- 公告牌 = 环境装饰资源（非实体）——编辑器/运行时双视图（编辑时实体化、运行时资源化）
- 位置纹理紧凑化（纹素=实例，非地图匹配——避免灰度图）
- 全局位置纹理解耦剔除系统（不按块拆分）
- 下游（剔除-构建器-渲染器）依赖纹理/环境参数，非 ECS
