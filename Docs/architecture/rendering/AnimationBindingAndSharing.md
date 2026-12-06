# 动画绑定与句柄共享（AnimationBindingAndSharing）

> 状态：📋 **设计草案（2026-12-05），未实施，代码零改动**
> **2026-12-06 状态注记**：`SkeletonManager::LoadFromJSON` / `AnimationManager::LoadFromJSON` **已删除**（Manager 只存值）；下文"编辑器装配端直调同步 `LoadFromJSON`""`Mgr->LoadFromJSON` 不去重所以不踩"等叙述均为**历史口径**，现行入口 = `SkeletonLoader::LoadSkeletonFile` / `AnimLoader::LoadAnimationFile` + `RegisterSkeleton` / `RegisterClip`（同样"每次调用都新注册一份"，所以 G1/零去重隐患的结论不变）。
> 关联：`../assets/animation/AnimationAsset.md`（`.anim` 规范；本文据此修正「原子资产」在句柄层的口径）、`SkinnedAnimation.md`（动画 System）、`../editor/viewports/AnimationViewport.md`（资产预览）、`../assets/animation/CharacterAsset.md`（角色复合资产）、`RendererDataDriven.md`（渲染项/bindings）、`RenderPipelineSpecification.md`（材质槽五层模型）
> 触发：`SkinnedComponent` 曾携带 `skeletonPath` / `clipPath`（2026-12-05 已删）。删掉之后暴露的真问题不是"路径放哪"，而是**动画侧的句柄复合与共享机制从来没有建立过**——材质槽有，动画没有。

---

## 一、问题起点

| 现象 | 事实 | 结论 |
|:--|:--|:--|
| 组件里塞路径 | `SkinnedComponent` 曾同时装 4 类语义：骨骼资产（`skeletonHandle`）、剪辑资产（`clip`）、实例播放状态（`timePos`/`playSpeed`/`playing`/`loop`）、GPU 运行时地址（`boneBufferAddress`） | 复合语义混装，且资产层该做的事（去重/共享/引用计数）在组件里找不到出口，才被"路径便签"填补 |
| 材质槽做对了 | `RenderSlotComponent.slots[]` = 句柄 + 槽位局部参数；共享在资产层；派生数据在 `RenderSlotCache` | 有现成范式可以照 |
| 但动画不能照抄 | clip 的注册产物按**某个骨架的骨序**展开 | 见 §三 |

**本文目标**：给出动画侧的 L1（资产/共享）/ L2（绑定槽/复合）/ L3（派生）分层设计，并把「去重键必须含骨架身份」这条硬约束写死，避免"只补去重"引入静默错位。

---

## 二、参照物：材质槽为什么"设计成功"（四要素）

| 要素 | 材质侧落点 | 本质 |
|:--|:--|:--|
| ① 槽位是值语义容器，一实体多槽 | `RenderSlotComponent.slots[]`（`Engine/ECS/Core/Components/Render.h:52-55`） | 复合是**显式**的：实体 → N 个槽，而不是"N 个字段塞一个组件" |
| ② 槽内只有句柄 + 该槽专属参数 | `RenderSlot{material, subMeshRanges, shaderType}`（`Render.h:44-49`） | 引用与局部元数据分离；**槽里没有资产内容、没有路径** |
| ③ 共享落在资产层，不在槽里 | `MaterialHandle` 由 `MaterialManager` 注册；path→handle 由 `AssetManager::m_cache` 去重 | 槽只"提要求"，去重/共享由资产层保证 |
| ④ 派生数据不写回组件 | `RenderSlotCache`：`m_slotTable` 是声明缓存、`m_buckets` 是每帧派生产物；`ClearBuckets()` 与 `Clear()` 语义严格分离（`RenderSlotCache.h:48-55`） | 组件保持"声明"，每帧产物在缓存层，`MarkDirty` 驱动重建 |

大型引擎同构印证：UE 的 `USkeletalMesh`（资产）+ `USkeletalMeshComponent`（绑定）+ `FMeshDrawCommand`（派生命令）是同一形状；材质槽的四要素不是一个引擎的偶然设计。

---

## 三、硬约束：clip 不是纯原子资产

### 3.1 实测证据

`Engine/Asset/IO/Loader/AnimLoader.cpp:42-60`：

```cpp
outClip.BoneAnimations.assign(boneNames.size(), BoneAnimation{});  // 数组长度 = 传入骨架的骨数
const auto boneIndexMap = BuildBoneIndexMap(boneNames);            // name → index（目标骨架的骨序）
...
auto it = boneIndexMap.find(boneName);
if (it == boneIndexMap.end()) continue;                            // 骨名不匹配 → 静默丢通道
BoneAnimation &boneAnim = outClip.BoneAnimations[it->second];      // 按目标骨架骨序写下标
```

即 `ClipHandle` 背后的 `AnimationClip`（`SkeletonData.h:35-41`）只是一个 `std::vector<BoneAnimation>`，**没有任何骨架身份字段**：

```cpp
struct AnimationClip {
    std::vector<BoneAnimation> BoneAnimations;   // 下标 = 某个骨架的骨序，但 clip 自己不知道是谁
    ...
};
```

**clip = f(anim 文件, 骨架骨序)**，是解析期编译产物，不是路径的函数。

### 3.2 与 `AnimationAsset.md` 既有口径的关系（只标状态，不推翻原文）

`AnimationAsset.md:19-20` 写的是：

> 通道 `bone` 字段是**命名约定字符串**，运行时由 AnimLoader 一次性 hash 匹配到 `SkeletonData::BoneNames[]`（顺序无关，比序号对齐更鲁棒）；一个 `.anim` 可复用于任何骨骼命名兼容的骨架（换皮/变体）。

**这句在"源文件层面"成立，在"注册后的句柄层面"不成立**：

| 层面 | 是否"顺序无关" | 说明 |
|:--|:--|:--|
| `.anim` 文件里的 `channels[]` 顺序 | ✅ 无关 | 按骨名查表，文件内通道怎么排都行 |
| `ParseAnimFile` 产出的 `AnimationClip::BoneAnimations[]` | ❌ **按目标骨架的骨序** | 下标对齐 `boneNames`，换骨架即错位 |
| 复用于"任何骨名兼容的骨架" | ⚠️ **只在"每次都用目标骨架重新 Parse"时成立** | 复用的是**文件**，不是**句柄** |

→ 这正是本文的核心判断，也是需要给 `AnimationAsset.md` 加状态注记的原因（口径修正，不是作废）。

### 3.3 三条推论

| 推论 | 内容 |
|:--|:--|
| **A** | clip 的**去重键必须含骨架身份**：`(anim 虚拟路径, 骨架签名)`。键只留路径 → 第二个骨架拿到第一个骨架展开的 clip → 通道索引错位、**无任何报错** |
| **B** | `skeleton` + `animationClip` **不是自由组合对**。材质槽支持"任意 material × 任意 submesh 区间"；动画不支持"任意 clip × 任意骨架"。照材质槽抄结构可以，抄"自由组合"不行 |
| **C（最关键）** | **现状的"零去重"恰好掩盖了 A 的问题**：`AnimationManager::LoadFromJSON` 每次都重新 `ParseAnimFile(..., boneNames)`，所以每个骨架都拿到按自己骨序正确展开的 clip。**因此"只补路径去重、不同时补骨架签名"会直接制造 bug**——顺序不可颠倒 |

### 3.4 现存隐患：异步路径已经踩在 A 上

`Engine/Resource/AssetManager/AssetManager.cpp:147-153`：

```cpp
const std::string resolvedPath = Core::Vfs::ResolveFromRoot(path);
const std::string cacheKey = Core::Vfs::ToVirtual(resolvedPath);   // ← 键只有路径，无骨架身份
if (TryCache(cacheKey, onComplete)) return id;                     // 同 .anim 第二次请求直接复用
```

`LoadAnimation(path, boneNames, ...)` 的签名**接收了 `boneNames`，但缓存键里没有它**。所以：**同一 `.anim` 被两套不同骨序的骨架引用时，异步路径会把第一个骨架展开的结果交给第二个骨架**。

触发条件（不是纯理论）：多角色共用同一套动画库、同一角色的换皮/LOD 变体、同族角色复用 `stand/walk`。工程上很常见。

对比：同步路径（`Mgr->LoadFromJSON`）反而不踩，因为不去重、每次都重解析——**隐患与"性能问题"是同一枚硬币的两面**。

---

## 四、共享现状：三个缺口（均有代码证据）

| 缺口 | 证据 | 后果 |
|:--|:--|:--|
| **G1 Manager 层零去重** | `SkeletonManager::LoadFromJSON` / `AnimationManager::LoadFromJSON` 解析后直接 `RegisterSkeleton(data)` / `RegisterClip(clip)`；`RegisterClip`（`AnimationManager.cpp:73-100`）与 `RegisterSkeleton`（`SkeletonManager.cpp:76-103`）只做 `AllocateEntry()` + `refCount = 1`，**无 path / 内容查表** | 同一 `.bone` / `.anim` 加载 N 次 = N 份数据 + N 个句柄。Editor 装配端全部直调同步 `LoadFromJSON`（`SceneEditor.cpp:2403/2409/2491/2494`、`CharacterEditor.cpp:695/701`、`EditorDocumentManager.cpp:144`）→ 每开一次场景、每切一次剪辑就再注册一份 |
| **G2 引用计数形同虚设** | `refCount` 初始为 1；`Retain()` 有实现（`AnimationManager.cpp:145`、`SkeletonManager.cpp:344`），但**全仓零调用点**；`Release()` 也无调用点。只有 `Reclaim()` 的 fence 回收在 `Editor.cpp:1083` / `GameWorld.cpp:114` 被调用 | 句柄共享（组件拷贝、多实体同骨架）既不加引用也不减引用 → 条目永不归零、永不进待释放队列 → 句柄表只增不减，`MAX_CAPACITY = 16384`（两个 Manager 同值）终会撞顶 |
| **G3 复合语义混装** | `SkinnedComponent`（`Engine/ECS/Core/Components/Animation.h:10-22`）一结构四语义 | 资产层该做的去重/共享无处安放 → 历史上就用"路径便签"顶替（2026-12-05 已删）；播放状态与资产混在一起，无法表达"一实体多剪辑" |

**结论：共享 = 去重（G1）+ 引用计数（G2）。这两个恰好是"材质句柄等价物"里唯一没做的部分。**

---

## 五、设计：L1 / L2 / L3 三层

### 5.1 总览

| 层 | 材质侧（已成功） | 动画侧（本文设计，未实施） | 复合/共享的落点 |
|:--|:--|:--|:--|
| **L1 资产** | `MaterialManager` + `AssetManager::m_cache` | `SkeletonManager` / `AnimationManager` 内部去重表 + 引用计数；`Retain/Release` 接上调用点 | **共享**在此成立：N 个实体 → 1 份骨架 / 1 份 clip |
| **L2 绑定** | `MeshComponent`(LODMeshHandle) + `RenderSlotComponent.slots[]` | `SkinnedComponent` 瘦化为"骨架引用 + 蒙皮元数据"；新增 `AnimSlotComponent.slots[]` | **复合**在此成立：一实体多剪辑（分层/叠加） |
| **L3 派生** | `RenderSlotCache` 的桶、`boneBufferAddress` | `PoseCache`：槽 → 姿态缓冲段，`MarkDirty` + `ClearBuckets` 语义对齐 | **不可共享**：见 §六 |

### 5.2 L1：去重键与骨架签名

**骨架签名（SkeletonSignature）定义要求**：

| 要求 | 理由 |
|:--|:--|
| **顺序敏感**的 `BoneNames[]` hash（含 `BoneCount`） | clip 展开按骨序写下标，两个骨名集合相同但**顺序不同**的骨架**必须**被判为不同签名。用顺序无关的 hash（如 multiset hash）会误判同签名 → 直接错位 |
| 可选再混入 `.bone` 内容 hash | 骨序相同但 offset/层级不同的骨架，剪贴姿态不通用；混入内容 hash 更严，代价是改 `.bone` 就得重解析 clip |
| 签名要**可存储、可比对**（`uint64_t`） | 去重键是字符串 `虚拟路径 + "|skel:" + hex(签名)`，方便日志定位 |

**去重键**：

| 资产 | 键 | 说明 |
|:--|:--|:--|
| 骨架 | `虚拟绝对路径` | 与 `AssetManager` 的 cacheKey 同口径（`Core::Vfs::ToVirtual`） |
| clip | `虚拟绝对路径 + "|skel:" + hex(签名)` | 无骨架身份不算完整键 |

**接口草案（伪签名，未实施）**：

```cpp
// SkeletonManager：加载即去重；RegisterSkeleton 保持"程序化注册"语义不变
SkeletonHandle LoadFromJSON(const std::string &bonePath);     // 内部先查 m_pathIndex
uint64_t       GetSignature(SkeletonHandle h) const;         // 供 clip 键与 mesh 校验复用

// AnimationManager：键含骨架签名
ClipHandle LoadFromJSON(const std::string &animPath,
                        const std::vector<std::string> &boneNames);  // 签名 = HashOrdered(boneNames)
```

**`Retain` / `Release` 的调用点（G2 的修法）**：这是"共享成立"的必要条件，不是可选项。

| 时机 | 动作 |
|:--|:--|
| 实体装配 `AddComponent<SkinnedComponent>` 成功 | `Retain(skeletonHandle)` / `Retain(clip)` |
| 实体销毁 / 组件移除 / 场景卸载 | `Release(...)` + fence（沿用 `Reclaim(completedFence)` 的现有模式） |
| 装配失败回滚（`!skinnedComp.IsValid()` 分支） | 句柄置空，不 Retain |
| 剪辑切换（`SelectClip`） | 新 clip `Retain`、旧 clip `Release` |

> 注意：现在的 `Retain(handle)` 只 `refCount++`，**没有防重复**——同一句柄被 Retain 两次而只 Release 一次就漏。规则建议：**装配端"取即 Retain、弃即 Release"成对出现**，不要在拷贝构造函数里做（`std::string` 式隐式共享不适用于裸句柄）。

### 5.3 L2：绑定层的复合形态（`AnimSlotComponent`）

| 组件 | 字段 | 对应材质侧 |
|:--|:--|:--|
| `SkinnedComponent`（瘦化） | `SkeletonHandle skeletonHandle`、`D3D12_GPU_VIRTUAL_ADDRESS boneBufferAddress`、`Math::BoundingVolumeVariant localBounds`（可选） | `MeshComponent`（几何引用 + 局部包围盒） |
| `AnimSlotComponent`（新增，待需求） | `std::vector<AnimSlot> slots` | `RenderSlotComponent` |
| `AnimSlot` | `ClipHandle clip`、`float weight = 1.0f`、`float speedFactor = 1.0f`、`float timePos = 0.0f`、`bool playing = true`、`bool loop = true`、`uint32_t layerMask = 1`（预留分层遮罩） | `RenderSlot{material, subMeshRanges, shaderType}` |

设计取舍：

- **`timePos`/`playing`/`loop` 放在槽位里、不放到资产上**：它们是实例状态，一实体多槽时每槽独立。这与材质槽把 `subMeshRanges` 放槽里同构（都是"该引用在本实体上的局部参数"）。
- **`currentClip`（名字）应当消失**：名字是"给人看的"，句柄才是真值。当前 Game 端旧实现仍用它（`GameRenderPipeline.cpp:390` 的 `skin.currentClip.empty()` 判据 + `SkeletonManager::GetClipDuration(handle, currentClip)` 走 `SkeletonData::Animations` 名字表），而 Editor 走 `ClipHandle`——**两套播放路径**。收敛口径属独立议题，本文只记录。
- **是否现在就引入 `slots[]`**：若要"为分层混合留形"，引；若等真需求，则 `SkinnedComponent` 单剪辑字段即可。代价对比留到实施评审。

### 5.4 L3：派生层（`PoseCache`）

| 项 | 材质侧对应 | 动画侧职责 |
|:--|:--|:--|
| 声明缓存 | `RenderSlotCache::m_slotTable` | 实体 → 槽快照（`MarkDirty` 重建） |
| 每帧派生产物 | `RenderSlotCache::m_buckets` | 姿态缓冲段分配（`boneBufferAddress` 回填） |
| 清理语义 | `ClearBuckets()`（帧产物） vs `Clear()`（含缓存表） | 严格同构：Idle/管线不运行的帧只清派生，不清声明缓存（照抄 `RenderSlotCache.h:48-55` 的踩坑注记） |

**`boneBufferAddress` 应视为 L3 派生数据**（每帧由推进系统写入），不是绑定层资产——这是"派生不写回组件"原则的已知例外，理由是 GPU 地址必须让 Builder 读到（`SkinnedRenderItemBuilder.cpp:151-153` 已在消费）。是否改为"由 PoseCache 查询"属于可选优化，不在本轮。

---

## 六、共享边界：哪些能共享、哪些不能

| 能共享（句柄 + 去重 + refCount） | 不能共享（每实例独立） | 理由 |
|:--|:--|:--|
| `SkeletonData`（骨名/父索引/offset） | `timePos` / `playing` / `loop` / `speedFactor` | 播放状态是实例语义 |
| `AnimationClip`（**按骨架签名展开后**） | 骨骼矩阵段（`boneBufferAddress`） | 每实例每帧姿态不同 |
| `.dxmesh` 几何、材质 | 姿态采样中间结果 | 同上 |

**与规则 28（"CPU 写、GPU 执行时读"的时序陷阱）的关系**：骨骼矩阵段属于"一帧内可能被多个消费方读"的 UPLOAD 内存。当前设计是**每实体独立段**，天然满足"按消费单元分配独立副本"；若将来做"多实例共享姿态缓冲"（时间完全同步的优化），会直接触发规则 28 —— 届时应显式记录，不允许靠"用完再写"。

**顺带一条复用的边界**：`.dxmesh` 的顶点 `boneIndices` 同样隐含骨序（`AnimationAsset.md:15` 已记"顶点 boneIndices 隐含依赖骨骼序号"）。所以 §5.2 的**骨架签名机制应当同时用于 mesh↔skeleton 校验**，不只是 clip↔skeleton —— 这是同一类绑定，一次做对两处受益。

---

## 七、落地路线（每步独立可验证，当前状态：未实施）

| 步骤 | 内容 | 风险 | 为什么这个顺序 |
|:--:|:--|:--|:--|
| **S1** | clip 去重键补骨架签名 + 加载时兼容性校验（`ParseAnimFile` 已有 `matchedChannels`，上抛为签名/计数，不匹配 `Warn`） | 低 | **必须与去重同时做**（§3.3 推论 C）；单独做是修隐患，不重构 |
| **S2** | Manager 层路径去重 + 接上 `Retain/Release` 调用点 | 中（生命周期/fence） | G1/G2 一起收；先于 L2，否则"漂亮结构 + 底下漏" |
| **S3** | L2 组件分层（`AnimSlotComponent.slots[]`、`SkinnedComponent` 瘦化） | 中（改四端序列化） | 等 S1/S2 稳定 + 分层混合有真需求；改组件必然牵动 Desc/Parse/Export/装配四端 |
| **S4** | L3 `PoseCache`（可选优化） | 低 | 收益是"派生不写组件"，随时可做 |

---

## 八、未决与风险

| # | 问题 | 现状口径 |
|:--:|:--|:--|
| 1 | 骨架签名 = 骨名序 hash，还是再混入 `.bone` 内容 hash？ | 建议先骨名序 + 骨数（够拦错位），内容 hash 留待"改骨不重导 clip"需求出现 |
| 2 | 去重后句柄生命周期：场景切换/文档关闭时 `Release` 的 fence 时机 | 沿用现有 `Reclaim(completedFence)` 模式（`Editor.cpp:1083`、`GameWorld.cpp:114`） |
| 3 | Game 端 `currentClip` 名字表播放路径是否收敛到 `ClipHandle` | 独立议题。契约：**只要还用名字表，`SkeletonData::Animations` 就不能退役** |
| 4 | `AnimationManager` 的去重是否会与 `AssetManager::m_cache` 双层缓存打架 | 两层键口径必须一致（都虚拟绝对路径 + 骨架签名）；建议 **`AssetManager` 只做 IO 调度，去重单一真相在 Manager**，避免两处不一致 |
| 5 | `Timer`/多线程：去重表是否需要锁 | Manager 只在主线程/装配期访问（现状），若将来进 `BackgroundExecutor` 需重新评估 |

---

## 九、验证清单（S1/S2 落地后人工执行）

1. 同一 `.bone` 被 3 个实体引用 → `SkeletonManager::GetActiveCount()` 增加 **1**（不是 3）；
2. 同一 `.anim` + 同骨架 6 个实体 → `AnimationManager::GetActiveCount()` 增加 **1**；
3. 同一 `.anim` 配**不同骨序**的两套骨架 → 各得 1 个 clip，句柄不同，且姿态各自正确（这是 S1 的关键反例，也是唯一能证明"签名生效"的测试）；
4. 实体销毁后 `refCount` 归零、条目进入待释放队列，`GetActiveCount()` 回落；
5. 场景连续开关 10 次 → 两个 Manager 的 `GetActiveCount()` 不随次数线性增长（止住 G2 的泄漏）；
6. 编辑器保存/重载不涉及本次改动（`skinned` 块往返仍为 2026-12-05 撤回状态，见 `SceneFileAndLoading.md` §8 与 `AnimationViewport.md` §7.7.4 的状态注记）。

---

## 十、相关文档

- `AnimationAsset.md` — `.anim` 格式规范（§一「原子资产」在句柄层的口径见本文 §3.2 修正注记）
- `SkinnedAnimation.md` — 蒙皮动画 System（Advancer/状态机/GPU 骨骼缓冲）
- `AnimationViewport.md` — 资产预览（值持有 `SkinnedComponent` 的用法）
- `CharacterAsset.md` — `.character` 复合资产
- `../scene/SceneFileAndLoading.md` §8 — 编辑器序列化已知缺口（`skinned` 块状态）
- `../rendering/RenderPipelineSpecification.md` — 材质槽五层模型（本文的主要参照）
