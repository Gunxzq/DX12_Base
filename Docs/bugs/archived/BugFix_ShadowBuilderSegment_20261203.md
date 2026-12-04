# BugFix: 阴影恢复独立渲染项/构建器（多构建器段）+ 方向光采样侧偏置修正

> 日期：2026-12-03
> 状态：✅ 代码已落地（阴影剔除链路回归；编译/运行由人工验证）
> 关联：`../architecture/culling/S7_ShadowCulling.md`（阶段设计）、
> `BugFix_ShadowMap_SubMeshSplit_StaticArgs.md`（2026-08-15 同类症状）、
> `ShadowDirectDiag_20261202.md`（§二十四 曾定案"阴影退回直绘"）、
> `../architecture/culling/PerViewResources.md`（每视口独立资源）

---

## 一、症状

City 场景的大楼被拆分为**天花板 / 主体**两个子网格。主渲染正常，但**阴影里两者的上下关系错乱**：

- 屋顶的阴影与墙体阴影在交界处分离/错位（"本体阴影与顶部阴影割裂"的观感）；
- 不是整体缺失，也不是矩阵错位——主体与屋顶各自都在，位置关系不对。

## 二、根因

阴影 pass（`EditorShadowDirectDiagSystem`）当时消费的是**光源视口 view1 的命令流**，而该命令流
是 `OpaqueRenderItemBuilder` 产出的**每子网格区间一条命令**（`BatchKey{geo, materialIdx, startIndex,
indexCount}`，`OpaqueRenderItemBuilder.cpp:247-303`），由 `CullingRenderer::BeginFrame` 原样 COPY 到
每个视口（`CullingRenderer.cpp:74-92`）。

即：**深度-only 的阴影被继承了主渲染的"材质子网格切段"**。这与 2026-08-15 那次
`BugFix_ShadowMap_SubMeshSplit_StaticArgs.md`（"建筑物本体的阴影和建筑物顶部的阴影割裂分离"）
属同一类问题；那次的修法（阴影专用整体区间 args 缓冲 `m_shadowBucketArgsUp` +
`SetShadowBucketDrawArgs`）在 2026-08-18 无桶重构时**随桶流程一起被删除**，2026-12-03 清理又把
直绘路径删除（阴影固定走间接）——于是"阴影按子网格切段绘制"这一被禁止的形态又回到了唯一路径上。

同时确认两处采样侧缺陷（贴面几何在"天花板压在墙体上"时最脆弱，正好放大该症状）：

| # | 问题 | 证据 |
|:--|:--|:--|
| 1 | 方向光采样**完全没用 `Bias`** | `ShadowSampling.hlsl` 的 `SampleDirShadow` 用 `compareDepth = projCoords.z`，而 `LightManager` 配的 `Bias` 只在点光分支（`SamplePointShadow`）被读到 |
| 2 | `NormalBias` 沿 **`lightDir`** 而非接收面**法线**偏移 | `offsetWorldPos = worldPos + lightDir * NormalBias`——对竖直墙面（法线水平）语义无效，屋顶（面向光）与墙体被"两种不同方式"处理 |

## 三、修复

### 3.1 恢复阴影自己的渲染项与构建器（多构建器）

| 文件 | 改动 |
|:--|:--|
| `Engine/Renderer/RenderItemBuilder/ShadowRenderItemBuilder.h/.cpp`（新增） | 消费 `"opaque"` 桶 + `castsShadow` 过滤（规则 24）；**每几何一条整索引区间命令**（`StartIndex=0`、`IndexCount=mesh 总索引`）；**每实体一条实例**（`(entity|geometry)` 去重，`MaterialIndex=0`）；每实例一条 `CullData`（`castsShadow=1`、`groupId=段内命令索引`、`srcSlot=段内实例序号`）；**不做 CPU 侧视锥/距离剔除**（光源可见、主相机不可见的投射者必须入影，S7 §2.1） |
| `Editor.h` / `Editor.cpp` | 恢复 `m_shadowBuilder` 成员与初始化；新增 `m_shadowSegmentIndex`（0xFFFFFFFF = 本帧无阴影段） |
| `EditorRenderBuilderSystems.cpp` | ①`EditorBuilderUpload` 挂桶缓存/LODSystem/相机 ②新增 `EditorBuildShadow`（PreRender/Worker，依赖 `EditorBuilderUpload`） ③`EditorFrameAccumFlatten` 追加**第三段**：`CullData`（`srcSlot += 不透明实例数 + 公告牌实例数`）、命令、`m_frameCullSegTable`/`m_frameBatchSegTable` 各一项，并记录段号 ④该 system 增加 `.DependsOn("EditorBuildShadow")` ⑤FrameSync 合并源实例段时把阴影实例排在 opaque / billboard 之后（前缀口径与 ③一致） |
| `EditorRenderCullingSystem.cpp` | 阴影 pass 命令区间改为**按段表取自己的段**：`cmdStart = 段表[idx-1]`、`cmdCount = 段表[idx] - cmdStart`；`ExecuteIndirect` 偏移 `segOff + viewCmdOff + cmdStart×56`；8B 对齐与越界校验一并纳入 `cmdStart` |

段语义（沿用无桶流程既有多构建器机制，公告牌已是第二段）：

```
CullData.groupId = 段内命令索引（不做全局化）
全局命令索引   = 批次段表[seg] + groupId          （CS 阶段一）
源实例段       = [opaque | billboard | shadow] 三段合并，srcSlot 加各自前缀
输出（每视口） = ViewRegistry 的 DrawCommandsUAV_V{v} / CompactInstanceData_V{v}
阴影消费        = view1（光源视口）命令流中的 [cmdStart, cmdStart+cmdCount)
```

### 3.2 采样侧偏置修正

| 位置 | 修正 |
|:--|:--|
| `Shaders/ShadowSampling.hlsl` `SampleDirShadow` | `compareDepth = projCoords.z + shadow.Bias`（Reversed-Z + `GREATER` 下，lit = 接收值 ≥ 遮挡值，偏置要**加**在接收值上，等价标准 Z 的 `z - bias`） |
| 同上（法线偏移） | 改为 `worldPos + normalize(normal) * NormalBias`（NOS；零法线兜底 `(0,1,0)`） |
| `LightManager::ComputeDirShadowMatrix` | `Bias` 由固定 0.005 NDC 改为按 texel 世界尺寸换算：`Bias = (2 × texelWorld) / (f - n)`；`NormalBias = clamp(texelWorld × 0.5, 0.02, 0.1)`（保守量级，只压 acne，不承担"阴影离体"职责） |

量级说明（正交盒半宽 = `m_shadowDistance`，2048 贴图）：半宽 300 时 texel ≈ 0.293 世界单位 →
`biasWorld ≈ 0.586`，`(f-n)` 数百量级 → `Bias ≈ 2e-3` NDC。**此前 0.005 是透视（点光）口径**，
在正交深度跨度下等价 1~3 世界单位的 peter-panning —— 也是"屋顶/墙体阴影分离"观感的来源之一。

### 3.3 git 考古：自阴影（shadow acne）的回归点是"反向 Z 只翻了 DepthFunc、没翻 bias"

> 2026-12-03 追加。**合并子网格后症状依然存在** → 排除"间接绘制参数（BaseVertex/子网格区间）"，
> 定位为纯自阴影（Shadow Acne / Self-Shadowing）：几何位置正确，但**正对光源的面给自己投了一层阴影**。

| 版本 | 阴影 PSO 状态 | 结果 |
|:--|:--|:--|
| HEAD 之前（标准 Z 时代） | `DepthFunc = LESS` + `DepthBias = 100` + `SlopeScaledDepthBias = 10(5)` + `CULL_NONE` | 标准 Z 下正向 bias 把 caster 深度推**远** → 正与 acne 抵消，**不自阴影** |
| 当前工作区（反向 Z） | `DepthFunc` 已翻成 `GREATER`（正确），但 bias 仍为 **+100 / +10(+5)** | 反向 Z 下正 bias 把 caster 深度推**向光源（更近）** → 从"抵消"变成**加重**自阴影 |

补充证据：

1. 反向 Z 主迁移提交 `d241cc8`（2026-12-01）**只改了 `LightManager.cpp`**，未触碰
   `ShadowRenderer.cpp` / `Shadow.hlsl`；阴影 PSO 的反向 Z 适配是后来在工作区补的，**只翻了 `DepthFunc`**。
2. **方向光采样侧历史上从未消费 `Bias`**（点光曾是 `-Bias`（标准 Z），迁移后改 `+Bias`）——
   即"消 acne"原本唯一依赖的就是 PSO 那对正向 bias，迁移后该机制反转，采样侧又没有兜底。
3. 项目文档 `../architecture/rendering/ReversedZMigration.md:99` **早已记录**该坑
   （"Reversed-Z 下正 bias 会把深度推向近处（与原意相反），需改符号或重新标定"）。
4. 深度格式为 `D32_FLOAT`（`renderer.json` 与阴影图共用 `GetDepthStencilFormat()`），`r = 2^-23`
   → caster 侧 `DepthBias=100` 折合仅 ~1.2e-5 深度比例，**数值上近乎噪声**，留着只增风险。

**修复（对齐大型引擎：消 acne 的主导权放接收侧）**：

| 位置 | 改动 |
|:--|:--|
| `Engine/Renderer/Pipeline/ShadowRenderer.cpp` | 5 组阴影 PSO 的 `DepthBias` / `SlopeScaledDepthBias` **全部归零**（方向光 ×2、点光 ×2、聚光 ×1）；`CULL_MODE_NONE` 保留 |
| `Shaders/ShadowSampling.hlsl` `SampleDirShadow` | 接收侧改为「法线偏移（NOS）+ **斜率缩放容差**」：`tanθ = sqrt(1-NL²)/max(NL,0.15)`，`receiverBias = Bias × (1 + tanθ)`。用**解析式**而非 `ddx/ddy`——本函数在 `[branch]` 分歧流内调用，硬件导数未定义 |
| 正面剔除 | **不默认启用**（单面墙体/屋顶会漏光）；大型引擎亦按材质 two-sided 决定，列为后续可选开关 |

量级说明：`Bias` 由 `LightManager` 按「2 texel 世界尺寸 ÷ 正交深度跨度」换算成 NDC（半宽 300 时 ≈2e-3），
斜率项在掠射面最多放大 ~6.6 倍（NL 下限 0.15 封顶），正对光源面基本只吃常数项。



### 3.4 阴影侧距离剔除对齐（"看得到阴影、看不到实体"）

**症状**：远处实体已被主视口距离剔除（不绘制），但阴影图里仍有它 → 地面出现无主阴影。

**根因**：不透明构建器内部有 `cullDistance` 剔除（`OpaqueRenderItemBuilder.cpp` 的距离剔除块），
而 `ShadowRenderItemBuilder` 只做了 `castsShadow` 过滤 → 阴影段候选集比主渲染更宽。

**修复**：`ShadowRenderItemBuilder::BuildIndirect` 逐字镜像同一口径：

```
有效距离 = transform->GetEffectiveCullDistance()   // = cullDistance × max(|scale|)
基准点   = m_cameraPos（主相机，EditorBuilderUpload 每帧挂载）
判定     = 距离² > 有效距离² → 跳过（与该实体"不绘制"保持一致）
```

**有意不镜像的部分**：视锥剔除——光源可见、主相机不可见的投射者必须入影（S7 §2.1），
否则相机一动阴影就 pop-in。

**City 场景投射标记实测**（`scripts/fix_city_shadow_casters.js` dry-run，2026-12-03）：

| 类别 | 前缀 | 实体数 | castsShadow |
|:--|:--|--:|:--|
| 建筑 | `buildingHigh*` | 413 | 已全 true |
| 路灯 | `gaitou*` | 1274 | 已全 true |
| 栅栏 | `fence*` | 232 | 已全 true |
| 桥 | `bridge*` | 3 | 已全 true |
| 树 | `tree*` | 3767 | false（正确排除） |
| map 区块 | `mapChip*` / `mapKABE*` / `mapParts*` | 536 | false |
| 高架路块 | `HiRoad*` / `HiRoadWall*` | 448 | false |
| 招牌面板（真实网格） | `bill*` | 153 | **已改为 true**（2026-12-03 修订：此前误按"公告牌"排除 → City 招牌完全没有阴影） |
| 山 / 水面 | `mountain*` / `WaterBlock*` | 27 | false |

⇒ 2026-12-03 **已用脚本写入**：`Content/City/Scenes/City.scene.json` 与公告牌版
`City.scene.billboard.json` 各 **153 个 `bill*` 实体**改为 `castsShadow: true`
（`castsShadow=true` 总数 2619 → **2772**），两个文件各自生成 `.bak-shadowc` 备份；
写后复查 dry-run 均为「合计待改 0 个实体」，JSON 解析有效、实体总数 6854 未变。

**公告牌版场景的额外口径**（`City.scene.billboard.json`，17MB）：树被转成公告牌代理实体
（3767 个带 `components.billboard`），它们走 **Billboard 桶**、不进 `opaque` 桶，本就不会进阴影段；
脚本因此**按组件结构**（而非名称）排除它们，规则与纯网格版一致。

> 脚本：`node scripts/fix_city_shadow_casters.js [--write] [--file=...]`（默认 dry-run；16MB 级文件
> 按项目约定由人工执行，写盘自动生成 `.bak-shadowc` 备份）。

`cullDistance` 分布（City）：50×5276、80×448、100×205、120×221、150×318、5000×4——建筑多为
120~150、路灯/树/栅栏多为 50，故本节的距离剔除对建筑与路灯都实际生效。

### 3.5 方向光阴影盒：跟随主相机 + 缩小投射面积（2026-12-03，参考大型引擎）

**症状**：2048² 的阴影图几乎覆盖整张地图。此前 editor 侧按"场景实体范围"auto-fit（钳到 300），
盒 600×600 → texel≈**0.29 世界单位**，阴影天生模糊；同时盒太大也意味着大部分 texel 浪费在无人区。

**做法**（对齐 UE CSM cascade0 / Unity 主光阴影：单级联紧凑盒**跟随相机**）：

| 位置 | 改动 |
|:--|:--|
| `LightManager.h` | `m_shadowDistance` 默认 **300 → 60**（→ 盒 120×120，texel≈0.059）；新增 `SetShadowFollowCamera/GetShadowFollowCamera`（默认 true）与 `ClearShadowCenter()` |
| `LightManager.cpp` | 跟随分支的 `static constexpr kShadowFollowMainCamera` 改为成员开关 `m_shadowFollowCamera && !m_shadowCenterSet`（保留 2026-12-02 固定中心的能力） |
| `EditorRenderCullingSystem.cpp` | 删除"按场景世界范围 auto-fit（上限 300）"整块，改为 `ClearShadowCenter()` + `SetShadowFollowCamera(true)` + `SetShadowDistance(60)`；日志改为 `[ShadowFit] 阴影盒跟随相机 … texel=…` |
| `ShadowRenderItemBuilder` | 新增 `SetShadowCullRadius(halfRange)`：按「盒半对角线 halfRange·√3 + 实体包围半径」×1.2 剔除盒外投射体（盒外对画面无贡献，画进去只是浪费） |

**固有代价**：单级联 → **盒外没有投影**（相机看向远处时远端物体阴影消失，是行业标准取舍）；
盒边缘由 `ShadowSampling.hlsl` 现有的 2 texel 边界淡出收口，不会硬切。要同时兼顾"近处锐 + 远处有影子"
只能上 CSM 级联或 VSM（见 S7 §七 待决策项 1/4）。

**顺带结论（路灯"接收阴影"）**：延迟光照 `lighting.hlsl` 的采样条件是
`light.CastShadow > 0.5 && gHasShadow > 0.5`（118/124/130 行）——**完全不读实例的 `ReceiveShadow`**；
`gReceiveShadow` 只在 `Common_PBR.hlsl` 的对象 CB 与 `Terrain.hlsl` 里使用。因此
City 里 `gaitou/buildingHigh/fence` 的 `receivesShadow` 即使全为 `false`，**不透明实体当前也是无条件接收阴影的**；
把它们改成 `true` 不会改变画面。要真正实现"按实例控制接收"，需要在 G-buffer 增加接收标志通道
（`skinned.hlsl` 已有 `RtShad` 写法可参考）——属独立工程，未在本轮实施。

### 3.6 长期"阴影频闪/逐帧抖动"的根因：root constant 写成裸全局（着色器没写对）

2026-12-03 用户确认频闪已修复，**根因在着色器而非剔除/资源**：

```hlsl
// 错（fxc 忽略 register，编进隐式 $Globals → 实际绑定 b0）
uint gStartInstance : register(b5);
uint gShadowLightIndex : register(b2);

// 对（显式 cbuffer 才会生成 CB5 / CB2）
cbuffer cbShadowInstanceStartBuf : register(b5) { uint gStartInstance; };
cbuffer cbShadowLightIndexBuf  : register(b2) { uint gShadowLightIndex; };
```

失效链：
1. 命令签名里的 `CONSTANT` 参数写到根签名 **b5**，根常量写到 **b2**；
2. 着色器却从 **b0** 取到垃圾值（`b0` 是 `cbDirShadow` 的矩阵区，偏移处读到的是矩阵分量）；
3. `DirShadowVS_Indirect` 用该垃圾值索引紧凑实例列表 → 每条命令画到别的实例（错矩阵）；
4. 紧凑列表由阶段三**原子顺序写入，逐帧排列不同** → 错法逐帧变化 → 表现为**频闪/抖动**，
   而直绘路径正常（它走 `gInstanceData[SV_InstanceID]`，不读 b5）。

证据与防护：
- `Shadow.hlsl:37-58` 的两处声明已改为显式 cbuffer，并在注释里保留失效链；
- 该类错误的通用防线是 **`.atomcode.md` 规则 32**（root constant 目标必须 `cbuffer cbFoo : register(bN)`）；
  验证手段：`fxc /T vs_5_1 /Fc` 反汇编里应出现 `dcl_constantbuffer CB5[...]`，只有 `CB0/CB1` 即说明没落地。

## 四、验证（人工编译/运行）

编译期（已静态核对，未执行编译）：

- 新 `.cpp` 落在 `Engine/Renderer/**` → 被 `RENDERER_SOURCES`（`GLOB_RECURSE ... CONFIGURE_DEPENDS`）自动收录；
- 段表前缀和口径：`m_frameBatchSegTable[i]` 为累积值，区间 `[(i>0 ? t[i-1] : 0), t[i])`；`SetGlobalCommandOffset` 均在自增前赋值；
- CS 阶段一写 `visEntry.x = 批次段表[seg] + groupId`，阶段三按全局索引回填 `startInst/instanceCount`，
  `gBatchCount` = 总命令数（含阴影段）——与消费端 `cmdStart` 偏移一致；
- **无第二个消费者按"总命令数"绘制**：不透明 pass 用 `GetGlobalCommandOffset()=0` + 自身命令数，不会被阴影段拉去多画。

运行期判读点：

1. `[Editor] ShadowRenderItemBuilder initialized`；
2. `[ShadowDirectDiag] 间接模式：ExecuteIndirect cmds=…`——`cmds` 应≈**投射几何种类数**（明显小于
   不透明子网格命令数）；
3. `[ShadowDiag]` 的 `bias=…/normal=…` 是 texel 换算值（半宽 300 时约 `0.002 / 0.1`），不再是 `0.005 / 0.02`；
4. 若阴影整帧不出现 → 先确认 `m_shadowSegmentIndex` 是否仍为 `0xFFFFFFFF`（构建器没产出：
   桶未分发 / 场景 `castsShadow` 全为 false）。

## 五、已知边界（非本次引入）

1. **算力浪费**：CS 阶段一对**所有段 × 所有视口**评估——阴影段也被 view0 评估、不透明段也被 view1 评估；
   结果正确但白做部分球测试。后续可给 `CullData` 加 `segmentViewMask` 或按段分发 dispatch。
2. **候选集来源**：阴影段沿用桶内容 = 八叉树粗筛（主视口 ∪ 光源视锥并集，S7 §3.5）。
   若场景未注册光源视锥，相机背后的投射者不会进桶 → 阴影缺物体。
3. **`m_shadowBuilder` 恒创建**（`Editor.cpp` 无条件 new），故 `DependsOn("EditorBuildShadow")`
   在正常路径总有对应系统；将来若改为条件创建，需同步改条件依赖。
4. 彩色/半透明阴影仍属演进方向（S7 §8.2）：届时改为按**材质段**切分即可——阴影段粒度可调，
   本条修复不锁死"整体区间"语义。

## 六、经验教训

- **多构建器是常态**（不透明 / 公告牌 / 水 / 阴影各有语义），段表 + 每视口独立输出已具备该能力；
  新语义出现时应新增构建器与段，而不是让既有构建器承担别人的语义。
- **深度-only pass 不应继承材质切段**：材质段是主渲染的需求；阴影只需要几何整体区间。
- **"配了不等于用了"**：`ShadowParams.Bias` 在方向光分支从未被读取，配置值与实际行为长期不一致；
  同类检查应覆盖"结构体字段 → 各分支是否消费"。
- **法线偏移必须沿法线**：沿光源方向偏移只对面向光的面有意义，对掠射/竖直面语义错误。
- **名称前缀不是可靠的分类依据**：`bill*` 一度被当成"公告牌/程序化装饰"排除，实际是真实网格招牌
  （多材质 + `cullDistance`），结果 City 招牌完全没有阴影。批量资产规则要按**组件结构**
  （`components.billboard` / `mesh.procedural`）判定，名称前缀只作辅助。
