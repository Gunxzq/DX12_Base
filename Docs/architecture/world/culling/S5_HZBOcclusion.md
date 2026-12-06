# 两趟 HZB 遮挡剔除设计（Two-Pass HZB Occlusion Culling）

> **状态（2026-12-01，现行）**：
> - **剔除能力已正常化**：2026-08-27 人工验证运行时无异常，City 稳定 60 FPS / City4 稳定 50 FPS，帧率复测关闭；
> - **HZB 内容为深度图原样 NDC 值**（Reversed-Z：1=近、0=远），构建端不做深度线性化
>   （`HzbDepthSpace` / `gStoreNearest` / `gLinearize` / 构建端 `depthMul`·`depthAdd` 已删除）；
>   需要线性化的一方在**比较那一刻**自行转换（SSR 用 `LinearizeNdc` 转米）；
> - **两条链的归约互不可替代**：剔除链 `Min`（Farthest = cell 内**最远**面）、SSR 射线链 `Max`
>   （Nearest = cell 内**最近**面）。Reversed-Z 没有合并两者，只是把角色对调；
> - **SSR 消费本帧射线链**：`RenderPhase::SSR` 以分层 DDA 做空域跳过（粗层整格跳过 + 格内逐 texel 精判），
>   见 `Docs/todos/SSR_Roadmap_20261130.md` 阶段 B 与 `Docs/architecture/rendering/HzbChainModel.md`。
>
> 创建：2026-08-12。本设计为 GPU 驱动剔除的 L3 遮挡层方案——**确认当前架构即标准两趟
> （早期/晚期 HZB）形态，无需 PrePassDepth**。早期 HZB = 上一帧 HZB（Opaque 后构建），
> 本帧 PrePass 剔除直接消费；新进入视野物体天然安全（HZB 无记录区域采样 1.0 远值 → 不剔）。
> **阶段定位**：S5 GPU 剔除（L3 HZB 遮挡层）——CS 逐实例视锥 + 消费上一帧 HZB 遮挡测试；
> 阶段表见本目录 `README.md`
> 关联：`CullingBlueprint.md` §6（HZB 双时域消费）、`CullingPipeline.md`（剔除管道）、
> `AdaptiveFarPlane.md`（俯仰误剔处理）、`Docs/todos/SSR_Todo.md`（SSR 消费本帧 HZB）、
> `S7_ShadowCulling.md`（GPU 驱动阴影剔除方案——阴影剔除复用同一 CullData/候选集）。
> 参考：Bevy PR #12899/#17413（两趟剔除 6 步流程）、VTK WebGPU Compute Occlusion Culler、
> Vovan675/RenderingEngine（两趟 HiZ + Meshlet）。

---

## 阶段索引（2026-08-27 整理）

| 节 | 主题 | 阶段 | 状态 |
|:--|:--|:--:|:--|
| 一 | 背景与问题 | S5 背景 | ✅（含 2026-08-12/13 认知修正与防御状态） |
| 二 | 开源参考 | 参考 | 📋 参考 |
| 三 | 架构定案 | S5 架构 | ✅ 定案 |
| 四 | 资源与数据流 | S5 资源 | ✅ |
| 五 | 与现有策略的关系 | S5 策略关系 | ✅（2026-08-13 更新） |
| 六 | 边界情况 | S5 边界 | ✅ |
| 七 | 实施记录 | 实施记录 | ✅（2026-08-27 验证剔除正常化；SSR 收尾项挂起） |
| 八 | 待决策项 | 远期 | 🔭 远期 |
| 参考 | 参考 | — | 📋 参考 |

> 本文为现行活跃文档，各节未移动。

## 一、背景与问题

### 1.1 现状（2026-08-12 实测确认）

```
当前帧序（FrameDriver.cpp）：
  PrePass      ClearSystem + EditorInstanceCullingSystem（CS 剔除，消费【上一帧】HZB）
  Opaque       EditorOpaqueRenderSystem（ExecuteIndirect 渲染可见实例 → G-buffer + 当前帧深度）
  HZB_Build    EditorHzbBuildSystem（从本帧 Opaque 深度构建 HZB mip 链）
  → DynamicAOcclusion → Lighting（消费本帧 HZB）→ SSR（消费本帧 HZB）→ ...
```

**早期缺陷认知**：曾认为"CS 剔除消费上一帧 HZB → 相机快速旋转/俯仰/高度跃升时误剔"
需要 PrePassDepth（Bevy 步骤 1）重建当前视角深度。**2026-08-12 用户纠正：此认知错误**。

### 1.2 正确认知（两趟本质）

**两趟方案不需要 PrePassDepth**：

| 项 | 内容 |
|:--|:--|
| **早期 HZB** | = **上一帧 HZB**（上一帧 Opaque 后构建），本帧 PrePass 剔除直接消费 |
| **新进入视野物体** | 其屏幕区域在早期 HZB 中**无深度记录** → HZB 采样到默认值 **1.0（无限远）** → `ObjNear(如 0.5) < 1.0` → **不剔除**（仅做视锥剔除）→ 天然安全 |
| **晚期 HZB** | = 本帧 Opaque 后构建的 HZB（含本帧全部可见物体），供下一帧 PrePass 消费（即下一帧的早期 HZB） |

**结论**：当前架构（`PrePass 剔除消费上一帧 HZB → Opaque → HZB_Build`）本身就是标准
早期/晚期两趟方案。Bevy 步骤 1 的 PrePassDepth（用当前视角重建上帧可见物体深度）是
可选优化，本引擎**直接消费上一帧 HZB 即可**——新物体区域深度=1.0 远值，`ObjNear < 1.0`
不剔，正确性有保证。

### 1.3 防御措施状态（2026-08-13 终版：仅朴素两趟 HZB）

| 措施 | 作用 | 状态 |
|:--|:--|:--|
| P0 近平面相交跳过（`gNearPlane`） | 俯仰时跨近平面 AABB 保守保留 | ❌ **2026-08-13 已移除**（`gNearPlane` 字段删除；近裁剪面防御改由 HLSL 写死 `kHZBNearPlane = 0.5f` 承担） |
| P1 俯仰膨胀（`gPitchExpand`） | 按俯仰角放大采样足迹 | ❌ **2026-08-13 已移除**（`gPitchExpand` 字段与参数删除） |
| §7.3 相机联动三档（`gHzbMode`） | ΔAngle/ΔPos/ΔHeight → 正常/保守/禁用 | ❌ **2026-08-13 已移除**（`gHzbMode`/`gHzbBias` 字段与参数删除——两趟天然处理新物体，无需退让） |
| fovea 屏幕位置感知（`gFoveaInner/Outer`） | 中心精确、边缘保守/跳过 | ❌ **2026-08-13 已移除**（`gFoveaInner/Outer` 字段与参数删除） |

**结论**：仅保留朴素遮挡测试（AABB 投影 → mip → 4 采样比较）+ HLSL 写死常量 `kHZBNearPlane`
（近裁剪面防御）。增强字段已从 `CullParams`（176B ↔ HLSL 同步）与 `DispatchCulling` 签名
删除，文档保留供恢复参考。

---

## 二、开源参考（Bevy / VTK / Vovan675）

### 2.1 Bevy PR #12899 + #17413（两趟剔除标准 6 步，权威参考）

| 步骤 | 内容 | 本引擎对应 |
|:--|:--|:--|
| 1 | 渲染**上一帧可见**物体到深度缓冲（depth-only） | **不需要**（本引擎直接消费上一帧 HZB） |
| 2 | 降采样深度 → **早期 HZB（early）** | = 上一帧 HZB（Opaque 后构建） |
| 3 | 用早期 HZB 对所有 mesh 做遮挡测试（屏幕空间 AABB） | PrePass CS 剔除（消费上一帧 HZB）✅ |
| 4 | 可选 PrePass（用 (3) 结果） | 本引擎无独立 PrePass（G-buffer 即主渲染） |
| 5 | 主渲染（只画 (3) 判定可见物体） | Opaque（ExecuteIndirect）✅ |
| 6 | **再次降采样 → 晚期 HZB（late）** | HZB_Build（Opaque 后构建）✅ |

**关键**：步骤 6 的晚期 HZB 包含本帧新进入物体 → 下一帧早期 HZB 更完整——本引擎
`HZB_Build` 即此语义，已正确。

### 2.2 VTK WebGPU Compute Occlusion Culler（算法细节参考）

| 环节 | 做法 |
|:--|:--|
| 深度来源 | 上一帧可见对象 PrePass 渲染 → 当前帧 z-buffer（两趟；本引擎简化为直接消费上一帧 HZB） |
| mip 链 | `MipmapWidths` 逐级降采样（2×2 → 1 级） |
| 遮挡测试 | 包围盒投影 → 屏幕矩形 → 选 mip（矩形覆盖 2×2 区域）→ **4 次采样**取最大深度比较 |
| 首帧 | **渲染全部对象**填充 z-buffer（无上一帧可见列表时）——本引擎等价：HZB 初始化为远值 1.0（`InitializeContentToFar`，2026-08-13）→ `objNear < 1.0` 不剔 → 全画 |

### 2.3 Vovan675/RenderingEngine + orbit/HellTech/Unity VirtualMesh（GPU-Driven 共性）

| 共性 | 说明 |
|:--|:--|
| **两趟 HiZ** | 第一趟：上一帧 HZB 剔除幸存者 → 绘制 → 重建 HZB；第二趟：新 HZB 剔除"新来者"→ 合并绘制 |
| **meshlet 级剔除** | 视锥 + 背面（法线锥）+ 遮挡逐 meshlet 剔除（本设计**不做**，后续演进） |
| **SPD 降采样** | Granite hiz.comp 风格 SPD 替代手写 2×2（本引擎保持手写 CS，成本可忽略） |

---

## 三、架构定案（2026-08-12 终版：无需 PrePassDepth）

### 3.1 帧序（保持现状，无阶段重排）

```
PrePass（CS 剔除，消费【上一帧】HZB = 早期 HZB）
  → Opaque（ExecuteIndirect 渲染可见实例 → G-buffer + 当前帧深度）
  → HZB_Build（当前帧深度 → mip 链 = 晚期 HZB，供下一帧 PrePass + 本帧 SSR/接触阴影）
  → DynamicAOcclusion → Lighting → SSR → ...
```

### 3.2 早/晚两版 HZB 语义（单纹理，跨帧复用）

| HZB | 何时构建 | 深度来源 | 消费者 | 目的 |
|:--|:--|:--|:--|:--|
| **早期（early）** | 上一帧 HZB_Build | 上一帧 Opaque 深度 | 本帧 PrePass CS_Culling | 本帧遮挡测试（新物体区域=1.0 不剔） |
| **晚期（late）** | 本帧 HZB_Build | 本帧 Opaque 深度（含全部可见） | 下一帧 PrePass + 本帧 SSR/接触阴影 | 下一帧早期 HZB + 本帧效果 |

### 3.3 数据流（全 GPU 显存闭环，CPU 只发命令）

```
上一帧 HZB（HzbManager 纹理，mip 链）
   │
   ▼ PrePass CS_Culling（InstanceCulling.cs.hlsl：视锥 + HZB 遮挡测试）
可见实例列表（gAppend/gIndirectArgs）
   │
   ▼ Opaque（ExecuteIndirect → G-buffer + 深度图）
当前帧深度图
   │
   ▼ HZB_Build（手写 CS 2×2 降采样，现 HzbRenderer 复用）
本帧 HZB（下一帧早期 HZB + 本帧 SSR/接触阴影）
```

**关键正确性**：本帧新进入视野物体（上帧不可见）→ 早期 HZB 对应屏幕区域无深度记录
（=1.0 远值）→ `ObjNear(0.5) < HZBDepth(1.0)` → **不剔**，仅视锥剔除 → 不会误剔。

---

## 四、资源与数据流

> **2026-08-27 注（阴影剔除改造定案）**：本节描述的 HZB 消费绑定（单张 `Texture2D<float> gHzb` +
> CullParams 单值 `gHzbMipCount`）为**改前基线**。阴影剔除回归采用
> `Texture2DArray<float> gHzbArray : register(t1)`（**Slice 索引 = 视口索引**，
> `gHzbArray.Load(int3(px,py,slice), mip)` 单绑定槽）+ `ViewFrustumData` 每视口数组（`hzbIndex`
> Slice 索引 + `hzbMipCount` 每视口层级数，`hzbIndex=0xFFFFFFFF` = 无 HZB 视口）——主视口语义不变
> （hzbIndex=主 HZB Slice、viewBit=1u<<0），为阴影视口 HZB 预留。前提：数组 SRV 必须引用单一 2D 数组
> 纹理（同格式/尺寸/Mip 数，不可跨独立资源），HZB 需预分配为数组纹理（当前 1 Slice = 主视口）。
> mip 选择与 4 采样比较逻辑不变。详见 `S7_ShadowCulling.md`「改造定案（2026-08-27）」定案点二（待实施）。〔**2026-12-03 已落地**（HZB 已为 Texture2DArray，Slice=视口索引）〕

### 4.1 单缓冲结论（2026-08-12 评估）

**无需 gAppend/gIndirectArgs 双缓冲**：FrameDriver 严格顺序提交（PrePass → Opaque 同队列
FIFO），帧 N 的 PrePass 读 gAppend 时，内容天然是帧 N-1 CS_Culling 写入的"上帧可见结果"；
帧 N CS_Culling 在其后覆盖为帧 N 结果，Opaque 再读——无竞争、无 in-flight 冲突。
（文档初稿的"双缓冲"是过度设计，已废弃。）

### 4.2 HZB 纹理

| 项 | 方案 |
|:--|:--|
| 资源 | `HzbManager` 单一纹理（R32_FLOAT mip 链），每帧构建一次（Opaque 后） |
| 屏障 | 规则 10 对称：COMMON→SRV/UAV→COMMON（现 HzbRenderer 已实现） |
| 首帧 | ✅ 初始化纹理兜底（2026-08-13）：HZB 创建/重建时清为远值 1.0 → `objNear < 1.0` 不剔（全画，仅视锥）；非"gHzbMode=2"（三档已注释停用） |

### 4.3 与现有 HZB 消费者的关系（不变）

| 消费者 | 版本 | 说明 |
|:--|:--|:--|
| CS_Culling（PrePass） | 上一帧 HZB（早期） | 核心消费方 ✅ |
| SSR（Lighting 后） | 本帧 HZB（晚期，Opaque 后构建） | 含完整深度 ✅（SSR 已消费本帧射线链，见顶部状态） |
| 接触阴影（未来） | 本帧 HZB | 同 SSR 语义 |

---

## 五、与现有策略的关系（2026-08-13 更新）

| 策略 | 状态 | 说明 |
|:--|:--|:--|
| §7.3 相机联动三档（`gHzbMode`） | ❌ **已移除** | 两趟天然处理新物体（HZB 区域=1.0 不剔），无需相机运动退让；字段/参数从 CullParams 与 DispatchCulling 删除 |
| P1 俯仰膨胀（`gPitchExpand`） | ❌ **已移除** | 实测误判率高；字段/参数删除 |
| fovea 屏幕位置感知（`gFoveaInner/Outer`） | ❌ **已移除** | 实测误判率高；字段/参数删除 |
| P0 近平面跳过（`gNearPlane`） | ❌ **已移除** | 实测误判率高；近裁剪面防御改由 HLSL 写死 `kHZBNearPlane = 0.5f` |

**预期效果**：仅朴素两趟 HZB——AABB 投影 → mip → 4 采样比较 + 写死近裁剪面常量，
剔除逻辑简化，新物体天然不误剔。

---

## 六、边界情况

| 场景 | 处理 |
|:--|:--|
| **首帧** | **✅ 2026-08-13 初始化纹理兜底**：HzbManager 创建/重建时同步初始化 HZB 内容为远值 1.0（`InitializeContentToFar`——**UpdateSubresources 上传全 mip 链填 1.0**，Flush 同步；2026-08-13 弃用 ClearUnorderedAccessViewFloat：其 CPU handle 必须指向 CPU-only 堆，shader-visible 堆 CPU 视图=CPU-write-only 驱动读取无效 #646）——HZB 未被构建时内容 = 1.0（远）→ `objNear < 1.0` 不剔 → 天然不误剔（对齐 BlankTextureProvider 无效默认值纹理模式） |
| **场景切换** | ✅ 同首帧：HzbManager 重建（Initialize/OnResize）自动再次初始化为远值 1.0——新场景首帧 HZB 无效内容不会误剔 |
| **非 2 次幂窗口** | mip 降采样尺寸 `max(1, size>>mip)` 防越界（HzbRenderer 已处理，对齐 Bevy #14062 教训） |
| **相机静止** | 早期 HZB = 晚期 HZB（无新物体）→ 剔除结果稳定，无闪烁 |

**实现**：`HzbManager::Initialize` 新增 `CommandManager*` 参数（Editor 传入），`BuildResources` 末尾调用
`InitializeContentToFar()`——每级 mip `ClearUnorderedAccessViewFloat(1.0)` + `Flush` 同步阻塞
（对齐 BlankTextureProvider 同步语义）。Game 端未传 cmdMgr 时跳过（调用方保证不消费 HZB）。

---

## 七、实施记录（2026-08-12）

- [x] **调研**：Bevy PR #12899/#17413 6 步流程 + VTK 算法 + Vovan675 共性（§二）；
- [x] **定案**：无需 PrePassDepth——早期 HZB = 上一帧 HZB，新物体天然不误剔（§1.2/§三）；
- [x] **阶段保持**：RenderPhase.h / FrameDriver.cpp 保持 `PrePass → Opaque → HZB_Build` 原序
      （曾误加 PrePassDepth/HZB_Build_Early/CS_Culling/HZB_Build_Late 拆分，已回退）；
- [x] **三档联动注释停用**：Editor.cpp `EditorInstanceCullingSystem` 三档判定注释保留，
      `hzbMode` 恒 0（正常档）；
- [x] **增强项全部注释停用**（实测误判率高，代码保留供恢复）：P0 近平面跳过 / P1 俯仰膨胀 /
      fovea 屏幕位置感知——HLSL `InstanceCulling.cs.hlsl` 遮挡测试块仅保留朴素
      AABB 投影 → mip → 4 采样比较；Editor.cpp 传参全部置 0（`0.0f, 0.0f, 0.0f`）；
- [x] **首帧/场景切换兜底（2026-08-13）**：HzbManager 创建/重建时同步初始化 HZB 内容为远值 1.0
      （`InitializeContentToFar`——**UpdateSubresources 上传全 mip 链填 1.0** + Flush 同步，对齐
      BlankTextureProvider 无效默认值纹理模式；弃用 ClearUnorderedAccessViewFloat——其 CPU handle
      必须指向 CPU-only 堆，shader-visible 堆 CPU 视图=CPU-write-only 驱动读取无效 #646）——
      HZB 未被构建时内容 = 1.0（远）→ `objNear < 1.0` 不剔 → 全画；场景切换重建自动再次初始化（§六）；
- [x] **运行时修复一：NDC→UV Y 轴翻转（2026-08-13）**：D3D NDC Y 向上（+1=屏幕顶）、纹理 V 向下
      （0=顶 1=底），原实现 `uv = ndc * 0.5 + 0.5` 未翻转 → 上屏物体投影到下屏 HZB 深度区域比较 →
      **上半/下半恒定误剔**（远处散落块同源）。修复：`uvMin = (ndcMin.x*0.5+0.5, 0.5-ndcMax.y*0.5)`、
      `uvMax = (ndcMax.x*0.5+0.5, 0.5-ndcMin.y*0.5)`（对齐 VTK/Bevy 屏幕空间 AABB 测试语义）；
- [x] **运行时修复二：相机背后角点守卫（2026-08-13）**：8 角点投影循环加 `cp.w <= 0` 跳过
      （坏角点污染 ndcMin/ndcMax/objNear → 远处物体跨近平面足迹错位 → 散落误剔）；全部角点
      在相机背后时跳过遮挡测试保守保留（对齐 UE/Bevy 保守 bounds，非 P0 的"整体跳过"）；
- [x] **空数据/极端值防御（2026-08-13）**：HZB 采样极端值（`hzbOccluder ≥ 0.999` 全白 /
      `≤ 0.001` 全黑）→ 跳过遮挡测试保守可见（不 return，落到存活逻辑）——打破"全白↔全黑"
      2 帧振荡（全白：objNear<1.0 恒成立→全可见；全黑：objNear>0.0 恒成立→全剔除）。
      对齐 UE/Unity 空数据防御；注意**必须双端防御**（只防全白时全黑仍会振荡）；
- [x] **近裁剪面防御常量（2026-08-13）**：写死 `kHZBNearPlane = 0.5f`（对齐 Camera.h NearPlane
      上下限）；AABB 任一角点视空间 z（clip.w）≤ 阈值 → `nearClip=true` → 跳过遮挡测试保守保留——
      消除近处物体（贴近/穿过近裁剪面，投影不稳定）频闪；进入物体内部由空数据防御兜底，
      贴近未进入由本防御兜底（详见 BugFix_HZB_NDC_UV_YFlip.md）；
- [x] **SSR.hlsl Y 翻转（2026-08-13）**：`TraceReflection` 内 uv0/uvEnd 两处世界投影 clip→UV 加
      NDC→UV Y 翻转（uvM/uvHit 由 uv0 派生自动继承）——与 HZB 剔除同根因，修复"全屏 SSR 异常/
      颠倒"；`kSsrCompositeEnabled=true` 重新打开验证（SSR 合成，见 SSR_Todo.md / SSR 快照）；
- [x] **增强字段移除（2026-08-13）**：朴素两趟 HZB 定案后，`CullParams` 增强字段
      （`gHzbMode`/`gPitchExpand`/`gHzbBias`/`gFoveaInner`/`gFoveaOuter`/`gNearPlane`）从 HLSL
      cbuffer 与 C++ 结构体删除（布局 208B → **176B**），`DispatchCulling` 签名移除对应参数
      （CullingRenderer.h/.cpp + CullingLayer.h/.cpp + Editor.cpp 调用点），HLSL 遮挡测试块
      清理旧字段注释逻辑——仅保留朴素 AABB 投影 → mip → 4 采样比较 + 写死 `kHZBNearPlane`。
      帧率回归（60→40-47 FPS）确认为多余字段填充 CPU 端开销，移除后恢复（§1.3/§五）；
- [x] **人工编译验证**（项目规则 AI 不编译；**2026-08-27 用户确认**：运行时无异常、剔除能力完全正常化——
      旋转/俯仰/高度跃升新物体不误剔、俯视远处物体不闪烁 ✅；SSR 侧（生成链路 + HZB 消费）另行验证可用）；
- [x] **帧率复测**（2026-08-13 诊断；**2026-08-27 关闭**：City 稳定 60 FPS、City4（未做块分割处理）
      稳定 50 FPS，帧率下降未复现）。原记录：City 场景帧率下降 60→40-47 FPS，疑为候选实例数激增
      （Verify total 354~467→1170~1404）——剔除率正常（41.7~64.4% vs 基线 28.8~65.1%），
      非 HZB/SSR 回归；

---

## 八、待决策项（远期记录）

1. **meshlet 级两趟剔除**（Vovan675/orbit 形态）：当前实体级剔除结构对齐，meshlet 拆分留待
   GPU-Driven 深度演进（`CullingBlueprint.md` §L2b 后续）；
2. **SPD 替换手写降采样**：Bevy 待办（Granite hiz.comp）；当前手写 CS 足够，成本已证可忽略；
3. **阴影视图遮挡**：Bevy 明确"planned but not in this patch"——本设计同样不包含，记录；
4. **PrePassDepth（Bevy 步骤 1）——后续优化，非渲染步骤**：其本质是**基于上一帧 HZB +
   上一帧相机矩阵**，用上一帧可见列表 depth-only 重绘，生成"当前视角"的早期 HZB——
   目的是**优化早期 HZB 质量**（让遮挡深度更贴近当前视角，而非依赖上帧深度直接采样）。
   本引擎当前直接消费上一帧 HZB（新物体区域采样 1.0 远值 → 不剔，天然安全）已满足正确性；
   PrePassDepth 是**质量优化项**（缩小上帧 HZB 与当前视角的差距），**后续需要时再引入**，
   不在当前实施范围。

---

## 参考

- Bevy PR #12899：`Add an optional pass that generates a hierarchical Z-buffer`
  （6 步流程原文：prev-visible render → early HZB → cull → prepass → main → late HZB）
- Bevy PR #17413：`Implement experimental GPU two-phase occlusion culling for the standard 3D mesh pipeline`
  （early/late preprocess phase、work_item_buffer、Bistro 1591→585）
- VTK：`WebGPU Occlusion Culling in VTK`（Kitware 2024-08-29，Tom Clabault）——两趟 + 4 采样比较 + 首帧全量
- Vovan675/RenderingEngine / Thefefe/orbit / Eichenherz/HellTech-Engine / Unity VirtualMesh：
  两趟 HiZ + meshlet + SPD 降采样（Granite hiz.comp）共性参考
- 本项目：`CullingBlueprint.md` §6/§7、`CullingPipeline.md`、`AdaptiveFarPlane.md`、`BugFix_L2c_InstanceCulling_ContentCorruption.md`

---

## 附录：静止物体"1 帧有 1 帧无"——早期 HZB 自遮挡隔帧互剔（2026-12-03 修复）

**现象**：小物体（如 1m 立方体）在画面中**逐帧交替显隐**；**仿真暂停、场景完全静止时同样复现**
（因此与物理、ECS 更新时序无关）；非物理系统表现正常。

**机理**（朴素两趟 HZB 的固有缺陷）：

1. 早期 HZB = **上一帧** Opaque 后构建的深度链，本帧 `PrePass` 剔除直接消费；
2. 静止物体在上一帧**写入了自己的深度** → 本帧遮挡测试里 `hzbOccluder`（足迹 2×2 采样取 min = 最远面）
   等于该物体自身表面深度，`objNear`（8 角点最近深度）与之**相等**；
3. 原判定 `objNear <= hzbOccluder` 在**相等时也判剔除** → 本帧物体被剔 → 本帧 HZB 里没有它 →
   下一帧采样到更远背景 → 可见并重新写入 HZB → 再下一帧又被剔 → **稳定 2 帧振荡**。

物体越小、离相机越远（投影足迹只剩 1~2 像素、4 个采样落在同一像素）越容易触发 —— 正好是"小立方体"的场景。

**修复**（`Shaders/InstanceCulling.cs.hlsl` `HZBOcclusionTest`）：

```hlsl
// 要求"明显更远"才剔除：相等/差一 ULP 一律保留（保守方向）
const float kOcclusionBias = max(1e-5f, hzbOccluder * 1e-4f); // Reversed-Z：相对 bias + 绝对下限
if (objNear < hzbOccluder - kOcclusionBias)
    return true; // 完全被挡 → 剔除
```

- 方向安全性：bias 让 `hzbOccluder` 更小（更远）→ 只会**更保守**，不会增加漏画；
- 代价：真正"刚好被挡"的极薄遮挡情况会多画一帧，可忽略。

**后续可选强化**（未实施，按需）：

1. 采样足迹外扩 1 像素（更保守，代价是遮挡收益略降）；
2. 遮挡**历史滞回**：只有连续 N 帧都被挡才真剔（UE 类做法，彻底消除振荡，但会多 1 帧延迟）；
3. 对极小投影面积（< 2×2 像素）直接跳过遮挡测试（这类物体遮挡收益本来就接近 0）。

**验证**：静止小物体长时间不再逐帧闪烁；RenderDoc 里该物体的 `InstanceCount` 相邻帧恒定（不再 0/1 交替）；
相机运动时遮挡收益与修复前一致（被大遮挡物完全挡住的物体仍被剔除）。

### 剔除链路逐帧诊断开关（2026-12-03）

如果仍疑似"隔帧翻转"，先用日志把"哪一步开始翻"定下来，比猜快得多。
诊断代码在 `EditorFrameAccumFlatten`（`EditorRenderBuilderSystems.cpp`，FrameSync 阶段 worker system）。

| 环境变量 | 作用 |
|:--|:--|
| `DX12_CULL_DIAG=1` | 前 600 帧**逐帧**输出一行 `[CullDiag]`；之后停止 |
| `DX12_CULL_DIAG=2` | 持续输出（长时间观察用，注意日志体积） |
| `DX12_CULL_DIAG_ENTITY=<entity句柄>` | 额外探测该实体本帧是否在**粗筛候选**里（`inCoarse=0/1`） |

行格式与判读：

```
[CullDiag] f=… coarse=… | op cull=… cmd=… inst=… | bb cull=… inst=… | sd cull=… | total cull=… cmd=… segs=… | probe=… inCoarse=…
```

| 字段 | 含义 | 翻转说明什么 |
|:--|:--|:--|
| `coarse` | 粗筛候选实体数（`m_octreeCoarse`，相机/光源移动才重建） | 翻转 → 粗筛输入/相机视锥层面（本引擎静止时复用，不应变） |
| `op cull/cmd/inst` | 不透明构建器本帧 CullData 条数 / 间接命令数 / 实例数 | 翻转 → 构建器侧（桶消费/逐实例剔除/实例收集） |
| `bb …` / `sd …` | 公告牌 / 阴影构建器对应计数 | 用于排除派生段干扰 |
| `total …` / `segs` | 合帧后总量与段数 | 翻转 → 段表/批次表拼接 |
| `inCoarse` | 指定实体是否在粗筛候选 | 与自身帧序对照，直接看"该实体哪一帧丢了" |

**自动奇偶告警**：诊断块同时跟踪 `coarse / opCullData / opInstances / totalCmds` 四个指标，
若出现 `A/B/A/B` 交替且连续 30 帧，会直接打印：

```
[CullDiag][PARITY] <指标名> 隔帧翻转 A=… B=…（连续 30 帧）——该步就是闪烁源
```

告警会点名步骤（每个指标最多 3 次），据此把范围从"渲染全链路"缩到"某一步"。全零链路（如本场景无阴影）不会误报。

### 追加两道保守化（2026-12-03，针对"小物件仍闪"）

在 `HZBOcclusionTest` 里、选 mip 之前：

```hlsl
// ① 极小投影（< 3×3 像素）直接跳过遮挡测试：4 个采样点几乎全落在自身像素 → 自遮挡误剔；遮挡收益≈0
if ((maxPx.x - minPx.x) < 2 || (maxPx.y - minPx.y) < 2) return false;

// ② 采样足迹外扩 1 像素：更容易落到盒外背景/更远面，降低"4 采样全命中自身深度"概率
minPx = max(minPx - int2(1,1), int2(0,0));
maxPx = min(maxPx + int2(1,1), int2(gScreenSize) - int2(1,1));
```

配合已有的 `kOcclusionBias`（相等/差一 ULP 一律保留），遮挡判定整体偏保守；代价是极薄遮挡情况多画一帧。

> **✅ 已验证（2026-12-03，用户实测）**：上述 bias + 两道保守化（极小投影跳过、足迹外扩 1 像素）合入后，
> `physics_test` 的立方体不再逐帧闪烁；暂停/播放/拖动均正常。

### 与 TAA 的边界（排查结论，2026-12-03）

- **TAA 不会自己丢内容**：`Taa.cs.hlsl` 里 `result = current` 起步，历史只在 depth/normal/SSR 三重门通过时按 `gBlendWeight` 混入；
  `m_history[2]` ping-pong 的读写索引、`GetResultSRV()`（跟随 `m_writeIndex`）、两块 SRV/UAV 创建都正确；
- **LDR 段 t0 绑 `TAA_History{N}` 是设计如此**（TAA 结果就落在 history ping-pong 的当前块），不是绑定错误；
  真正要注意的是：**TAA 若某帧 early-return（输入缺项）**，消费者仍会绑到最后一次写出的 history（`m_writeIndex` 不翻转）→ 画面变成陈旧内容；
- `SceneColor` / `G-buffer` 在 `WindowFrameResources` 里都是**单块** `ResourceSlot`（非每帧多块）→ Lighting 输出与 TAA 输入同帧同资源；
- 因此"丢物体"只可能来自 TAA 的**输入**：Opaque 的 G-buffer 写入由剔除 CS 写回的间接参数驱动
  （`EditorRenderPipelineSystems.cpp:181` `DrawInstancedGBufferIndirect(cmd, drawCommandsUAVRes, …)`）。

**RenderDoc 判定顺序**（缺失帧）：

1. 看 G-buffer（albedo / normal）；立方体**不在** G-buffer → 问题在剔除/绘制（跳到 2）；**在**→ 问题在 Lighting/TAA（跳到 4）；
2. 看剔除 Dispatch 之后 `DrawCommandsUAV` 里该命令的 `InstanceCount`：为 0 → CS 剔除把它剔了（用 `DX12_DISABLE_HZB_OCCLUSION=1` 二分）；
3. `InstanceCount` 正常但仍未画 → 查 `compactListAddr` 段偏移与 `gStartInstance`（命令签名 CONSTANT）是否同源；
4. 在 TAA pass 的 `gCurrentColor`（t0）里看立方体：没有 → Lighting 输出缺（回 1/2）；有但输出缺 → TAA 参数/重投影。
