# BugFix: 剔除系统重构后的重大回归（视锥生命周期 / 分发线程组数 / 跨界结构布局）

## 日期

2026-11-02

## 症状

剔除系统迁移到 `Engine/Renderer/CullingLayer/` 新架构后，编辑器加载各场景表现如下：

1. **大场景绝大部分内容不渲染**：City 场景 6000+ 实例，`[CullingLayer][Diag] readback` 的
   `visible` 长期停在 **64**（恰为 CS 的 `numthreads` 值），后续修复布局后升到几十~上百，仍远少于视野内应见数量
2. **逐帧闪烁**：同一份场景、同一相机位姿下，同一物体时有时无；关闭相机后仍闪
3. **同一场景两次启动表现不同**：一次正常、一次闪烁（不依赖场景内容，纯随机）
4. **个别区域整体错乱**：画面中部分片区整体错位或缺失，且偏移量随帧变化
5. **曾出现 TDR / 设备移除**：大场景加载后必炸（`gSourceInstanceData[srcSlot]` 越界读 → GPU 页错误）
6. **CPU 侧自检全部正常**：`EditorFrameAccumFlatten: cullData=N drawCommands=M` 的
   N/M 与场景文件对得上、`CullData.worldPos` 与场景实体坐标 **100% 命中**、
   六平面手算可见性通过 —— 与 GPU 侧结果矛盾

## 根因（五个独立缺陷，按发现顺序）

### 缺陷 1：视锥体生命周期 —— 构建器保存了栈上局部对象的地址（闪烁根因）

```cpp
// 调用方（EditorRenderBuilderSystems.cpp，PreRender 阶段的 Worker 系统 lambda）
Frustum frustum;                                    // 栈上局部对象
FrustumUtils::BuildFromCamera(frustum, CameraMgr->GetPredictedCamera(dt));
m_opaqueBuilder->SetFrustum(&frustum);              // 只保存地址
// lambda 返回 → frustum 析构 → m_frustum 悬垂

// 构建器
void SetFrustum(const Frustum *frustum) { m_frustum = frustum; }
```

构建器在 `BuildOpaqueRenderItemIndirect` 里读 `m_frustum->planes[]`，拿到的是**已销毁栈帧的残留数据**：

```
[OpaqueBuilder] 视锥拒绝(static) center=(-12.96,1.00,-6.94) r=0.87 cached=(-12.96,1.00,-6.94) dirty=0
              | worstPlane=2 d=-61410470002688.00 阈值=-1.00
```

平面距离出现 `-1e13 ~ -1e22` 量级（正常值应是几十的量级），物理上不可能 → 只能是失效内存。
于是每个实体**逐帧随机**被判可见/不可见，且垃圾值随栈布局变化 → 每次运行表现不同。

**为什么旧模式没暴露**：

```cpp
// HEAD（旧架构，Editor/EditorLib/Core/Editor.cpp）
const Frustum &frustum = m_context->CullingSystem->GetFrustum();  // 引用剔除系统的【成员】
m_opaqueBuilder->SetFrustum(&frustum);                            // 取址安全
```

旧架构的视锥由 `CullingSystem` 持有（生命周期 = 整个运行期），"保存指针"是安全的；
新架构改成每帧在 lambda 内临时构建，接口语义（"我持有这个指针"）与调用方式（"用完即弃"）
不再匹配，而编译器不会报错。旧架构还顺带保证了**视锥单一来源**（构建器与剔除层共享同一份），
新架构有粗筛、剔除层、构建器三份独立实例。

### 缺陷 2：阶段一分发线程组数用了段数（大场景 99% 实例从未剔除）

```cpp
// CullingRenderer::DispatchInstanceCulling
const uint32_t groups = (ctx.segmentCount + 63) / 64;   // ← 用段数
native->Dispatch(groups, 1, 1);
```

`segmentCount` 是**构建器段数**（单段退化 = 1），于是每帧只派发 1 个线程组 = **64 个线程**，
即只处理前 64 个实例，其余几千个实例从未参与剔除判定。

```
counts inst=6170 seg=1 cmd=41          ← 实例 6170 个
readback: visible=64 sumCounts=64      ← 可见数恒为 64（= numthreads）
```

`sumCounts == visible` 完全自洽，单看回读查不出问题；必须把 `visible` 与 `inst` 对照才能发现。

### 缺陷 3：CullData 跨界布局 —— HLSL 用数组做填充（groupId/srcSlot 错位 4B）

```hlsl
uint castsShadow;   // 20-23
uint _padding[1];   // ← 数组：DXBC/FXC 数组元素按 16B 对齐 → 被放到 offset 32
uint groupId;       // → 被顶到 36（C++ 是 28）
uint srcSlot;       // → 被顶到 40（C++ 是 32）
```

两侧 `sizeof` **都是 80B**，所以 `static_assert`、SRV `StructureByteStride`、
`FirstElement` 整除断言全部通过，但字段错位 4B：

- CS 读 `groupId`（offset 36）实际读到 C++ 的 `_padding1[0]` = **0** → 所有实例挤进第 0 组，
  只有命令 0 拿到实例数，其余命令 `instanceCount = 0` 被 `ExecuteIndirect` 跳过
- CS 读 `srcSlot`（offset 40）实际读到 `_padding1[1]` = **0** → 阶段三全部拷贝
  `gSourceInstanceData[0]` → 所有实例共用第 0 个实例的矩阵/材质

表现：分组分布退化（`组 c/o: 28/0, 1/28, 0/29...` 而 CPU 侧直方图是 `0:4, 1:5, 2:3...`），
画面位置与材质整体错乱。

### 缺陷 4：视锥平面构建退化 —— 按矩阵行提取（相机远离原点时平面共线）

`FrustumUtils::BuildFromMatrix` 用 Gribb/Hartmann 的行提取式：

```cpp
frustum.planes[i] = { viewProj.r[k].x ... }   // ← 取矩阵【行】
```

DirectXMath 是行向量约定（`v' = v·M`），对行向量矩阵应取**列**（`col3 ± col0/col1/col2`）。
取行导致相机远离原点时 LEFT/RIGHT/BOTTOM/TOP/FAR 五面共线，剔除结果随相机位置剧烈变化
（实测 `visible=2`，场景点六面全为正却仍被剔）。

### 缺陷 5：偏移双通道 —— b4 与 StartInstanceLocation 同时携带组起始

```hlsl
gDrawCommands[groupId].startInst              = gGroupOffsets[groupId];  // CONSTANT → b4 gStartInstance
gDrawCommands[groupId].drawArgs.startInstance = gGroupOffsets[groupId];  // StartInstanceLocation
```

本机驱动下 `SV_InstanceID` **不包含** `StartInstanceLocation`（
`Docs/todos/archived/InstanceCulling_L2c_Todo.md §7.4` 已有两次实测，本次为第三次），
因此正确做法是只走 b4；两条通道同时生效时索引会变成 `2×offset + instanceID`，
偏移大的组（实测可达 1532）整片错位。

> 补充：曾按"标准模式"（只用 StartInstanceLocation、命令签名去掉 CONSTANT）改造过一次，
> 结果是**错乱更严重**（所有命令都读 `compact[0 + i]`，整片重叠），与 §7.4 的结论一致，
> 已回退。命令签名去掉 CONSTANT 后 `pRootSignature` 必须传 `nullptr`，否则
> `CreateCommandSignature` 直接失败（本次一并踩到并记录）。

### 缺陷 6：HZB 遮挡剔除链路「断电」（hzbIndex 恒 0xFFFFFFFF + SRV 视图不匹配）

`S5_HZBOcclusion.md` 记录 2026-08-27 时 HZB 剔除「✅ 完全正常化」，但迁移后的实现里
**没有任何代码把 HZB 元数据写进视锥**：

```cpp
// Frustum.h:35        uint32_t hzbIndex = 0xFFFFFFFF;   // 默认「无 HZB」
// Frustum.cpp:127     out.hzbIndex = 0xFFFFFFFF;        // 每次构建都复位
// Frustum.cpp:280     data.hzbIndex = frustum.hzbIndex; // 原样传播
// 全仓再无其它赋值点（HEAD 旧实现同样只有这三处）
```

于是阶段一 CS 的 `HZBOcclusionTest` 首行判断 `hzbIndex == 0xFFFFFFFF` 恒成立 →
**直接返回 false，遮挡测试从未执行**。HZB 资源、SRV 绑定（阶段一 t1 ← 描述符表 2）、
进入/退出屏障其实都接好了，唯独这个标志位没人写 —— 链路只差最后一环。

排查中还发现一个**潜伏地雷**：CS 声明的是

```hlsl
Texture2DArray<float> gHzbArray : register(t1);
... gHzbArray.Load(int4(px, py, viewData.hzbIndex, mip));
```

而 `HzbManager` 建的是 `D3D12_SRV_DIMENSION_TEXTURE2D`（非数组视图）。因为 `hzbIndex`
恒为 0xFFFFFFFF，这段 Load 从未执行，所以问题一直没有暴露；一旦按设计把 `hzbIndex` 置为
真实 Slice，就会对非数组 SRV 做数组 Load → GPU 校验报错/未定义行为。

## 修复

| # | 缺陷 | 修复点 |
|---|---|---|
| 1 | 视锥生命周期 | `OpaqueRenderItemBuilder` / `BillboardRenderItemBuilder` / `ProbeBuilder` / `SkinnedRenderItemBuilder` / `WaterRenderItemBuilder` 五个构建器改为**持有副本**：新增 `Frustum m_frustumStorage{}`，`SetFrustum(const Frustum*)` 内先拷贝再让 `m_frustum` 指向自家成员。接口不变 → 调用方零改动 |
| 2 | 分发线程组数 | `DispatchInstanceCulling` 的 `groups` 改为 `(ctx.cullDataCount + 63) / 64`，与阶段三保持一致 |
| 3 | CullData 布局 | 填充全部删除（C++/HLSL 同步）：`worldPos(0-15) viewMask(16-19) castsShadow(20-23) groupId(24-27) srcSlot(28-31) aabbMin(32-47) aabbMax(48-63)` = **64B**，两个 `float4` 天然 16B 对齐，无需任何填充；`static_assert(sizeof == 64)` |
| 4 | 视锥平面 | `BuildFromMatrix` 改用**角点法**（逆 VP 反投影 8 角点 → `ComputePlanesFromCorners`）作权威来源，行提取仅保留为 `det==0` 的兜底 |
| 5 | 偏移双通道 | 偏移只走 `startInst`（命令签名 CONSTANT → b4 `gStartInstance`），`StartInstanceLocation` 恒 0；`color.hlsl` 的 VS 读 `gCompactInstanceList[gStartInstance + instanceID]` |
| 6 | HZB 链路断电 | ①`CullingLayer::SetFrustum` 新增带 `hzbIndex`/`hzbMipCount` 的重载（2 参版委托为 `0xFFFFFFFF`=禁用）；②`EditorOctreeCullingSystem` 注册主视锥时从 `HzbManager` 取 Slice=0 与 `mipCount`，未就绪则传 `0xFFFFFFFF` 安全降级；③`HzbManager` 新增 `Texture2DArray` 视图 SRV（`m_srvArraySlot` + `GetHzbArraySRV()`），剔除 dispatch 改绑该数组视图，SSR/水面继续用原 `Texture2D` 视图 |

配套的构建器视锥注入口也做了自检清理：构建器视锥此前是 `Frustum &frustum;`（未初始化的引用）
+ 旧成员式 `BuildFromCamera` + 未定义的 `dt`，本次改为局部对象 + `FrustumUtils::BuildFromCamera`。

## 规范要点

1. **D3D12 命令签名**：`pRootSignature` 仅在命令签名会改写根参数时（`CONSTANT` / `CBV` / `SRV` / UAV 参数）
   才需要提供；签名只含 `VBV` / `IBV` / `DRAW_INDEXED` 时必须传 `nullptr`，否则 `E_INVALIDARG`
2. **`StartInstanceLocation` 依赖驱动**：规范允许它偏移 `SV_InstanceID`，但本机驱动实测不生效
   （三次），跨平台/跨驱动代码必须有 fallback（本引擎用 b4 根常量）
3. **HLSL 结构体禁止用数组做填充**：数组元素按 16B 对齐（与 cbuffer 一致），会把后续字段整体顶开；
   两侧 `sizeof` 相等**不代表**字段偏移一致，`StructureByteStride` 断言查不出这类错位
4. **`ExecuteIndirect` 命令结构**：VBV/IBV 含 GPU 虚拟地址，要求每条命令起始 8B 对齐 →
   `ByteStride` 必须是 8 的倍数（56 ✓ / 52 ✗），`DRAW_INDEXED` 必须是最后一个参数

## 经验教训

1. **接口语义与调用方式必须匹配**：`SetXxx(const T*)` 意味着"我持有这个指针"，调用方传临时对象
   就是未定义行为。凡是保存指针的 setter，要么改成持有副本，要么在接口名/注释里明确生命周期要求。
2. **`sizeof` 相等不等于布局一致**：跨界结构必须逐字段核对偏移，最好两端都写 `static_assert`
   或用 `offsetof` 打印一次（本引擎以后可考虑加一个共享的布局自检表）。
3. **GPU 侧"自洽"不等于"正确"**：`sumCounts == visible`、`FirstElement` 整除、`static_assert` 全部通过，
   但数据可能只跑了 1/64。排查时要拿 `visible` 与 `inst`、`coarse` 与 `cullData` 做**跨层数量对照**。
4. **用日志把"哪一层丢的"切开**：本次最终定位靠的是分段计数
   （`[CullCoarse] 参与/锥形拒/格子拒/拒远/球拒/通过`、`[OpaqueBuilder] entries/skip: comp/frustum/dist/lod`、
   `readback: visible/组 c/o`）。定位完成后这些计数已全部移除，需要时按同一模式重加。
5. **旁路开关是低成本的二分手段**：先用 `kBypassCoarseCull` / `kBypassCull` 把"上游剔除"与
   "下游渲染"切开，避免在两条可能的缺陷之间反复猜。验证完必须彻底移除（本次已清除，无残留）。
6. **"标准做法"要对着驱动实测验证**：`StartInstanceLocation` 在 UE/Unity 是标准通道，但本机驱动
   不生效；文档里 `InstanceCulling_L2c_Todo.md §7.4` 已有两次回退记录，本次算第三次 —— 改这类
   通道前应先查历史结论。

## 其它同期修复的小项（未展开）

- `CullData` C++ 64B ↔ HLSL 80B 不一致导致的 TDR（`srcSlot` 读到浮点位模式 ≈ 33 亿 → 越界）
- 帧资源段地址未接线（7 个 ring buffer 段）→ CullData/命令/UAV 指向段基址而非本帧段
- `ctx.cullParamsAddr` 恒 0 → 阶段一读不到 CullParams（`#961` GBV 越界 + 设备挂起）
- `CreateUAVs` 无调用者 → 5 个紧凑 UAV 从未创建
- `UploadSRVs` 的 UAV 建在 upload 堆（无 `allow_unordered_access`）→ 改为 default 堆
- 粗筛锥形预筛的保守半径不保守（`0.5×max(W,H)` + `h`）→ 改为半对角线 `0.5√(W²+H²)` + 格子外接球 `h√3`
- `visibleList` 步长 8B ↔ `uint3` 12B、`CullData` 缓冲 256B ↔ 288B 等尺寸类问题

