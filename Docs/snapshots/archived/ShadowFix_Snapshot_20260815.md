# 阴影修正快照 — 2026-08-15

> 状态：**阴影基本修正（用户确认）**——InstanceData 布局统一 / texel 对齐 / gBucketBase 每桶 CBV 偏移 /
> 阴影专用整体区间 args / 边界淡出五链路落地。剩余：相机跟随调整（正交投影平移到相机观察点）待实施。
> 相关：`Docs/bugs/BugFix_ShadowMap_SubMeshSplit_StaticArgs.md`（子网格割裂修复）、
> `Docs/todos/ShadowCameraFollow_Replan.md`（相机跟随方案重规划）、
> `Docs/architecture/culling/S7_ShadowCulling.md`（阴影剔除架构）、
> `Docs/bugs/BugFix_FrameSync_BucketMapSegmentDiscontinuity.md`（桶段连续历史根因）、
> `Docs/bugs/BugFix_L2c_InstanceCulling_ContentCorruption.md`（L2c 内容损坏排查链）

## 〇、当前状态（2026-08-15）

- **阴影贴图子网格割裂已修复**（用户确认"阴影基本算修正了"）——多材质建筑物整体入影，本体/顶部阴影连续
- **相机角度导致部分子网格阴影不绘制**已缓解（边界淡出 + 正交盒扩大 300/600）——残余硬切待相机跟随调整根治
- 待办：相机跟随方案（正交投影平移到相机观察点，方向光无位置）——见 ShadowCameraFollow_Replan.md

## 一、五链路修正（2026-08-14 ~ 08-15）

| # | 链路 | 修复 | 文件 |
|---|------|------|------|
| 1 | **InstanceData 布局统一** | 抽离公共 `InstanceData.hlsl`（World/WorldInvTranspose/MaterialIndex/ReceiveShadow/ProbeIndex/pad0，144B 16B 对齐）——Shadow/color/DrawNormals/probe_capture/skinned 5 着色器 include 替换各自重复定义（Shadow.hlsl 曾遗留 pad[2] 旧结构未同步 ProbeIndex → 布局漂移） | `Shaders/InstanceData.hlsl`（新） |
| 2 | **texel 对齐** | ComputeDirShadowMatrix 正交盒中心 `std::round(center/texelWorld)*texelWorld` snap 到阴影贴图像素网格（UE PreShadowTranslation 同款）——消除相机移动 sub-texel 投影抖动；范围扩大 30→300/35→600（精度不敏感） | `LightManager.cpp` |
| 3 | **gBucketBase 每桶 CBV 偏移** | 阴影 VS `gShadowAppend[gBucketBase + instanceID]`（对齐主视口 color.hlsl 2026-08-09 方案 A 教训：StartInstance 直索引依赖驱动不可靠）——此前裸索引取全局第 0 起实例 → 世界矩阵错；根签名 slot 5 = b4 CullParamsL2c，Editor 每桶 ObjectCB 分配 | `Shadow.hlsl`、`ShadowRenderer.h/.cpp`、`Editor.cpp` |
| 4 | **阴影专用整体区间 args** | 新增 `m_shadowBucketArgsUp` 缓冲 + `SetShadowBucketDrawArgs`（每桶 {StartIndex=0, IndexCount=mesh 总索引}）——DispatchCulling 阴影分支 COPY 源从主视口 bucketArgsUp（子网格区间）切换；此前多材质建筑物按桶拆分绘制 → 子网格割裂 | `CullingResourceManager.h/.cpp`、`CullingLayer.h/.cpp`、`CullingRenderer.cpp`、`Editor.cpp` |
| 5 | **边界淡出** | ShadowSampling.hlsl SampleDirShadow：UV 距 [0,1] 边界 < 2 texel 时 fadeFactor 平滑过渡到无阴影（1.0）——消除"相机角度导致子网格阴影硬切消失"（正交盒边缘） | `ShadowSampling.hlsl` |

## 二、架构支撑改动（同一窗口期）

- **UAV 共槽**（2026-08-14）：u0/u1 主视口与阴影共用槽位换数据（写入目标由绑定确定），根签名 9→7 参数
- **Dispatch 独立阶段**（2026-08-14）：RenderPhase 新增 Dispatch（先于 PrePass），阴影渲染数据依赖显式串行
- **阴影独立渲染项**（2026-08-15 方向三）：ShadowRenderItemBuilder 消费桶 + castsShadow 过滤 → m_shadowBucketItems[桶编号]——阴影渲染不再依赖主视口 m_opaqueQueue 遍历顺序
- **单桶化尝试**（2026-08-15）：曾改阴影只写主桶——用户实测无效回退（拆桶非错乱根因，恢复多桶循环）

## 三、根因链总结（阴影错乱 = 两大根本原因）

> 2026-08-15 用户定案提炼：**根本原因 = ①结构体不匹配（InstanceData 布局漂移）+ ②与主视口不匹配的偏移策略**。
> 其余为衍生/加剧因素（texel 抖动、盒边缘硬切）。

1. **① 结构体不匹配**（InstanceData 布局漂移）：Shadow.hlsl 遗留 `pad[2]` 未同步 ProbeIndex
   （65808a4 引入时遗漏）→ 阴影读取全局 InstanceData 段按旧布局解析 → 字段错位/实例数据错乱
   （修复：抽离公共 InstanceData.hlsl，5 着色器统一 include）
2. **② 与主视口不匹配的偏移策略**（VS 间接索引桶偏移）：主视口 `gAppendBuffer[gBucketBase + instanceID]`
   （每桶 CBV 显式加桶偏移——2026-08-09 已证 StartInstance 直索引依赖驱动不可靠），阴影却用
   `gShadowAppend[instanceID]`（裸索引取全局第 0 起实例）→ 世界矩阵错 → 阴影位置错乱
   （修复：阴影 VS 对齐主视口 `gShadowAppend[gBucketBase + instanceID]` + 根签名 b4 槽位 + Editor 每桶 CBV）
3. **③ 衍生：桶段静态字段错误来源**（COPY 主视口子网格区间）→ 多材质拆分绘制 → 割裂
   （修复：阴影专用整体区间 args 缓冲）
4. **④ 加剧：无 texel 对齐**——相机移动 sub-texel 抖动（修复：PreShadowTranslation 同款 snap）
5. **⑤ 观感：盒边缘硬切**（UV 越界 return 1.0 无淡出）→ 相机角度导致子网格阴影消失（修复：边界淡出）

## 四、剩余事项

- [x] 相机跟随调整：正交投影平移到相机观察点（方向光无位置，偏移语义）——ShadowCameraFollow_Replan.md（已实施 2026-08-15）
- [x] 人工编译验证五链路（用户运行确认"阴影基本修正"）
- [x] 深度偏置调优（Bias 0.0001→0.005 / NormalBias 0.0001→0.02，对齐点/聚光量级，消除 acne）
- [x] City 场景 castsShadow 批量标记（除地块-树-山外全部投射阴影，3025 处 true——改场景 JSON，非构建器）

> **2026-08-15 结论（用户定案）：桶编号确定性不是影响渲染效果的主要原因**——静止时桶编号序列恒定
> （ShadowArgsHash/bucketHash 均恒定），方向一（unordered_map 迭代 → 固定槽位）非渲染效果主因，
> 暂不实施（如需可从架构稳健性角度择期推进，非渲染正确性问题）。
> 帧率下降（GPU 利用率 ~20%、CPU ~40% 计算压力）为当前待查项——疑似多余计算（dispatch 任务/
> 参数上传/CPU 侧逐帧构建），见 ShadowFix_Snapshot 后续记录。
