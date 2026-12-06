# 编辑器文档模型（容器化）

> **现状（2026-12-05 文档整理，以代码为准）**：
> ① `EditorDocumentManager` 已**拆为门面 + 两个容器**：`SessionRegistry`（会话表/生命周期/每会话 World/
> 归属登记，**不认识任何编排器**）与 `DocumentOpenService`（打开排队 → 帧同步点 → 扩展名 handler 两段式分派）；
> ② `.character` 的 parse/build handler 已**下沉到 `CharacterEditor`**（含 per-request 编排器 + `m_pendingBuilds` 登记表 +
> 自己的 `EditorCharacterConstructSystem`）；③ **资产预览链路整体拆除**（编排器/handler/sink/装配入口全删，
> 待重新规划）；④ 文本 handler 与 `SelectClip` 仍留在门面；
> ⑤ **"打开文件"的规范口径（入口唯一性 / 会话 = 打开 / 会话→视口→编辑器 / R1~R8 契约）见
> [`FileOpenAndSessionRouting.md`](FileOpenAndSessionRouting.md)（2026-12-05，normative）——两者冲突时以该文为准。**
> 本文下方 P0~P3 记录仍有效，涉及 `EditorDocumentManager` 具体成员的部分以本条为准。

> 日期：2026-12-03
> 状态：📋 设计定案 + P0~P3 已落地
> 关联：`../panels/EditorPanelSystem.md`（面板体系）、`Editor.md`、`CharacterAsset.md`（`.character` 复合资产）、`../viewports/AnimationViewport.md`（动画面板历史，已退场）

---

## 一、问题的由来

改造前：`AnimationViewportPanel` 的 `GetDockZone()` 返回 **`DockZone::Center`** —— 它和主视口抢同一个 Dock 区域，
所以"主视口看不了"不是渲染 bug，而是**布局把视口换掉了**。同时 Tab 模型写死为"场景"
（`SceneTab{name, filePath, dirty, sceneId}`），属性卡只认"选中实体 → ECS 组件卡"。
本质是**面板驱动（Panel-driven）**而非**文档驱动（Document-driven）**。

## 二、设计定案

**Viewport / Outliner / Properties 都是容器，内容由"当前打开的文档"决定。**

```
DocumentManager
  Open(path) ──入队──> [帧同步点] 按扩展名查 handler → handler.parse → handler.build
                 （场景 .scene/.json：SceneEditor 注册；角色 .character：CharacterEditor 注册）
  Activate(id) ──通知──> Viewport / Outliner / Properties 各自按 DocumentKind 填充
  Close(id)    ──清理──> 移除预览实体、释放引用
```

| 容器 | Scene 文档 | Character 文档 |
|:--|:--|:--|
| **Viewport**（Center） | 现状：按 `SceneTagComponent(sceneId)` 过滤渲染 | 角色作为**预览实体**进 World，走**标准延迟管线**（G-buffer → Lighting → LDR），非专用预览器 |
| **Outliner**（Left） | 实体树 | **骨骼层级**（`SkeletonData.BoneHierarchy/BoneNames` 递归树，选中骨骼） |
| **Properties**（Right） | 选中实体的 ECS 组件卡 | **资产卡**：骨骼/材质槽数、剪辑下拉、播放/速度/循环/时间、选中骨骼信息 |

- **Tab = 文档**（场景只是其中一种 kind）；
- **双击文件 → 打开文档**（`AssetBrowser` 双击 → `DocumentManager::Open`）；
- 渲染只有一条路：预览实体与场景实体**完全同构**（`MeshComponent + RenderSlotComponent + SkinnedComponent`）。

## 三、实施记录（P0 → P3）

| 期 | 内容 | 落点 |
|:--:|:--|:--|
| **P0** | 动画面板整体停用（成员/初始化/注册/渲染 System 全部注释），主视口立刻恢复 | `Editor.h`、`Editor.cpp`、`EditorEngineSystems.cpp` |
| **P1a** | 新增 `EditorDocumentManager`（`Open/Activate/Close` + 按后缀分发）；`AssetBrowser` 双击 `.character` 交给它 | `Core/EditorDocumentManager.h/.cpp`、`Panels/AssetBrowser.h/.cpp` |
| **P1b** | 资产就绪栅栏（网格 1 + 材质 N）→ 生成**预览实体**（按 City §7.2a **按材质聚合**槽位、`shaderType=Skinned`）+ 主相机聚焦 | `EditorDocumentManager.cpp` |
| **P2a** | 大纲容器：Character 文档 → 骨骼层级树（选中骨骼） | `Panels/OutlinerPanel.cpp` |
| **P2b** | 属性卡容器：Character 文档 → 资产卡（剪辑下拉走 `SelectClip`，播放/速度/循环直接读写预览实体的 `SkinnedComponent`） | `Core/EditorLayout.cpp` |
| **P3** | 删除 `AnimationViewportPanel.h/.cpp`、`Shaders/preview_skinned.hlsl`、`Shaders/bone_lines.hlsl` 及全部残留引用 | 代码残留检查 = 0 |

### 3.1 关键实现要点（踩过的点）

1. **槽位构造必须按材质聚合**（同材质多子网格并入同一槽位）——参考 City 场景实体 `SceneConstructor §7.2a`；
   否则"槽位=子网格"会让桶/间接命令数爆炸。
2. **蒙皮网格强制 `shaderType = Skinned`**：材质 `name` 是 `"PBR/Standard"`，按材质路由会落 `opaque` 桶，
   `SkinnedRenderer` 就看不见它。
3. **材质必须走 `AssetManager::Load(.mat)`**（MaterialLoadTask 会解析纹理到 SRV 索引）；
   手搓 `ParseMaterialFile + RegisterMaterial` 会丢纹理（"材质丢失"）。同时 `materialId` 必须按**文件路径**派生，
   否则同 shader 名的多个 `.mat` 会被 `MaterialManager` 去重合并成一个（8 个 KD 材质全 `gpuIndex=0`）。
4. **相对路径一律由解析器归一化**（`SceneLoader` / `ParseCharacterFile` → 虚拟绝对 `/Content/...`），
   文档/装配层不再调用任何解析函数；各 Loader 入口用 `Core::Vfs::ResolveFromRoot` 转物理。
5. **切换文档要清理**：`Activate` 移除上一个文档的预览实体；`Close` 移除自身实体并 `RenderSlotCache::MarkDirty()`。

## 四、已知缺口（后续）

| # | 缺口 | 说明 |
|:-:|:--|:--|
| 1 | **TabBar 尚未显示资产文档** | 现在仍只显示场景 Tab；资产文档在 `DocumentManager` 里存在但没有 UI 标签（下一步：Tab 统一为文档列表） |
| 2 | 关闭入口未接 UI | `Close(id)` 已实现，但没有关闭按钮/快捷键接线 |
| 3 | 相机聚焦是固定机位 | `(0, 1.2, 3.5)` 朝 −Z；应按网格 bounds 自适应距离与朝向 |
| 4 | 骨骼 TRS 只读 | 属性卡只显示骨骼名/父索引；可编辑的 rest/pose 调整是后续（不做关键帧编辑——美术工具职责） |
| 5 | 资产文档切换多实例 | ✅ **已实现（2026-12-05）**：`SessionRegistry` 维护路径键索引，`Open` 命中已打开会话即 `Activate` 置前，不再新建（见 `FileOpenAndSessionRouting.md` R10） |

## 五点五、扩展名 → Handler（VS Code 式，2026-12-03）

### 5.5.1 模型

与 VS Code 的"打开文件 → 由扩展名选语言/编辑器"同构：

| 层 | 本引擎 | VS Code 对应 |
|:--|:--|:--|
| 打开入口 | 双击 → `EditorDocumentManager::Open(path)` | 打开文件 |
| 处理器 | `DocumentHandler{ext, kind, opener}` + `RegisterHandler()` | language / editor provider（插件注册） |
| 内容呈现 | Viewport / Outliner / Properties 三个容器按 `DocumentKind` 填内容 | 编辑器区 + 大纲 + 属性 |

- `Open()` 按扩展名查表；**无注册 → 只记一条日志并返回**（不崩、不卡占位）；
- `GetRegisteredExtensions()` 可用于 UI 提示"哪些文件能打开"；
- 内置注册：`.character` → `DocumentKind::Character`（`OpenCharacterAsset`）。

### 5.5.2 新增一种可打开格式的成本

1. 写 opener：`bool Opener(Document &doc)` —— 解析资产并填 `doc` 的句柄/路径字段
   （`doc.id / path / displayName` 已由 `Open()` 预填，且文档已登记占位，异步回调可按 id 找回）；
2. 加一行：`RegisterHandler(".xxx", DocumentKind::Xxx, Opener);`
3. 容器各加一个 `DocumentKind` 分支：Outliner 展示什么层级、Properties 展示什么卡；
4. **渲染侧零改动**：能落成 ECS 实体的格式自动复用主视口延迟管线（这就是"原子化场景"的收益）。

### 5.5.3 现状与下一步

| 格式 | 状态 |
|:--|:--|
| `.character` | ✅ 已接入（预览实体 + 骨骼大纲 + 资产卡） |
| `.scene` / `.json`（场景） | ✅ 经统一入口（2026-12-05）：`SceneEditor` 注册 parse/build handler（R9）<br>🟡 **2026-12-06 进展**：装配 / 环境交付 / 激活判据均已收口（§7.4 缺口 1、2 已修，"粗筛只入 1 条"结论已撤回）；**仅剩"首屏无内容"一项待定论** —— 块成员 → `m_slotTable` → `m_blockExpanded` → 桶这一跳待诊断日志确认 |
| `.dxmesh` / `.mat` / 纹理 | 预览链路已于 2026-12-05 整体拆除：当前**无 handler**，双击只记一条日志，待重新规划 |
| 文本 / 脚本（`Kind=Text`） | **未实现**：Outliner 可显示结构、Properties 只读文本 —— "任意资源预览"的下一步 |

### 5.5.4 崩溃守卫（同批修复，2026-12-03）

预览实体在文档切换/关闭时被销毁，而 `RenderSlotCache` 的桶里可能还留着它的 `Entry*` →
构建器对已销毁实体 `TryGetComponent` 会踩 EnTT 断言/悬垂缓存指针（实测崩在
`SkinnedRenderItemBuilder::BuildTyped`）。已加两道守卫：

- `RenderSlotCache::Dispatch`：分发前 `registry.IsValid(entry.entity)` 过滤；
- 各构建器桶循环（Skinned ×2 / Opaque Count / Billboard）：`!entryPtr || !registry.IsValid(entryPtr->entity)` 直接跳过；
- 两条无 `registry` 的缓存指针路径（Opaque Indirect / Shadow）由 Dispatch 侧守卫覆盖。

## 四点五、管线开关与上下文画像（2026-12-03，**已修正为全局开关**）

**核心诉求：隔离。没有打开文档，主视口管线就不运行。**

### 4.5.0 ⚠️ 教训：不要做"逐相位门控"（强相位）

早期实现是给 `RenderContextProfile.passMask` 逐相位关闸、并在 `FrameDriver::ExecuteRenderPhase` 里
`return` 跳过被禁用的阶段。**这是错误方向**，实测代价：

```
系统照常 Acquire 分配器 + 录制 + Submit
        ↓  （FrameDriver 因 passMask 跳过执行，命令列表永不提交）
分配器被池回收 → 下一帧 Reset
        ↓
#541 COMMAND_ALLOCATOR_RESET（command allocator was reset after the command list was recorded）
        ↓
#921 OBJECT_DELETED_WHILE_STILL_IN_USE（WindowFrameResources_SceneColor/DepthStencil/GBuffer*、
     Bloom_Chain、TAA_History*、EditorViewport_HdrLdrOutput）
        ↓
ID3D12Device::RemoveDevice (DXGI_ERROR_INVALID_CALL)
        ↓
#907 EXECUTECOMMANDLISTS_WRONGSWAPCHAINBUFFERREFERENCE / 大量 _com_error  ← 全是后果噪声
```

两条被推翻的做法（**不要再写**）：

| 错误做法 | 后果 |
|:--|:--|
| 在 `TaskGraphBuilder` 里跳过被禁用相位的**整个 system** | 模块不执行（模块里的非渲染逻辑也丢了） |
| 在 `ExecuteRenderPhase` 里按掩码跳过阶段 | 录制了却不提交 → 分配器/资源生命周期断裂（上面那条链） |

### 4.5.0-b ⚠️ 教训二：文档打开必须走帧同步点（2026-12-04）

双击来自 ImGui（**UI 渲染相位**）。若在那一瞬间就解析资产、注册材质、创建实体、建 GPU 资源，
会与仍在执行的命令列表冲突 —— 实测日志时间线：

```
00:02:59.573  [AssetBrowser] Character document double-clicked
00:02:59.595  [SceneConstructor][Character] 构建已提交 + RegisterMaterial
00:02:59.60x  [HzbManager] build chain ×2 / [Bloom] chain created / [TAA] history created   ← 同一帧中途建 GPU 资源
00:02:59.615  [SceneConstructor][Character] built → [Document][ECS] entity created
00:02:59.626  [SkinnedDraw] DrawGBuffer 已发出 items=8
00:03:00.134  [GridManager] GridCB Map failed: hr=0x887A0005   ← 设备已移除（后果）
```

**修法（已实施）**：`EditorDocumentManager::Open()` 只**入队**，真正的解析/装配在
`ProcessPendingOpens()` 里执行，而它由 Editor 的 Immediate 回调在**帧首**调用
（`FrameDriver` 中 `ExecuteImmediate()` 位于 `markStage(3)`，早于 EarlyUpdate/Update/PreRender/各渲染相位，
也早于 `ExecuteSceneDataUpload()` 的材质上传）。

**同时修掉的重复注册**：骨架/剪辑句柄经 `CompositeAssetBuildRequest.skeletonHandle / clipHandle` 传给 builder，
builder 有效则复用 —— 否则日志会出现同一骨架 `index=0` 与 `index=1` 两次注册。



- `FrameDriver::SetRenderPipelineActive(bool)` / `IsRenderPipelineActive()`（默认 `true`，零回归）；
- **阶段照常执行**（`ExecuteRenderPhase` 不再按掩码 return），桶自然为空；
- 各渲染系统在 **Acquire 之前**自己早退（模块照常执行，只是不录制不提交）：
  ```cpp
  if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive())
      return;
  ```
  已落地 18 处：Opaque / Lighting / Transparent×2（水·雨）/ Billboard / TAA×2（AE·TAA）/
  LdrProcess×2（Bloom·Tonemap）/ HZB_Build / SSAO / SSR / Dispatch（GPU 剔除）/ PrePass×2（阴影·视口清屏）/
  DerivedCollect（交换链清屏）/ PostProcess×2（天空盒·线框）。
- Editor 每帧（Immediate 回调）算 `hasContent = 场景 Tab 非空 || 资产文档非空` → 设开关。

### 4.5.2 `RenderContext` 现在只承载"剔除/阴影画像"

| 上下文 | 触发 | 剔除 | 阴影 | 用途 |
|:--|:--|:--:|:--:|:--|
| `Preview` | 活跃文档是 `Character` | ❌ | ❌ | 资产预览：无剔除、无阴影（配合无剔除直绘通路） |
| `EditorScene` / `Game` | 其余 | ✅ | ✅ | 全开（保持既有行为） |
| `Idle` | —— | ❌ | ❌ | **已不再用于关 PASS**（历史保留；"不运行"改由全局开关表达） |

> 影子/HZB 的"自持资源释放前 GPU 同步"本轮只做了 HZB（`HzbManager::ReleaseChainResources` 释放前
> `CommandManager::Flush`）；阴影侧按用户指示**暂不深入**（`LightManager::ReleaseShadowMap` 已带
> `completedFence` 参数，属既有 fence 感知路径）。

### 4.5.3 world 最低处理要求


| 项 | 实现 |
|:--|:--|
| **实体** | 打开可 ECS 化的文件 → 落成实体丢进 World（`Mesh + RenderSlot(skinned) + Skinned`） |
| **相机** | 预览实体生成后 `EditorCameraSystem::FocusOnEntity(entity)` 自动 Frame 到内容（按包围盒自适应距离）；基本操作仍由相机系统的 RMB 输入驱动（hover 由 `EditorLayout::DrawViewport` 无条件设置） |
| **环境** | `Editor::EnsureDefaultEnvironment()`：ambient 为 0 时补 `{0.25,0.25,0.35,1}`（与默认场景一致），避免黑屏/不稳 |

### 4.5.4 上下文化后处理（都走"全局开关 + 系统内早退"，不再靠掩码）

| 系统 | 上下文策略 |
|:--|:--|
| **水**（`EditorWaterRenderSystem`，`RenderPhase::Transparent`） | 系统开头按 `IsRenderPipelineActive()` 早退；`Preview` 上下文下即使管线开着也因无剔除/无阴影而保持轻量 |
| **雾**（Lighting 内采样 `FogManager` 参数） | 资产文档激活时**临时关闭**（`GetMutableParams().enabled=false`），回到场景文档时**恢复原值**（非破坏性） |
| 阴影 / SSAO / SSR / TAA / FSR / GPU 剔除 | 同样在各自系统开头按全局开关早退；`Preview` 画像不含剔除与阴影 |

### 4.5.5 验证清单（本轮）

1. **启动未打开任何文档**：全局开关为 false → 各渲染系统早退（不录制不提交），RenderDoc 里**没有视口 Pass 命令**，ImGui 仍正常渲染；
2. 双击 `KD-03.character` → 开关打开 + 上下文切 Preview：日志出现 `handler registered` / `readiness fence armed` /
   `mesh OK` / `material[i] OK` / `fence reached 0 → spawn preview` → 主视口出现角色并自动对焦；
3. 角色可被相机操作（RMB 旋转 + WASD），基本交互正常；
4. 打开一个场景文件 → 上下文切 EditorScene：阴影/剔除/雾/水恢复（雾的开关值回到打开文档前的状态）；
5. 关闭文档回到无文档态 → 开关关闭，**不再出现 #541/#921/#907**（命令列表既不录制也不提交，分配器生命周期完整）。


## 五点六、World Builder：`BuildFromDescription` 路由（2026-12-03）

### 5.6.1 模型

`SceneConstructor` 重新定位为 **World Builder**：所有"复合资产 → ECS 实体"的装配都从
`BuildFromDescription(request)` 进，内部按 `CompositeAssetKind` 路由：

| kind | 处理器 | 产物 |
|:--|:--|:--|
| `Scene` | 既有 `LoadScene`（**零回归**） | 场景全部实体 / 环境 / 依赖 |
| `Character` | `BuildCharacter`（P2 新增） | 1 个实体：`MeshComponent` + `RenderSlotComponent`(按材质聚合, `ShaderType::Skinned`) + `SkinnedComponent` |

非渲染资产（脚本 / JSON 状态机）**不进** World Builder：它们是文档侧的"查看器路线"（见 5.6.4），不产实体。

### 5.6.2 职责边界

| 层 | 负责 | 不负责 |
|:--|:--|:--|
| `EditorDocumentManager` | 打开什么文档、选路线、打 `SceneTagComponent`（归属/可见性）、相机 Frame | **不装配实体、不注册材质** |
| World Builder（`SceneConstructor`） | 材质注册（`ParseMaterialFile` → 纹理 SRV → `RegisterMaterial`）、网格/纹理异步加载与栅栏、槽位聚合、Skinned | 不碰文档/Tab/UI/渲染上下文 |

### 5.6.3 关键收益

- **材质只剩一条路**：不再经 `MaterialLoadTask`（那条路只解析参数、不解析纹理 → 材质无贴图），
  因此 `[MaterialLoadTask] RegisterMaterial` 日志不再出现；
- **装配只剩一份**：`EditorDocumentManager` 的手搓装配已退役（保留定义仅供旧调用点过渡，不得新增调用）；
- **归属清晰**：`Document.previewEntities` 持有该文档构建出的**全部**实体，关文档/切文档批量卸载；
  `SceneTagComponent.sceneId` 每帧同步到当前 `GetActiveSceneId()`（旧 tab-id 会把实体整条滤掉）。

### 5.6.4 P4：非渲染文档路线（2026-12-03 已实施）

脚本 / JSON 状态机 / 配置这类**不依赖渲染**的资产：`DocumentKind::Text` → **不调用 World Builder**（不产实体）。

| 环节 | 实现 |
|:--|:--|
| 打开 | `Open()` 按扩展名路由到 `OpenTextAsset`（注册 `.txt/.hlsl/.md/.cs/.ini/.log`）；只读装载上限 512KB，超出标记 `textTruncated` |
| 大纲容器 | 显示"文档结构"信息：类型（只读）、行数、字符数、路径、截断提示 |
| 属性卡容器 | 只读文本区（`BeginChild` + `TextUnformatted`），无实体组件卡 |
| 渲染 | 不产实体 → 不进桶、不绘制；ImGui 外壳不受影响 |

新增非渲染格式 = 在 `Initialize()` 的文本扩展名表里加一项（或注册自己的 opener），容器侧无需改动。

### 5.6.5 装配位置归一：走场景同一条 ECS 创建路径（2026-12-04 已实施）

三处改动（一次性完成，缺一即预览失效）：

| # | 改动 | 落点 |
|:-:|:--|:--|
| 1 | `SceneConstructData` 增 `ownerDocumentId`；`SceneConstructor` 用 `m_ownerDocumentId` 记录本次构建归属，存入 SharedDataStore 前回填 | `SceneConstructor.h/.cpp` |
| 2 | `OnSceneConstructReady` 增**归属文档分支**：`ownerDocumentId != 0` 时既不要求匹配场景 Tab，也不碰场景环境；用 `ConstructEntity` 建实体 + 打 `SceneTagComponent(当前 activeSceneId)`，再经 `m_onDocEntitiesBuilt` 回报 | `EditorSceneManager.h/.cpp` |
| 3 | `BuildFromDescription(Character)` → **合成 1 实体 `SceneDescription`**（依赖 mesh/texture + 内联 `MaterialDesc` + `skinned` 段）→ `LoadScene`，于是依赖批加载、材质注册（含纹理 SRV）、`ConstructEntity` 全部复用；实体由构造系统回报到 `EditorDocumentManager::OnEntitiesBuilt` | `SceneConstructor.cpp`、`EditorDocumentManager`、`Editor.cpp` |

数据流（角色与场景完全一致）：

```
文档打开(入队) → 帧首 ProcessPendingOpens → BuildFromDescription(Character)
   → 合成 SceneDescription → LoadScene(依赖批 + 材质注册)
   → OnSceneReady → GeneratorTaskCompleteEvent → EditorSceneConstructSystem
   → OnSceneConstructReady(ownerDocumentId != 0 分支) → ConstructEntity + SceneTag
   → m_onDocEntitiesBuilt → DocumentManager::OnEntitiesBuilt（归属登记 + MarkDirty + 相机聚焦）
```

退役代码：`SceneConstructor::BuildCharacterDirect` 与 `EditorDocumentManager::SpawnPreviewEntity`
已用 `#if 0` 停用（不参与编译），物理删除随下一轮重构一并做。

### 5.6.6 后续重构清单（用户定案方向）

1. **多 Tab / 多 ECS**：文档级构建需要独立的构造上下文（当前 `SceneConstructor` 的单份状态 `m_desc/m_batch/材质表` 会与场景加载互斥）；
2. **`SceneConstructor` 与环境解耦**：把"场景环境（skybox/环境光/雾/水/天气）"从构造器里抽成独立的环境层/描述段，构造器只消费"要渲染的实体描述"；
3. **扩展为通用复合资产构建器**：不止环境/场景，`Character`/`Terrain`/`ParticleSystem` 等复合资产都通过 `CompositeAssetKind` + `BuildFromDescription` 路由；
4. 上述完成后，文档侧只剩"选路线 + 归属 + 相机 + 上下文"，渲染侧零特例。

## 五、验证清单

1. **主视口恢复**：启动后 Center 是 3D 视口（不再被动画面板占用）；
2. **双击打开**：`AssetBrowser` 里双击 `KD-03.character` → 日志出现
   `[Document] opened character: …`、`preview entity spawned: … slots=8 clipValid=1`；
3. **主视口可见角色**：相机自动对准，角色按 `stand` 播放（8 个部件颜色/贴图各异）；
4. **大纲容器**：大纲切换为"Skeleton Hierarchy"，15 根骨骼层级正确、可选中；
5. **属性卡容器**：右侧显示资产卡（Bones/Material slots/Clip 下拉/Play/Speed/Loop/Time）；切换剪辑立即生效；
6. **切文档清理**：打开第二个 `.character`（或关闭）→ 旧预览实体被移除，视口只留当前文档；
7. RenderDoc：主视口 Opaque 阶段有 `SkinnedRenderer` 的 draw；**不存在**任何"动画面板专用 RT"。

---

> **2026-12-04 注记（新增，不改动上文验收清单）**：跨阶段问题链（物理接入 → 剔除 → 文档化/容器化 → 渲染管线 → 资产管线 → 动画数据源）已汇总到
> `Docs/bugs/Recap_PhysicsToAnimationDisplay_20261204.md`。与本文件直接相关的几条：
>
> 1. **文档打开必须走帧首同步点**：`Open()` 只入队 → `ProcessPendingOpens()`（Editor Immediate，早于 EarlyUpdate/Update/PreRender/材质上传）→ `OpenImmediate()`；在 UI 相位里创建渲染资源会导致设备移除（0x887A0005）；
> 2. **视图层不见 ECS 类型**：`OnEntitiesBuilt(uint64_t, const std::vector<uint64_t>&)`，文档层只持有句柄；
> 3. **强相位门控被否决**：改为全局管线开关 + 各 system 内早退（双条件），帧驱动器不做门控；
> 4. **资产加载交给资产管线**：`.character` 走 `AssetManager::Load` → `CharacterLoader` → `CharacterData`，World Builder 只做 ECS 装配（细节见 `CharacterAsset.md` §11）；
> 5. **预览相机为轨道模式**：右键拖拽旋转、滚轮缩放、聚焦不再覆盖用户缩放、轨道模式下禁用 WASD（`EditorCameraSystem`）。

---

## 六、文件打开管线：现状痛点与目标模型（2026-12-04）

> **状态：记录 + 讨论中，未实施。** 本节只固定现状与方向，不含已定案的改动计划。
> 行号基于 2026-12-04 HEAD 快照，后续改动请以代码为准重新核对。
> 起因：新旧代码混合（`ConstructEntity` 路径与 `BuildCharacterViaScene` 手搓路径并存），
> 导致"打开一个文件"的行为需要同时理解 5 张后缀表和 2 条调用链，重构受阻。

### 6.1 现状：一次双击被 5 张后缀表同时解释

> **状态（2026-12-05，以代码为准）**：以下"分裂"分析已成为**历史** —— 双击入口已统一
> （`EditorAssetManager::OnFileDoubleClick` 只剩 `m_onOpenDocument(filePath)`），后缀裁决只存在于
> `DocumentOpenService` 的 handler 表一处；`.scene`/`.json` 由 `SceneEditor` 注册，`.character` 由
> `CharacterEditor` 注册。下表保留为设计沿革记录。

| # | 分发点 | 键 | 值 | 位置 |
|:-:|:--|:--|:--|:--|
| ① | `EditorAssetManager::OnFileDoubleClick` 的 if-else 链 | ext | 内联行为（打开文档 / 切换场景 / 建预览 / 不支持） | `AssetBrowser.cpp:655-716` |
| ② | `EditorDocumentManager::m_handlers` | ext | `{DocumentKind, opener}` | `EditorDocumentManager.cpp:58-63` |
| ③ | `AssetManager::m_loaders`（`InferType` 支持 `.scene.json` 剥壳成 `.scene`） | ext | `{AssetType, LoaderFunc}` | `AssetManager.cpp:54`、`:79` |
| ④ | `FileIconProvider` 的扩展名映射 | ext | 图标 | 见项目规则 19 |
| ⑤ | `PreviewManager::AcquirePreview(PreviewType)` + `renderMode` | 资产种类 | 预览上下文 | `AssetBrowser.cpp:739`、`:767` |

两个直接后果：

- **同一后缀在 ①②④⑤ 各有一份语义**：新增一种可打开格式要改多处，漏一处即"能打开但没图标 / 没预览 / 不能加载"。
- **`.scene` 不在 ③ 里 —— 这不是缺陷**：`AssetManager` 的 loader 表是**原子资产路由表**
  （不变式：一个 loader 项 ⟺ 一个 `*LoadTask`，见 §6.5.1），复合资产（单文件内含多文件引用）本就不该在内。
  场景走"解析 desc → 依赖清单 → 批量下原子层"的复合层路径，分层是对的；
  代价只是双击处缺少 `cpuWork` 载体（**可选优化，非分层错误**）。
- **真正的违例是反过来的：`.character` 在 ③ 里**。`Engine/Background/` 并**没有** `CharacterLoadTask`，
  `CharacterLoader` 自己在 loader 里干了"解析 + 骨架装载 + 内联材质注册 + 依赖计数"（见 §6.4 P5）。

### 6.2 两条链路（现状）

`.character`（有帧首队列，但装配手搓）：

```
[UI 相位] OnFileDoubleClick ext==".character"           AssetBrowser.cpp:667
  └─ m_onOpenDocument → EditorDocumentManager::Open      :103
       仅 ext 查表 + 去重 + m_pendingOpens.push_back      :118   ← 唯一做对"延后"的地方
[帧首] Editor.cpp:731 ProcessPendingOpens → OpenImmediate :218
  ├─ ParseCharacterFile ← 第 1 次解析                     :291
  ├─ SkeletonManager / AnimationManager 同步加载
  ├─ 组 CompositeAssetBuildRequest{kind=Character, ownerDocumentId}
  └─ AssetManager::Load(.character) → CharacterLoader
        └─ ParseCharacterFile ← 第 2 次解析同一文件        CharacterLoader.cpp:33
[帧首·下次 Tick] BackgroundExecutor::Tick（Editor.cpp:1029）
  └─ BuildFromDescription → BuildCharacterViaScene        SceneConstructor.cpp:489→:316
       ├─ UploadMaterialBuffer(nullptr,...) 异步、不挂钩
       ├─ 手搓 CreateEntity + AddComponent ×4
       └─ request.onBuilt(true,{entity}) → 打 SceneTag / MarkDirty / 聚焦相机
```

`.scene.json`（无帧首队列，解析在 UI 相位）：

```
[UI 相位] OnFileDoubleClick（同一函数，第 680 行）
  ├─ m_onSwitchScene("", path) → EditorSceneManager::SwitchScene（建 Tab）
  ├─ SceneLoader::LoadFromFile ← 静态直调，整份 JSON 在主线程解析
  └─ m_sceneCtor.LoadScene(...) ← 仍在 UI 相位提交依赖批
[后台] 依赖批（工作线程 2 个，Bootstrap.cpp:556）
[帧首] OnDependenciesLoaded（主线程全量）→ 材质注册 → UploadMaterialBuffer（挂 barrier）
       → OnSceneReady → PostEvent(GeneratorTaskCompleteEvent)
[FrameDriver::Tick · EarlyUpdate] EditorSceneConstructSystem
       → OnSceneConstructReady → 按文件路径匹配 Tab（不匹配即丢弃全部实体）
       → ConstructEntity
```

### 6.3 解析当前处在调用链的三个不同深度

```
                ┌─ 静态直调（唯一绕过 loader 路由）：.scene / .scene.json
                │    AssetBrowser.cpp:696 → SceneLoader::LoadFromFile   ← UI 相位
文件系统 ────────┼─ AssetManager::Load → 后缀路由 → Loader 内部解析
                │    .character → CharacterLoader.cpp:33 ParseCharacterFile
                │    .mat      → MaterialLoader   .dxmesh → MeshLoader（二进制）
                └─ 编辑器侧"预解析"（与 loader 重复）：.character
                     EditorDocumentManager.cpp:291 ParseCharacterFile
```

关键判断（2026-12-04 用户定案）：**解析的终点就是原子资产**。原子层（`Mesh/Texture/Material/Skeleton`
的 loader + 各自 `*LoadTask`）处理的是最底层、单文件 → 单句柄的转换；复合资产（单文件内含多文件引用）
属于另一个尚未成型的层。因此：

- 解析器本身（`SceneLoader::Parse*` / `ParseCharacterFile`）是纯函数、无 D3D 依赖，**线程无关**
  （`AssetPipeline.md`："纯 CPU 同步操作，在任意线程可调用"）；
- 要判的不是"解析放在哪个类里"，而是**产出是不是单一句柄**、**是否落在 `cpuWork`（后台线程）**；
- **多层嵌套/复合引用复合的情况今天还不存在**，所以复合层只需一层（复合 → 原子清单），
  计数聚合（`AssetBatch`）已足够，不需要任务图（`AssetPipeline.md` 已定案）。

### 6.4 痛点清单

| # | 痛点 | 位置 | 后果 |
|:-:|:--|:--|:--|
| **P1** | 后缀语义散布 5 处（见 6.1） | — | 新格式全链路排查 |
| **P2** | "Document" 吞掉"文件"概念：Tab 载体本应是文件，于是音乐/脚本必须伪装成 `DocumentKind::Text` | `EditorDocumentManager.cpp:61` | 非渲染资产永远要伪造类型 |
| **P3** | 双击方法内部分裂：`.character` 走文档管线、`.scene` 走场景管线，连同步点都不同 | `AssetBrowser.cpp:667` vs `:680` | 用户感知为"两种打开方式" |
| **P4** | `m_onOpenDocument` 是概念缝合产物：它隐藏的是"文件→文档"，而真正该隐藏的是"后缀→处理器"，结果一次双击过两个回调层 | `AssetBrowser.h:70`、`Editor.cpp:558` | 回调层冗余 |
| **P5** | **复合资产越层**：`CharacterLoader` 无对应 `*LoadTask`，在 loader 内做解析 + 骨架装载 + 内联材质注册 + 依赖计数，破了「一个 loader 项 ⟺ 一个 `*LoadTask`」不变式；且解析/注册跑在**调用线程**而非 `cpuWork` | `CharacterLoader.cpp:33`（解析）、`:51-65`（骨架）、`:73-109`（内联材质）、`:113-147`（依赖计数）；`Engine/Background/` 无 `CharacterLoadTask` | `AssetManager` 不再是纯原子层；双击/帧首主线程付全额解析成本；同管线两种线程行为（`.mat/.dxmesh/.dds` 都在 cpuWork） |
| **P6** | 同一 `.character` 解析两次（文档侧 + loader 侧） | `EditorDocumentManager.cpp:291` + `CharacterLoader.cpp:33` | **P5 的派生症状**：解析位置未定 → 文档侧只能再解析一次去填 `Document` 字段 |
| **P7** | 两条装配路径：`ConstructEntity` vs `BuildCharacterViaScene` 手搓 | `SceneConstructor.cpp:1492` vs `:343-385` | 新组件永远改两处 |
| **P8** | 回报入口分叉：`request.onBuilt` 与 `m_onDocEntitiesBuilt`；默认方向光只在后者建 | `EditorDocumentManager.cpp:369-402` vs `:150-192` | 走哪条分支决定"有没有灯" |
| **P9** | `SceneConstructor` 是单份状态的伪服务（`m_desc/m_batch/m_loading`），且 Editor 持有两个实例 | `SceneConstructor.cpp:499-507`、`Editor.h:112` | 多文档并发时后一个静默失败 |
| **P10** | 主线程 burst：解析、`OnDependenciesLoaded`（逐材质注册）、`ConstructEntity` 全量、八叉树重建都在单帧同步完成，工作线程仅 2 个 | 见 `AssetPipeline.md` | 大场景"结束瞬间冻住" |

### 6.5 目标模型：原子层 / 复合层 / 编辑器层

#### 6.5.1 判据（不变式）

> **一个 loader 项 ⟺ 一个 `*LoadTask`。loader 只是薄包装（路由 + 缓存 + 回调包装），不承载业务逻辑。**
> **原子 = 输入单文件、输出单个句柄。**

现网 4 个 loader 全部符合这条（2026-12-04 逐行核对）：

| loader | 实现形态 | 实际工作在哪 | 产出 |
|:--|:--|:--|:--|
| `TextureLoader.cpp:37-58` | cache → `TextureLoadTask::Create` → 包 onComplete → `SubmitLoadTask` | `TextureLoadTask`（**GPU 操作在此，loader 不碰**） | `TextureHandle` |
| `SkeletonLoader.cpp:18-48` | 同构，`SkeletonLoadTask::Create` | `SkeletonLoadTask`（cpuWork 解析 `.bone`） | `SkeletonHandle` |
| `MaterialLoader.cpp:17-44` | 同构，`MaterialLoadTask::Create` | `MaterialLoadTask`（cpuWork 解析 `.mat`） | `MaterialHandle` |
| `MeshLoader.cpp` | 同构，`MeshLoadTask::Create` | `MeshLoadTask`（读二进制 + VB/IB 上传） | `GeometryHandle` |
| **`CharacterLoader`** | ❌ **无对应 `*LoadTask`** | 自己解析 + 骨架 + 材质 + 依赖计数 | 依赖清单 + 句柄聚合（**不是原子**） |

配套事实：`AssetPipeline.md` 把管线终点定义为"输出 `AssetResult`（GPU 句柄）"，
`:37` 明确解析器"纯 CPU 同步操作，在任意线程可调用"。所以 **`AssetManager::m_loaders` 的性质是"原子资产路由表"**。
`.terrain` / `.anim` 有 `*LoadTask` 却没进表 —— 那是**表要补全**，与**越层**是两件事（见 §6.9）。

结论：`TextureLoader` 这类"包装层"是**正当**的（省事的路由抽象，业务落在 `TextureLoadTask`）；
`CharacterLoader` 不同 —— 它没有 LoadTask 承接，业务就堆在了包装层里。

#### 6.5.2 三层

| 层 | 输入 → 输出 | 现状 | 归属 |
|:--|:--|:--|:--|
| **L0 原子层** | 单文件 → **单句柄** | ✅ `Mesh/Texture/Material/Skeleton` + 各自 `*LoadTask` | `AssetManager::m_loaders`（**保留**） |
| **L1 复合层** | 单文件（内含多文件引用）→ **Desc + 依赖清单** → 批量下 L0 → 装配 | 场景 ✅ 已成型（`SceneLoader` 解析 + `SceneConstructor::LoadScene` 编排）；角色 ❌ 卡在 L0/L1 之间 | 尚无注册表（`SceneLoader` 直调 + 构造器编排） |
| **L2 编辑器层** | 文件 → Tab + 视图/预览种类 | ❌ 散布 5 处（§6.1） | 应合并为一张 `FileTypeRegistry` |

L1 的形态（`.scene` 已经是这个形状，只是没抽象成注册项）：

```
复合文件 → parse（纯 CPU，可后台）→ Desc（含依赖清单）
        → 编排：逐依赖 AssetManager::Load（下 L0）+ 计数聚合（AssetBatch）
        → 全齐 → 装配（ECS / 播放器 / 文本视图）
```

`.character` 的正确归宿就是 L1：`ParseCharacterFile` → 合成 `SceneDescription` → `SceneConstructor::LoadScene`
（这条实现**已经存在**于 `SceneConstructor.cpp:405-485`，只是被 `characterData` 快路径旁路掉了）。

#### 6.5.3 大型引擎对照

| 引擎 | 解析器归属 | 跑在哪 | 复合/嵌套如何表达 |
|:--|:--|:--|:--|
| UE | `UFactory::FactoryCreateFile` / `UAssetManager` | Async Loading Thread（`FAsyncPackage`） | 异步包**递归**装载依赖，主线程收成品 |
| Unity | `ScriptedImporter.OnImportAsset` | 导入 worker 线程（要求线程安全） | 导入队列递归收集依赖 |
| Godot | `ResourceFormatLoader::load()` | `ThreadLoad` / 后台 | `PackedScene` 引用计数递归加载 |
| Blender | `FileHandler`（RNA 注册） | 主线程为主，重活下放任务 | 依赖在 IO 层解析 |
| VS Code | `CustomEditorProvider` / `DocumentRegistry`（glob） | 扩展宿主线程 | virtual document |

共同点只有一句：**解析属于装载管线，不搬到管线外；区别只在"哪个线程跑"和"依赖怎么表达"。**
本项目已定案选"计数聚合"（`AssetPipeline.md`），与 UE/Unity 同一路线。

#### 6.5.4 编辑器层（L2）目标结构

共同点 5 条（这是要抄的部分）：

1. 文件本身是纯数据（`FileRef`），不带编辑器语义；
2. 一张 `FileTypeRegistry`：ext → descriptor，**后缀在编辑器层只出现一次**；
3. 一个统一入口 `OpenFile(FileRef)`，双击处没有后缀 if 链；
4. descriptor 按**能力**分段，不按后缀分支；"下 L1"只是其中一格能力；
5. "需不需要渲染预览"是 descriptor 的**属性**（category），不是后缀特判。

```
             ┌─────────────────────────────────────────┐
双击/拖入/菜单│ FileRef { path, ext, size, isDir, ... } │  ← 纯数据
             └───────────────┬─────────────────────────┘
                             ↓
             ┌─────────────────────────────────────────┐
             │ FileTypeRegistry::Find(ext)             │  ← L2 唯一后缀表
             │  未注册 → DefaultHandler（文本/十六进制）│  ← 绝不静默 return
             └───────────────┬─────────────────────────┘
                             ↓
             ┌─────────────────────────────────────────┐
             │ EditorWorkspace::OpenTab(FileRef)       │  ← 唯一"打开"入口
             └───────────────┬─────────────────────────┘
                             ↓
  ┌──────────────────────────┴────────────────────────────┐
  │ FileTypeDescriptor                                     │
  │  ├ category : Rendered | Previewable | Textual | Media | Op
  │  ├ icon / color / displayName                          │
  │  ├ open(FileRef)    → 下 L1（Rendered）/ 文本视图 / 播放器
  │  └ preview(FileRef) → 缩略图 / RT（可选；原子资产可直接下 L0）
  └────────────────────────────────────────────────────────┘
```

L2 不重复实现加载：`Rendered` 类最终仍落到 **L1（复合解析 + 编排）** 或 **L0（原子句柄）**。

### 6.6 与既有概念的关系（逐条结论）

| 判断 | 结论 | 落点 |
|:--|:--|:--|
| `m_onOpenDocument` 多余 | 成立。应由 `OnOpenFile(FileRef)` 取代，AssetBrowser **不认识任何后缀** | `AssetBrowser.cpp:667-716` 整段 if-else 收敛为一次转发 |
| 双击方法造成割裂 | 成立。割裂的本质是它兼任了 Registry | 同上 |
| 定义"表达文件的结构"没问题 | 成立。问题不在 `FileRef`，在承载它的对象叫 Document 且绑死 ECS 预览 | `DocumentKind` 降级为 descriptor 的 category |
| "需要渲染预览的"设为一类 | 成立。`category == Rendered` 的处理器共享同一条 `parse → LoadScene → ConstructEntity` 链 | 差异只在 JSON schema |
| 后缀差异 = JSON 内部是哪种 ECS 组件映射 | 成立。所以 `.scene/.character/.prefab` 只是不同 schema → 同一个 `SceneDescription` | 现有 `CompositeAssetKind` 应退役 |
| 按早期文档"后缀对应构建器" | 成立且更彻底：后缀指向**处理器**，构建器只是处理器的一个能力槽 | — |

### 6.7 待定项（**未定案，勿据此实施**）

1. **解析是否下放后台线程** —— 收益未量化、影响未核实。用户 2026-12-04 意见：
   "不确定放到后台线程会造成什么影响，且收益并不大"。
   - 前提：先用现成日志时间戳夹出各段占比，再决定要不要动：
     - `Batch onAllComplete fired -> OnDependenciesLoaded`（`SceneConstructor.cpp:621`）
       → `MatBuf onComplete`（`:1385`）= `OnDependenciesLoaded` 主线程耗时；
     - `MatBuf onComplete` → `Scene hash computed`（`EditorSceneManager.cpp:1467`）
       或 `文档级构建完成`（`:1125`）= 全量装配耗时。
   - 未核实的风险点（若真要做，须逐条确认）：`SceneLoader` 出错走
     `ErrorReporter::Fatal`（`SceneLoader.cpp:13/19`），worker 线程上调用 Fatal 的行为未知；
     `ParseMaterialFile` / `ParseCharacterFile` 是否触碰 `MaterialManager` / `DescriptorHeap`
     等单例；`Core::Vfs` 挂载表只在 bootstrap 写一次、之后只读（读路径持 shared_lock），worker 线程安全。
2. **装配能否分帧** —— 分帧会破坏"实体集合原子性"（当前一帧内建完，渲染/剔除首见即完整）。
   三条路：A 装配期打 `PendingTag` 全消费点过滤（可复用于多文档隔离）/ B 建到独立 World 整体切换
   （`SceneWorldIsolation.md` 已试过并当场回退，需分阶段）/ C 不动装配，只挪解析与材质注册。
3. **复合层（L1）是否抽象成注册表** —— 现状是"`SceneLoader` 直调 + `SceneConstructor` 编排"。选项：
   A 保持直调（零改动，但 L2 必须知道 `.scene` 怎么解析）；B 建 `CompositeParserRegistry`
   （ext → parse 函数，产出统一 `Desc`，编排仍归构造器）。与 L2 的 `FileTypeRegistry` 是否合并待定。
4. **worker 线程派发子任务必须回主线程** —— `AssetManager::m_cache` / `m_activeBatches` 当前无锁
   （`AssetManager.cpp:300-320`），`cpuWork`（worker 线程）里不能直接调 `AssetManager::Load`；
   `BackgroundExecutor::DeferToMainThread`（`:348`）是现成出口。若把解析搬进 `cpuWork`，这条必须先定。

### 6.8 落地顺序（仅方向，未立项）

| 刀 | 内容 | 风险 | 消除 |
|:-:|:--|:--|:--|
| 1 | **`CharacterLoader` 拆除**：解析归 L1（`ParseCharacterFile` → 合成 `SceneDescription`，复用 `SceneConstructor.cpp:405-485` 已有逻辑）；骨架/材质改走 L0（`AssetManager::Load(".bone"/".mat")`）；装配走 `LoadScene → ConstructEntity` | 中 | P5/P6/P7/P8 |
| 2 | **编辑器层 5 表合 1**：`FileTypeRegistry` + `FileRef`，`OnFileDoubleClick` 收敛为 `OnOpenFile(FileRef)`；`category` 替代 `DocumentKind` | 中 | P1/P2/P3/P4 |
| 3 | **装配归一**：删 `BuildCharacterViaScene` 手搓分支（**前置**：环境解耦 + 构造器状态对象化） | 高 | P7/P8/P9 |
| 4 | 主线程 burst 治理（是否下放解析见 §6.7-1；**实测优先**） | 待实测 | P10 |

> 顺序说明：第 3 刀必须晚于"环境解耦 + `SceneConstructor` 状态对象化"，否则会连着崩两次
> （`SceneConstructor.cpp:499-507` 的单份状态会在多文档并发时静默拒绝构建）。
> 第 1 刀的关键复用点：`BuildCharacterViaScene` 的**合成描述分支**（`:405-485`）**已经是想要的那条路**，
> 只是被 `characterData` 快路径（`:327-395`）旁路掉了 —— 所以第 1 刀主要是"删旁路 + 移解析"，不是重写装配。

### 6.9 附带发现（记录，非本轮目标）

| # | 发现 | 位置 |
|:-:|:--|:--|
| 1 | ~~异步管线文档的 cpuWork 职责表已过期~~：**2026-12-06 已修正** —— `Material` 一行改为"两种来源：`.mat` 文件走 `MaterialLoader` 的 cpuWork；场景/角色**内联**材质由编排器 `RegisterInlineMaterials` 直接注册（不经 AssetManager）" | `AssetPipeline.md` §2.3 vs `MaterialLoader.cpp` |
| 2 | `TerrainLoadTask` / `AnimationLoadTask` 存在但未进路由表（`RegisterLoader` 无 `.terrain` / `.anim`）——属于**补表**，与"越层"是两件事 | `Engine/Background/` vs `AssetManager.cpp:54` |
| 3 | `InferType` 的双后缀剥壳（`.scene.json` → `.scene`）目前是**死代码**：全工程无 `RegisterLoader(".scene")`，剥壳后仍查不到 | `AssetManager.cpp:79` |

> **教训（本轮记录）**：本节初稿曾把"`.scene` 不在 `RegisterLoader`"判为缺陷，并据此提议"把场景纳入资产管线"。
> 该判断与 `AssetPipeline.md` §B.3（loader 按后缀解析 → 依赖清单 → 发加载任务）和
> §7（复合资产依赖用计数聚合）两条既有定案冲突。纠正后的正确判据是
> **"产出是不是单一句柄"**：产出单句柄 = 原子 = 进 `m_loaders`；产出 `Desc` + 依赖清单 = 复合 = 留 L1。
> 结论：`.scene` 不进表是正确的，`.character` 该移出 —— 方向正好相反。

---

## 七、统一 session 的约束与分步（2026-12-04）

> **状态：方案讨论中，仅 A1（纯新增文件）可执行。** 本节记录约束，避免后续走偏。

### 7.1 五条约束（用户定案）

| # | 约束 | 影响 |
|:-:|:--|:--|
| 1 | `session.id` **不绑定**构建票号；两者同源（`RuntimeIdGenerator`）但不同义 | 见 `../core/GeneratorDispatchAndDataPool.md` §八 |
| 2 | `SceneSnapshot` **保留整块**，且当前**不动**（它是场景切换专用，而现在不做场景切换） | 不提取、不合并、不改磁盘格式 |
| 3 | `ownedEntities` / `previewEntities` / `SceneSnapshot.entities` **暂不统一**，三处原地保留 | 清理路径暂仍算两套，不要顺手合并 |
| 4 | **不接回**每场景独立 World（`m_sceneWorlds` 保持零调用） | 见 `../scene/SceneWorldIsolation.md` 记录的三条现场回归 |
| 5 | **不扩大事件枚举**，不把 Tab 切换 / 激活 / 关闭改成事件驱动 | 保持现有直接调用；生成器侧继续"单一事件 + payload 路由"（见 §六） |

### 7.2 现状：三套状态源与两个缺口

| 真相源 | 载体 | 备注 |
|:--|:--|:--|
| 场景 Tab | `m_openTabs`（`vector<SceneTab>`）+ `m_snapshots`（与索引对齐） | `EditorSceneManager.h:335`、`:343` |
| 资产文档 | `m_documents`（`unordered_map<id, Document>`） | `EditorDocumentManager.h:138` |
| ECS 实体 | 单 World + `SceneTagComponent.sceneId` 过滤 | —— |

**缺口 1（结构性）**：`DrawTabBar` 只遍历 `m_openTabs`，**资产文档没有 Tab 条目**，
仅靠 `hasAssetDoc` 阻止 "Open a scene" 占位（`EditorSceneManager.cpp:1898-1902`）——即**"文件为 Tab"尚未实现**。

**缺口 2（安全性）**：`GetActive()` 可返回 `nullptr`，而 `EditorLayout.cpp:426-431` 只判了管理器没判指针：

```cpp
if (m_docMgr) {
    const EditorDocs::Document *doc = m_docMgr->GetActive();
    m_context->Logging->Info("Active document: '{}' ...", doc->path.c_str(), ...);  // ← doc 可能为 nullptr
```

无文档时打开属性卡会读到野指针。这条与 session 合并无关，**独立可修**。

### 7.3 分步（受约束 2 影响，已重排）

| 步 | 内容 | 风险 | 状态 |
|:-:|:--|:-:|:--|
| **A1** | 新增 `Engine/Core/RuntimeIdGenerator.h` + `Editor/EditorLib/Core/EditorSession.h`（**只定义、不接线**，不含 `EditorSnapshot`） | 零 | ✅ **已落地（2026-12-06 复核）** |
| **A2** | `EditorDocumentManager` 的 `Document` → `EditorSession`（公开 API 与帧首队列全部保留） | 低 | ✅ **已落地（2026-12-06 复核）**：`EditorSession` 即会话载体（`Id/kind/path/world/environment/openState/buildEpoch`），`SessionRegistry` 直接用 |
| **A3** | 场景 Tab 折叠进 session | 中 | ✅ **已落地（2026-12-06 复核，方向被 2026-12-06 会话结构定案取代并完成）**：Tab 列表 = 会话表派生（`SceneEditor::SceneSessions()` 由 `m_docMgr` 会话表投影，sceneId 升序），快照落 `SceneSessionData`；`SceneSnapshot` 本体未删（约束 2 仍成立） |

> A1 不含 `EditorSnapshot` 是约束 2 的直接结果：`SceneSnapshot` 不动，`EditorSession` 就不持有场景状态，
> 它是"资产文档 / 文本文档"的会话载体，不是"场景 Tab"的替代品。等场景切换重新立项时再扩这一层。

### 7.4 场景预览实测缺口（2026-12-06，日志 + 代码双证；缺口 1/2 **已修并实测生效，但画面问题仍在**）

> **[2026-12-06 复测结论]** 缺口 1、2 的修复均已跑起来：日志出现 `[HzbManager] 内容重置为退化值: chains=3`、
> `[CacheDiag] slotEntities=5 blockExpanded=1 culled=1 bucketEntries=26` —— 桶已被填满，"块成员 → 桶"这条链**是通的**。
> 但**用户实测画面问题（闪烁 / 可见性）仍然存在** → 说明缺口 1/2 不是（唯一）根因；本项按用户指示**暂停推进**，
> 现阶段结论只到"装配 / 环境 / 桶链路均已排除"，画面层根因待下一步任务定位。详见
> `../../rendering/PipelineWarmup.md §九`。

> 现象：打开 `.scene` 后 **ECS 组件存在**（entity/light/material 都在），但视口无内容、
> 各渲染 System 表现为"空转"、剔除系统没有有效数据。
> 结论：**问题不在装配层，也不在 System 注册**——装配与调度都正常，断在"活跃 World 绑定 → 桶分发 → 剔除数据"这条链上。

**装配层有效（日志可作基线）**：`build/Bin/x64/Debug/Editor/logs/engine.log`

| 证据 | 含义 |
|:--|:--|
| `[SceneTaskOrchestrator] 场景产物入 SharedDataStore: … entities=8 geoMap=3 matMap=11` | 依赖批 + 产物齐 |
| `[SceneTaskOrchestrator][Diag] 材质 'mat_*' 已注册: handleIndex=0..10`（11 条） | 内联材质全部注册 |
| `[SceneTaskOrchestrator] 材质上传成功 … elements=11 bytes=1056 srvIdx=…` | 材质 buffer 上传成功 |
| `[ApplyTabState] Completed [0]: skybox=false, env=true, entities=8, lights=3` | 实体/光源确实进了 Registry |
| `[SceneConstruct] Completed scene='async_test.scene': 8 entities` | 构造收尾正常 |

**三处缺口（按链路顺序）**

| # | 缺口 | 证据 | 落点 | 处置（2026-12-06） |
|:-:|:--|:--|:--|:--|
| 1 | **激活前渲染侧 registry 为空 → 桶不分发**：`EditorBuilderUpload` 取 `m_sceneEditor.GetRegistry()`（= 单例 `WorldController::GetRegistry()`），未绑定时为 `nullptr` 直接 `return`，连 `Dispatch` 都不执行 | `EditorRenderBuilderSystems.cpp:80-83`；`DocumentOpenService.cpp`（原"打开不激活"）；`engine.log` 无任何桶/绘制日志 | 与"打开不激活"口径叠加：**加载完成 ≠ 能看见** | ✅ **已修**：激活判据收窄为"**当前无活跃会话 → 自动激活**"（`DocumentOpenService::OpenImmediate`；已有活跃会话时仍不抢视图），并加 `SceneEditor::SyncActiveSessionFromHost` 让宿主激活同步场景侧记账（否则 `ActiveSceneIndex()` 恒无效 → `ApplyTabState` 早退） |
| 2 | **环境产物算完即丢 → 会话 `environment` 恒为默认**：编排器已组装含天空盒纹理/几何句柄的 `WorldEnvironmentData`，但入库键函数 `MakeEnvironmentKey` **零调用点**，数据随局部 `shared_ptr` 释放 | `SceneTaskOrchestrator.cpp`（旧局部键定义 + Step 4 只存 `sceneData`）；1208 条 `SkyboxManager not valid yet`；`ApplyTabState` 两次 `skybox=false` | 缺"描述 → `WorldEnvironmentData` → 会话"的交付与写入端 | ✅ **已修**：`ConstructIdentity.h` 提供共享 `MakeEnvironmentKey`；编排器 **Step 4b** 按同票号入库；`SceneEditor::OnConstructEvent` 取出并写进归属会话 `environment`，再由 `ApplyTabState → WorldController::SetEnvironment` 幂等下发到天空盒/雾/天气/HDR/曝光/泛光 |
| 3 | ~~粗筛只入 1 条是缺口~~ —— **2026-12-06 撤回**：`Build: entities=1` 是**设计正确**的表现（块实体按 `clusterBounds` 入格、块成员不单独立入，靠 `RenderSlotCache::m_blockExpanded` 展开进桶） | `[SpatialHashGrid][Diag] Build: entities=1 …`、`InsertEntry: 1/1`；`RenderSlotCache.cpp:24-52`；上一版同口径 `HEAD~1:Editor/EditorLib/Core/Systems/EditorOctreeCullingSystem.cpp:67-96` | — | ❌ **不是缺口**：块成员本来就是粗筛单元（块入格 + 成员展开）。桶空的真实原因是缺口 1（未激活 → 连 `Dispatch` 都没执行）；`casters=0 / cmdCount=0` 是同一条链的下游表现 |

**不需要再查的方向**：System 注册、帧调度、GPU 剔除资源。证据：`CullSegTable`/`CullData` ring 每帧正常分配、
`HzbManager UpdateAndBuild: chains=2 needBuild=2 recorded=2`、命令导出里 Compute Pass（HZB/SSAO/SSR）与
Colour Pass 都在（`Downloads/命令导出.txt`，frame669）——**管线在跑，只是喂进去的桶是空的**。

