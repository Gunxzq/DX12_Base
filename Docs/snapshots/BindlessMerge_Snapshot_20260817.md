# BindlessMerge Snapshot 20260817（几何-PSO 桶完整化——现状与遗留问题）

> 记录 bindless 合并（几何-PSO 桶完整化）的完整现状、实施内容、遗留问题与后续重新规划方向。
> 日期：2026-08-17（方案 D 实施后，主视口仍异常——后续需重新规划）

## 一、背景与目标

- **几何-PSO 桶完整化**（用户定案"必须走"）：桶键 `BatchKey{geometry, materialIdx}` → `{geometry, shaderType}`（几何-渲染器）——同渲染器不同材质经 bindless 纹理（`gTextureMaps[]`）区分
- **一次 ExecuteIndirect**（参考 UE5/Nanite）：所有桶段合并单间接参数缓冲（mergedArgs）——受几何布局限制（每桶独立 VB/IB）实际落地为**逐桶 ExecuteIndirect + 24B 段 + VS bindless 桶查询**

## 二、已实施内容（bindless 合并全链）

| 模块 | 内容 |
|:--|:--|
| **桶键** | `BatchKey{geometry, shaderType}`（OpaqueRenderItemBuilder.h）——材质→shaderType 映射（slot.shaderType） |
| **mergedArgs** | 单间接参数缓冲（每段 24B = DRAW_INDEXED 20B + 桶索引 4B）+ 独立 UAV（GetMergedArgsUavIndex——u4 绑定修复） |
| **段偏移表** | gBucketMeta 段偏移表区（每桶 mergedArgs 段起始——Editor 前缀和上传——segAllZero 防护） |
| **命令签名** | DRAW_INDEXED + CONSTANT（桶索引 root constant 槽位 6——24B/段——#743 Draw 最后） |
| **VS bindless 桶查询** | `gAppendBuffer[gBucketMetaSRV[gBucketIndex] + instanceID]`（root constant 桶索引 → 桶偏移表——替代逐桶 CBV） |
| **渲染消费** | 逐桶 ExecuteIndirect（mergedArgs 段区 argsByteOffset=segByteOffsets×24）+ SetBucketMetaAddress（t14 SRV） |
| **方案 D（每桶固定段区——UE 模式）** | 桶偏移表 = `bucket × kSegmentSize(64)`（ComputeBucketOffsets——无前缀和）+ CS slot < 64（每桶段区连续——消除空洞）+ gAppend 容量 `finalNeed = max(实例数×2, 桶数×64)`（创建 + Resize 同步） |

## 三、修复链（渲染空白→错乱→空洞的累计根因）

1. **IndexCount=0**：静态 COPY 偏移 `(segBase+s)*6*4` 错（段计数当 uint）→ `(segBase+s)*24+4`（段计数×24B/段）
2. **InstanceCount=0**：CS 写偏移 +5（+20B StartInstance）错 → +2（+8B DRAW_INDEXED.InstanceCount）
3. **u4 绑错资源**：CS gMergedArgs 误绑每桶独立缓冲（GetBucketUavIndex(0)）→ GetMergedArgsUavIndex()
4. **BucketIndexCB No Resource**：Constants32 numConstants 1→4（cbuffer 16B 对齐）
5. **gBucketMeta 状态**：出口 INDIRECT → NON_PIXEL_SHADER_RESOURCE（VS t14 SRV 读）+ 创建态同步（#527）
6. **段偏移表全 0 帧**：Editor segAllZero 防护（跳过上传）+ DispatchCulling segAllZero 防护（跳过静态 COPY）
7. **渲染消费回退 m_indirectArgs**：命令签名 24B vs 20B 段错位 → 移除回退（mergedArgs 无效时跳过）
8. **方案 D（每桶固定段区）**：桶偏移表 b×64（消除桶偏移表 vs slot 双计数器空洞——433/790 实例索引 0）+ gAppend 容量 finalNeed（创建 + Resize 同步）

## 四、遗留问题（后续重新规划）

### 4.1 主视口仍异常（方案 D 后——日志无异常）
- **日志正常**：instance0（dispatch 输入 398/440/682——实例数变化）、无崩溃/越界、SetBucketDrawArgs 正常、mergedCopy segOffsets 正常（0,3,6,9...）
- **方案 D 链静态正确**：桶偏移表固定段区 b×64 ↔ CS 写 [桶偏移+slot] ↔ VS 读 [桶偏移+instanceID] ↔ gAppend 容量 finalNeed——全链一致
- **未定位**：需 RenderDoc 确认方案 D 后 AppendBuffer（每桶段区是否连续无空洞）+ ExecuteIndirect 段参数（InstanceCount 非 0）+ VS 桶查询（实例索引正确）
- **嫌疑**：方案 D 未生效（编译时序）/或另有根因（非空洞——VS/实例层）

### 4.2 阴影异常（方案 D 后——用户暂缓）
- **嫌疑**：阴影 ShadowAppendToBucket 写 `gAppend[gBucketMeta[bucket]+slot]`（用主视口桶偏移表——方案 D 改固定段区 b×64）vs 阴影读 `Shadow.hlsl gShadowAppend[gBucketBase+instanceID]`（gBucketBase——阴影专用桶偏移——Editor 上传——**未同步固定段区**）——**写读不一致 → 阴影异常**
- **修复方向**：阴影桶偏移（gBucketBase）同步固定段区——或阴影写用阴影专用偏移（与读一致）

### 4.3 方案 A（全局原子追加——大型引擎标准）评估
- **已尝试并回退**：CS 全局原子追加（gAppend[1+slot]）——多桶并行交错（桶实例槽位交叉）→ VS `[桶偏移+instanceID]`（每桶连续假设）读错——**与每桶段区架构不兼容**——需每桶独立 AppendBuffer 或 StartInstanceLocation（历史回退——驱动不可靠）才可落地

## 五、后续重新规划方向

1. **主视口异常**：RenderDoc 确认方案 D 后现状（AppendBuffer/ExecuteIndirect 参数/VS 实例）——定位后修复
2. **阴影同步**：阴影桶偏移（gBucketBase）与方案 D 固定段区同步——或阴影写读一致性重设计
3. **方案 D 容量**：kSegmentSize=64 每桶上限（City 桶实例 ~20 ✓）——桶实例超限可调大（同步 CS/C++）
4. **一次 ExecuteIndirect**（几何 bindless——所有几何合并单大 VB/IB——Nanite 式）——段区架构可变动前提下的最终形态

## 六、阶段分桶理解修正（2026-08-17——外部参考 Multi-Indirect Draw.md 最新版）

> 用户纠正：分组依据不是"PSO 相近"，而是**渲染器标记本身**；"按阶段分桶" = **输出不同的 StructuredBuffer**（每阶段独立缓冲——非单缓冲内区分阶段/渲染器）。

### 6.1 分组依据 = 渲染器标记（rendererSlotIndex）
- **2026-08-17 修订**：槽位标识**上移头部** `slotRendererId[]`（命令缓冲 = 纯微操作数据包，命令内不放 rendererSlotIndex——非 `D3D12_INDIRECT_ARGUMENT_TYPE`，命令签名无法解析；见 §6.3 修订说明）
- 渲染器标记（标识 > 索引）供 VS bindless 查询/渲染器路由——渲染器按 `slotRendererId[slot]` 匹配自身槽位，定位连续命令区间

### 6.2 "按阶段分桶" = 输出不同的 StructuredBuffer
- 每个渲染阶段（Opaque/Billboard/Transparent/阴影）输出【**独立的 StructuredBuffer**】——各自的 CullOutputBuffer（头部 + 命令数组）
- **不是**单个缓冲内区分阶段/渲染器——每阶段一个独立缓冲（阶段桶 = 每阶段独立缓冲）

### 6.3 间接绘制命令结构定案（OpaqueIndirectCommand——2026-08-18 流程定案修正）

> ⚠️ **2026-08-18 定案修正**（用户定案——方向收敛）：
> - 原 `OpaqueDrawCommand`（rendererSlotIndex + DRAW_INDEXED 24B）**废弃**——rendererSlotIndex 不是
>   `D3D12_INDIRECT_ARGUMENT_TYPE`（命令签名无法解析），不能入命令
> - 原 `OpaqueCullOutputHeader`（槽位标识数组/每槽统计）**废弃**——**无桶/无槽概念**（旧版桶段区/
>   bucketIndex/槽位数组全部废弃）；命令数组紧凑（每子网格一条），渲染器分组偏移由 CPU 主线程合并时
>   前缀和确定（不入命令缓冲）
> - 命令由 **CPU 并行构建器生成完整绘制参数**（每子网格一条；CullData[索引] ↔ 命令一一对应）；
>   剔除 CS **只改 InstanceCount**（从 0 原子递增——可见实例计数）；阶段二合批 CS **取消**

```c++
// 命令缓冲 = 微操作数据包序列（OpaqueIndirectCommand，52B/条——命令签名逐条解析，顺序严格）。
// CPU 构建器生成【完整绘制参数】（每子网格一条；CullData[索引] ↔ 命令一一对应）：
struct OpaqueIndirectCommand {
    D3D12_VERTEX_BUFFER_VIEW vbView;       // 16B（← IASetVertexBuffers：VB 地址/大小/步长——CPU 预填）
    D3D12_INDEX_BUFFER_VIEW ibView;        // 16B（← IASetIndexBuffer：IB 地址/大小/格式——CPU 预填）
    D3D12_DRAW_INDEXED_ARGUMENTS drawArgs; // 20B（← DrawIndexedInstanced：静态字段 IndexCount/StartIndex/
                                           //    BaseVertex/StartInstanceLocation CPU 预填；InstanceCount
                                           //    由剔除 CS 从 0 原子递增（可见实例计数——路径一核心）；
                                           //    StartInstanceLocation = instanceDataIndex（池稳定槽位索引））
};
// 实例池 SRV（instanceBufferAddress）：常量（整个 PerInstanceData 大池子基地址，绘制期间不变）——
// 【不入命令】——ExecuteIndirect 前 CPU SetGraphicsRootShaderResourceView(3, 池基址) 绑定一次。
// 命令签名（微软对齐）：3 参数序列 [VERTEX_BUFFER_VIEW → INDEX_BUFFER_VIEW → DRAW_INDEXED]；
// ByteStride = sizeof(OpaqueIndirectCommand)（52，显式声明——不依赖手动 sizeof，避免字节填充）。
// 拓扑（IASetPrimitiveTopology）不入命令——IA 状态由 CPU 在 ExecuteIndirect 前设一次。
// 【引擎佐证 2026-08-17】：FlaxEngine CommandSignatureDX12::Finalize() 同布局——
//   VertexBufferView(slot)/IndexBufferView()/DrawIndexed()，ByteStride 累加 16+16+20 = 52B 与本结构一致。
struct OpaqueCullOutputBuffer {
    OpaqueIndirectCommand commands[]; // 微操作数据包（变长，尾部柔性数组——无头部，紧凑）
};
// ExecuteIndirect：MaxCommandCount = 命令总数（CPU 合并时 drawCommandCount）；
// ArgumentBufferOffset 按渲染器分组（CPU 前缀和确定，不入命令缓冲）
```

### 6.4 设计用意
- **快速定位**：头部立即可知每渲染器槽实例数 → 快速计算段起始偏移（slotStartOffset——命令数单位）
- **独立消费**：ExecuteIndirect 针对**每个渲染器槽独立发起**（ArgumentBufferOffset = header 大小 + slotStartOffset×52）并精确控制命令数
- **便于调试**：头部直接提供每槽统计
- **每槽一条命令**（InstanceCount = 槽实例数——非每桶多段——静态/动态分离）

## 七、两段模式数据流（CPU/GPU 协作——2026-08-17 补充）

> 参考外部文档两段模式（CS 剔除后 CS 合批）——CPU 轻量化（构建器不合批）+ GPU 合批（第二阶段打包）。

### CPU/GPU 协作步骤 + 每步产出

| 步骤 | CPU/GPU | 内容 | 产出 |
|:--|:--|:--|:--|
| **1** | **CPU（并行构建器）** | ECS 实体 → 连续逐实体渲染项（gInstanceData 扁平：VB/IB 地址/索引计数/材质索引/剔除数据 + gRendererSlotMap[] 实例→rendererSlotIndex 映射）——**不合批** | 逐实体渲染项（扁平——天然并行） |
| **2** | **CPU（组装）** | 多个构建器结果拼接（连续——统一） | 统一扁平实例数据（gInstanceData[] 全量） |
| **3** | **CPU（统一上传）** | gInstanceData[] → GPU（UPLOAD → DEFAULT SRV） | gInstanceData（GPU 侧——CS 剔除输入） |
| **4** | **GPU（阶段一 CS 剔除+计数）** | 视锥/HZB 剔除 → 每可见实例算 rendererSlotIndex → InterlockedAdd(gSlotCounter[slot]) → gVisibleList[] | **gSlotCounter[]**（每渲染器槽可见实例数）+ **gVisibleList[]**（可见实例索引） |
| **5** | **GPU（阶段二 CS 合批打包）** | 前缀和 gSlotCounter → gSlotStartOffset[] → 处理 gVisibleList[] → 组装命令缓冲（**纯微操作数据包 D3D12_DRAW_INDEXED_ARGUMENTS[]，20B/条**——从 gInstanceData 读静态字段——InstanceCount 填充；2026-08-17 修订：rendererSlotIndex 已移出命令，槽位信息在头部 slotRendererId[]）→ pArgumentBuffer | **OpaqueCullOutputBuffer**（头部 + 命令缓冲 20B/条——每渲染器槽段区）+ **gSlotStartOffset[]**（每槽偏移——命令数单位） |
| **6** | **CPU/GPU（ExecuteIndirect 每渲染器槽）** | 读头部（slotStartOffset/slotInstanceCount/slotRendererId）→ ExecuteIndirect（每槽段区——ArgumentBufferOffset = header 大小 + slotStartOffset×52；MaxCommandCount = slotInstanceCount）→ VS bindless 查询（按槽位标识匹配渲染器）→ 绘制 | **渲染帧（G-buffer）** |

### CPU 压力减轻（两段模式核心）
```
CPU 从"合批 + 参数生成"（重——桶聚合/前缀和/静态字段/每桶上传）
→ 简化为"逐实体转换 + 拼接上传"（轻——纯转换/无合批/并行）
合批与参数生成【下移到 GPU 第二阶段】（CS 并行——分类合批——渲染器槽分组）
→ CPU 只做线性转换/组装（O(实体) 简单工作）——GPU 承担合批/打包（O(可见实例) 并行）
```

## 八、CS 剔除输出精简调整（2026-08-17——对比大型引擎后定案）

> 用户调整（对比大型引擎 vs 现状）：CS 剔除输出应为**极其精简的结构**（纯索引列表——无分类无段）——现有 CS 剔除中的"段"（桶段/段偏移）明显多余——阶段二利用 gInstanceData[] 补全绘制命令参数——CS 剔除可与构建器并行（不必在 CPU 拆出剔除数据）。

### 8.1 调整（对比结论）
| 项 | 大型引擎（UE） | 现状（回退后） | 调整 |
|:--|:--|:--|:--|
| CS 剔除输出 | 精简可见索引列表（gVisibleList[]——无分类无段） | 命令段 + 桶偏移表 + 段偏移表（分类在剔除时） | **输出精简索引列表**（移除段/分类） |
| 分类/合批 | 阶段二（gInstanceData 补全 + 分类合批 rendererSlotIndex） | 剔除时（桶段——CPU 桶聚合） | **分类移到阶段二** |
| 构建器 | 不合批（扁平——并行——剔除数据内联） | 做合批（CPU 开销）+ CPU 拆剔除数据 | **不合批 + 剔除数据内联** |
| CS 剔除与构建器 | 并行（剔除消费内联剔除数据） | 串行（构建器→剔除——CPU 拆数据） | **并行**（CPU 不必拆） |

### 8.2 调整后数据流（CPU/GPU 协作）
```
CPU：
  ① 并行构建器：ECS 实体 → 连续逐实体渲染项（gInstanceData 扁平——VB/IB 地址/索引计数/
     材质索引 + 【内联剔除数据】——不合批——渲染器标记 rendererSlotIndex 关联）
  ② 组装：多构建器结果拼接（统一扁平）
  ③ 统一上传：gInstanceData → GPU
GPU（两段模式）：
  ④ 阶段一 CS 剔除：视锥/HZB 剔除 gInstanceData → 【gVisibleList[]（精简可见索引列表——
     无分类无段——纯可见性）】
  ⑤ 阶段二 CS 合批打包：gVisibleList[] + gInstanceData[] → 分类（rendererSlotIndex）→
     从 gInstanceData 读 IndexCount/StartIndex/VB/IB 地址 → 补全 OpaqueDrawCommand → pArgumentBuffer
     （OpaqueCullOutputBuffer——每渲染器槽段区 + gSlotStartOffset）
CPU/GPU（渲染消费）：
  ⑥ ExecuteIndirect 每渲染器槽（header 大小 + slotStartOffset×52）→ VS bindless（按槽位标识匹配渲染器）→ 渲染帧
```

### 8.3 影响（现有 CS 剔除的段移除）
- gBucketMap（桶段映射）/桶偏移表/段偏移表/桶分类——**CS 剔除不再需要**（剔除只输出可见索引——分类/合批在阶段二）
- 现有 AppendToBucket（桶段写命令）→ 简化为 AppendToVisibleList（原子追加可见索引）

## 九、索引与并行构建器方案定案（2026-08-17——讨论结果）

> 讨论结论：可见性列表存储【索引】（globalInstanceIndex——非 EntityID）；并行构建器的索引计算采用"区间偏移"方案（免复杂原子索引）。

### 9.1 可见性列表存储索引（定案）
- 可见性列表 = `gVisibleList[]`（**globalInstanceIndex 索引**——非 EntityID）
- **当前适用性高**：打包 CS 拿到索引 → 直接访问 `gInstanceData[索引]`（VB/IB 地址/材质槽/绘制参数）→ 生成 OpaqueDrawCommand
- 注：EntityID 方案（未来动态组件查询）备选——当前静态数据用索引更直接

### 9.2 构建器产出顺序对应
- 构建器产出 **culldata + gInstanceData 渲染项——顺序对应**（`culldata[i]` ↔ `gInstanceData[i]`）
- CS 剔除消费 culldata（位置/半径）——可见索引即 gInstanceData 索引（打包 CS 直接索引）

### 9.3 并行构建器索引计算（方案 B 选定——区间偏移）
- **方案 B（选定——更简单）**：每帧统计桶长度（渲染项大小）→ **构建器运行前设置偏移量** → 每个构建器的区间可确认（`索引 = 构建器偏移 + 局部索引`）——**免复杂原子索引计算**
- **方案 A（备选）**：原子化计数器（InterlockedAdd——应对并行化索引问题——避免索引计算异常）——复杂度较高，方案 B 已覆盖（区间预分配）
- **材质桶每帧更新（2026-08-17 补充——用户纠正"非上帧"）**：材质桶（m_buckets——shaderType → 可见条目）**每帧 Dispatch 更新（构建器执行之前）**——区间偏移容量 = **当帧材质桶大小**（每帧最新——构建器前已更新）——**不存在"上帧区块"**——每帧：Dispatch（材质桶）→ 材质桶容量 → 构建器排序 + 起始点 → 并行构建器 → 组装（顺序一定）

### 9.4 数据流（索引方案整合）
```
CPU（每帧——材质桶在构建器前更新）：
  ① Dispatch：材质桶（m_buckets——每帧更新——构建器前）
  ② 材质桶容量 → 构建器排序 + 起始点（区间偏移——当帧容量）
  ③ 并行构建器（区间独立）：ECS 实体 → 扁平渲染项（culldata + gInstanceData——
     顺序对应（culldata[i] ↔ gInstanceData[i]）——索引 = 构建器偏移 + 局部）
  ④ 组装：多构建器结果按排序拼接（统一扁平——索引连续——顺序一定）
  ⑤ 统一上传：culldata + gInstanceData → GPU
GPU：
  ⑥ 阶段一 CS 剔除：culldata 剔除 → gVisibleList[]（可见 globalInstanceIndex——精简索引）
  ⑦ 阶段二 CS 合批打包：gVisibleList[] → gInstanceData[索引] 补全命令（分类 rendererSlotIndex）→ pArgumentBuffer
  ⑧ ExecuteIndirect 每渲染器槽 → VS bindless → 渲染帧
```

## 十、索引定案修正：可见性列表输出 **CullData 索引**（2026-08-17 晚——用户纠正）

> ⚠️ **修正 §9.1**：可见性列表**不能输出实例索引（instanceDataIndex）**，必须输出 **CullData 索引**——否则合并阶段（阶段二 CS）无法拼接命令。

### 10.1 原因：合并阶段从 CullData 读引用字段
阶段二合批 CS 拼接 `OpaqueDrawCommand` 需要三个引用字段，**全部在 CullData 中**（不在 InstanceData）：
- `meshletIndex` → 渲染项数据库主键（VB/IB 区间）
- `bucketIndex` → 材质/渲染器槽（分类 rendererSlotIndex）
- `instanceDataIndex` → 场景 InstanceDataPool（矩阵——补 InstanceCount/绘制）

若 `gVisibleList[]` 只存 `instanceDataIndex`，合并 CS **拿不到 meshletIndex/bucketIndex** → 无法拼接命令。

### 10.2 定案（当前 HLSL 已实现）
```hlsl
// 阶段一 CS（InstanceCulling.cs.hlsl）——已就绪
WriteVisibleList(inst, dtid.x);   // dtid.x = gCullData 下标（CullData 索引——非 instanceDataIndex）
```
- `gVisibleList[]` = `[0]` 计数头 + `[1..]` **gCullData 下标**（乱序——线程完成顺序不定）
- 合并阶段：`gCullData[gVisibleList[i]]` → 读 meshletIndex/bucketIndex/instanceDataIndex → 拼接命令
- 与 UE `InstanceIdBuffer` 对齐的语义是"**CullData 索引**"（指向剔除输入数组），非扁平实例索引

### 10.3 消费链（修正后）
```
gVisibleList[i] → gCullData[索引] → {meshletIndex, bucketIndex, instanceDataIndex}
    → meshletIndex/bucketIndex → OpaqueDrawCommand 静态字段 + 分类
    → instanceDataIndex → gInstanceData[索引]（矩阵）
```

## 十一、双轨制定案（新旧渲染路径资源管理差异——2026-08-17）

> 新旧两种渲染路径在资源管理上的核心差异：**旧模式矩阵直接驱动（不池化）vs GPU 驱动模式池化管理**。

| 维度 | 旧渲染项模式（CPU 驱动） | GPU 驱动模式（间接绘制 + 池） |
|:--|:--|:--|
| 矩阵存储 | **直接持有**（渲染项/常量缓冲），每帧 CPU 更新 | **池管理**（`InstanceDataPool` 槽位），`instanceDataIndex` 间接引用 |
| 生命周期 | 随渲染项创建/更新/销毁，显式即时 | 池分配/释放保证稳定唯一索引 |
| 数据流 | CPU 直接设置 CBV/根常量（直接控制） | 矩阵在大 GPU 缓冲，池槽位定位（间接引用） |
| 适用场景 | **少量复杂**实体（高频更新、复杂逻辑）——不走 GPU 剔除，实体不多收益可忽略 | **海量**实例（剔除收益 > 管理开销） |

对齐大型引擎：UE `FPrimitiveSceneProxy`（传统路径直接持有 FMatrix 每帧更新 CBV）vs Nanite `FInstanceSceneDataBuffers`（池管理）。

**路由依据**：构建器按实体类型/数量决定走哪条路——旧轨（块/特殊物体，矩阵上层逻辑直接驱动、不池化）+ 新轨（城市/植被海量实例，池化 index 稳定）。两轨共存，无需强制迁移。

## 十二、CS 阶段一现状（2026-08-17 晚——已就绪）

| 项 | 状态 |
|:--|:--|
| 输入：`gCullData`（t0）/ `gHzb`（t1）/ `CullParams`（b0） | ✅ 构建器产出 → Editor 上传 → 地址送回剔除层（门面/执行层持有） |
| 输出：`gVisibleList`（u0） | ✅ `[0]` 计数头 + `[1..]` **CullData 索引**（`WriteVisibleList(inst, dtid.x)`） |
| 三分支（主视口/阴影/光源） | ✅ 共槽 u0 换数据（AppendBuffer / ShadowAppend[li] / LightAppend） |
| 桶资源清理 | ✅ IndirectArgs/每桶 UAV/桶偏移表全部移出（CS 无桶分段） |
| 资源层 | ✅ 只保留 task 可见性列表 + CullParams + 清零缓冲（帧内生命周期） |
| 待推进 | **2026-08-18 定案修正**：阶段二合批 CS **取消**（合并渲染器不再需要）——命令由 CPU 构建器生成完整绘制参数，剔除 CS 只改 InstanceCount（见 §十三） |

## 十三、流程定案修正：CPU 生成完整命令 + CS 只改 InstanceCount（2026-08-18）

> **用户定案（方向收敛）**：不走 Nanite 式"间接绘制全期望 GPU 得到"的模式（有局限性）；旧版
> （b2b6002 CPU 预填静态字段 + CS 原子加 InstanceCount）可走但不符合期望——期望是 **GPU 处理好
> 趋于完整的绘制参数**（命令含 VB/IB 完整绑定），同时 **无桶概念**（旧版桶段区/bucketIndex/槽位数组
> 全部废弃——比暂存区更进一步）。

### 13.1 数据流（定案）

```
[CPU 并行构建器]（每子网格颗粒度，输出一对数据）
  实体A → 子网格1 → (CullData₁, DrawCommand₁)
  实体A → 子网格2 → (CullData₂, DrawCommand₂)
  实体B → 子网格3 → (CullData₃, DrawCommand₃)
        ↓
[CPU 主线程合并]
  CullData[]    = [CD₁, CD₂, CD₃, ...]     ← 顺序严格对应（子网格级别一一对应）
  DrawCommand[] = [DC₁, DC₂, DC₃, ...]     ← 完整绘制参数（VB/IB 地址、索引计数等合批后结果）
  drawCommandCount = 命令总数 → ExecuteIndirect MaxCommandCount
  渲染器分组偏移 = 前缀和（每渲染器 ArgumentBufferOffset 确定——不入命令缓冲）
        ↓
[GPU]
  CullData[] → 剔除 CS → 按 CullData 索引【InterlockedAdd(DrawCommand[同索引].InstanceCount, 1)】
  DrawCommand[] → ExecuteIndirect（MaxCommandCount = 命令总数；ArgumentBufferOffset 按渲染器分组）
```

### 13.2 与旧版/暂存区对比

| 维度 | 旧版（b2b6002）/暂存区 | **定案（2026-08-18）** |
|:--|:--|:--|
| 命令生成 | CPU 预填静态字段 + CS 原子加 InstanceCount | CPU 构建器生成**完整绘制参数**（VB/IB 入命令 52B） |
| VB/IB | CPU 每槽绑定（命令内无） | **命令内**（每子网格独立 VB/IB） |
| 桶/槽 | **有桶**（kMaxCullBuckets/桶段区/bucketIndex/桶偏移表） | **无桶/无槽**（紧凑命令数组，渲染器分组 CPU 前缀和） |
| 阶段二合批 CS | 无（旧版无阶段二）→ 中途设想有 → **取消** | **取消**（CS 只改 InstanceCount） |
| gVisibleList | 可见索引列表（阶段二模式产物） | 不需要（CS 直接改 InstanceCount，无列表输出） |
| GPU 工作 | 逐实例剔除+计数+写索引 | **逐实例剔除+仅原子计数 InstanceCount**（轻量） |

### 13.3 输入输出结构变动

- **输入**：`CullData[]`（剔除输入——worldPos/radius/meshletIndex/instanceDataIndex 等；**无 bucketIndex/slotIndex**）+ `DrawCommand[]`（OpaqueIndirectCommand 52B——CPU 生成完整绘制参数，与 CullData 索引一一对应）
- **剔除 CS 输出**：修改 `DrawCommand[同索引].drawArgs.InstanceCount`（从 0 原子递增——可见实例计数）
- **ExecuteIndirect**：命令签名 3 参数 [VBV→IBV→DRAW_INDEXED]（ByteStride=52）；MaxCommandCount = 命令总数；实例池 SRV 基址/拓扑由 CPU 绑定一次
