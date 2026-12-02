# 三阶段 GPU 紧缩（Three-Pass Compact）

> 状态（2026-12-01 建档）：✅ 现行实现。命名来自 `Shaders/InstanceCulling.cs.hlsl` 头部注释
> （"三阶段 GPU 流式压缩（2026-08-23 用户定案，ThreePassCompact.md）"）——该引用长期指向一份**不存在的文档**，
> 本文按代码现状补齐。
>
> 关联：`CullingPipeline.md`（剔除总览）、`S5_HZBOcclusion.md`（HZB 遮挡）、`S7_ShadowCulling.md`（三阶段在阴影的应用）、
> `BlockBaking.md`（为何"烘焙命令参数"大半作废）、`StaticEntityPersistentBuffer.md`（大池与本文的关系）。

---

## 1. 要解决的问题

GPU 剔除是**逐实例**的，绘制是**逐批**的，两者是 N:1 映射：

- 剔除后同一批内的可见实例**不连续**（如 0, 5, 7 可见，1~4/6 不可见）；
- 而 `ExecuteIndirect` 的 `InstanceCount` 只能表达"从 `StartInstanceLocation` 起连续 N 个实例"。

两种解法：

| 解法 | 做法 | 问题 |
|:--|:--|:--|
| 间接寻址 | VS 里 `instanceID → 可见列表 → 实例索引 → 取实例` | 每实例多一次 4B 间接 load；早年实现过 |
| **紧缩（本文）** | CS 把可见实例**物理拷贝**成连续紧凑列表，VS 直接连续读 | 每帧多一遍拷贝（实例数 × `sizeof(InstanceData)`） |

当前采用**紧缩**：绘制源是每帧重排的紧凑列表，VS 读取无间接寻址。

---

## 2. 三阶段分工

| 阶段 | 文件 | 输入 | 输出 |
|:--|:--|:--|:--|
| **一：剔除 + 计数** | `Shaders/InstanceCulling.cs.hlsl` | `t0 gCullData`（每实例 64B）、`t1 gHzb`（数组纹理）、`b0 CullParams` | `u1 gGroupCounts[cmd]`（每批可见计数）、`u2 gVisibleList[]`（`uint3(groupId, srcSlot, viewBit)`）、`u3 gVisibleCount` |
| **二：前缀和** | `Shaders/InstanceCullPrefixSum.cs.hlsl` | `b0 CullParams.gBatchCount`、`u1 gGroupCounts` | `u4 gGroupOffsets[cmd]`（每批紧凑列表起始）、`u5 gGroupAtomic`（清零，供阶段三） |
| **三：填充紧凑列表 + 回填命令** | `Shaders/InstanceCullCompact.cs.hlsl` | `t0 gSourceInstanceData`（root SRV，源实例段固定地址）、`u0 gVisibleCount`、`u1 gGroupAtomic`、`u2 gDrawCommands`、`u3 gCompactInstanceList`、`u4 gGroupOffsets` | 紧凑列表连续填充；回填命令 `InstanceCount=groupCounts` / `startInst=StartInstanceLocation=groupOffsets[cmd]` |

前缀和规模 = **批数（命令数）**，通常几十~几百，单线程串行即可（并行 Blelloch 无必要）。

阶段三的写入位置：
`gCompactInstanceList[groupOffsets[cmd] + 组内原子序号] = gSourceInstanceData[srcSlot]`

绘制端（`Shaders/color.hlsl`）：
`InstanceData inst = gCompactInstanceList[gStartInstance + instanceID];`

---

## 3. 数据结构（跨端一致，改字段必须四端同步）

| 结构 | 大小 | 关键字段 | 定义处 |
|:--|--:|:--|:--|
| `CullData` | **64B** | `worldPos` / `viewMask` / `castsShadow` / **`groupId`（段内命令索引）** / **`srcSlot`（源实例段内位置）** / `aabbMin` / `aabbMax.w=radius` | `Engine/Renderer/CullingLayer/CullData.h` ↔ CS 同名 struct |
| `InstanceData` | **160B** | `World`(64) / `WorldInvTranspose`(64) / `MaterialIndex` / `ReceiveShadow` / `ProbeIndex` / `pad0` / `BillboardParams` | `FrameResourceTypes.h` ↔ `Shaders/InstanceData.hlsl` |
| `OpaqueIndirectCommand` | **56B** | `vbView`(16) + `ibView`(16) + `startInst`(4，CONSTANT → 根参数) + `D3D12_DRAW_INDEXED_ARGUMENTS`(20) | `OpaqueRenderItemBuilder.h` |
| `CullParams` | 24B | `screenSize` / `instanceCount` / `gViewCount` / `segmentCount` / `batchCount` | `CullData.h` |

**布局铁律**：HLSL **禁止用数组做填充**（元素按 16B 对齐会把后续字段整体顶开，而两侧 `sizeof` 仍相等、断言查不出）。

---

## 4. 段表：多构建器共存的关键

多个构建器（不透明 / 公告牌 / 水 / …）各自产出一段 CullData 与一段命令，FrameSync 拼接成全局数组，并用**两张一维前缀和段表**定位：

```
CullData 全局数组：[ 段0 | 段1 | ... ]
命令     全局数组：[ 段0 | 段1 | ... ]

CullSegTable[seg]   = 该段 CullData 结束位置（前缀和）
BatchSegTable[seg]  = 该段命令结束位置（前缀和）
```

CS 阶段一定位命令：
```
cmdGlobalIndex = BatchSegTable[seg-1] + CullData.groupId     // groupId 是"段内"命令索引
```
`segmentCount == 1` 时退化为 `groupId` 即全局命令索引（不访问段表）。

命令字节偏移（CPU 侧，`EditorRenderPipelineSystems.cpp:154-158`）：
```
cmdByteOffset = (drawCommandsUAVAddr - resourceBase) + globalCommandOffset × sizeof(OpaqueIndirectCommand)
```

---

## 5. 硬约束（踩过的坑）

1. **`gStartInstance` 必须走命令签名的 CONSTANT，不能用 `StartInstanceLocation`**
   本机驱动实测 `SV_InstanceID` **不含** `StartInstanceLocation`（累计两次实测，含"标准模式"），
   偏移一律经 `INDIRECT_ARGUMENT_TYPE_CONSTANT` → 根常量 → `b4 gStartInstance` 由 VS 显式叠加；
   `StartInstanceLocation` 保持 0。
2. **t12 是 root SRV（裸 GPU 地址）**：绑 0 会让 GPU 从地址 0 读实例 → 页错误/设备移除。
   紧凑列表未分配（空批次帧）时必须**整帧跳过绘制**。
3. **阶段三的越界防护**：`groupId >= gBatchCount || srcSlot >= (1u<<24)` 时丢弃该实例——
   上游错位产生的垃圾值若直接用于原子写会打穿缓冲（TDR）。
4. **命令缓冲必须是 UAV 资源**（`DrawCommandsUAV`）：upload 堆的 CPU 模板不能做
   `NON_PS_RESOURCE → INDIRECT_ARGUMENT` 屏障；回填也写在 UAV 那份上。绘制前后对称：
   `UNORDERED_ACCESS → INDIRECT_ARGUMENT → UNORDERED_ACCESS`。
5. **`groupId` 语义与实例段无关**：它只表达"段内命令索引"；`srcSlot` 才是源实例段内的位置。

---

## 6. 与"持久实例大池"的关系（2026-12-01 说明）

阶段三**只解决"不连续"**，不解决"实例数据放哪儿"。因此：

- 把全场景实例一次性上传为**持久 source 段**（大池）**不能省掉紧凑拷贝**——紧凑列表仍必须每帧重建（可见集合每帧变）；
- 大池能省的是：每帧合并拼接 + 全量上传 + Builder 逐实例组装；
- 代价：`srcSlot` 语义要从"合并段内位置"改为"池内稳定索引"，且阶段三**单源绑定**
  （`SetInstanceSegmentAddr` 只有一个地址）需要"同池分区"或"阶段三跑两遍"。

详见 `StaticEntityPersistentBuffer.md` 的「大池与三阶段紧缩的冲突」一节；结论是**当前不做**。

---

## 7. 代码索引

| 环节 | 位置 |
|:--|:--|
| 阶段一 CS | `Shaders/InstanceCulling.cs.hlsl`（`CountVisible` + `CSMain`） |
| 阶段二 CS | `Shaders/InstanceCullPrefixSum.cs.hlsl` |
| 阶段三 CS | `Shaders/InstanceCullCompact.cs.hlsl` |
| CullData/参数结构 | `Engine/Renderer/CullingLayer/CullData.h` |
| 阶段调度与资源 | `Engine/Renderer/CullingLayer/CullingLayer.cpp`、`CullingResourceManager.cpp` |
| 段表拼接 + 实例合并上传 | `Editor/EditorLib/Core/Systems/EditorRenderBuilderSystems.cpp`（`EditorFrameAccumFlatten` + FrameSync 回调） |
| 命令与批次模式 | `Engine/Renderer/RenderItemBuilder/OpaqueRenderItemBuilder.cpp`（`m_pendingBatches`、`srcSlot=inBatchIdx`） |
| 间接绘制 | `Editor/EditorLib/Core/Systems/EditorRenderPipelineSystems.cpp`（不透明 / 公告牌各一处 `ExecuteIndirect`） |
| VS 读取紧凑列表 | `Shaders/color.hlsl`（`gCompactInstanceList[gStartInstance + instanceID]`） |
