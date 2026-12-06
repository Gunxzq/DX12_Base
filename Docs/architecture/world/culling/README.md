# 剔除系统文档总览（Culling — 按阶段）

> 2026-08-27 整理。本目录文件按**现行无桶流程剔除链路阶段**定位。
> 阶段模型基于 `Editor/EditorLib/Core/Systems` 实证（2026-08-27 调查）+ 用户确认的链路描述。
> 命名定案（2026-08-27 已执行）：**总览类文档不编号**（`CullingBlueprint.md` S0 总蓝图、`CullingPipeline.md`
> S1~S5 管线总览），**具体阶段文档带阶段前缀**（`S1_SpatialCulling.md` / `S5_HZBOcclusion.md` / `S7_ShadowCulling.md`）。

---

## 现行剔除链路（无桶流程，2026-08-18 定案）

> S2/S3/S4/S6 属**渲染管线阶段**（见 `../rendering/` 簇），此处列出仅为链路完整；
> **完整时间线（L1 粗筛 → CulledSet → 构建分桶 → L2 三阶段 → 渲染器选择 → 绘制）见 `../rendering/SceneRenderingFlow.md`**
> （2026-12-02 建档）：本目录描述"剔除各阶段内部怎么做"，那篇描述"剔除结果如何流向构建与绘制"。
> culling/ 目录文件覆盖 S0/S1/S5/S7（+ S1~S5 总架构）。

```
S0 总蓝图            L1/L2/L3 三层模型（历史蓝图，L2 数据流已被无桶流程取代）
   ↓
S1 L1 CPU 空间粗筛   SpatialHashGrid 块划分（双轨制 Build/AddEntity）→ 串行 QueryAllFrustums
                    → 粗筛候选集（块条目 {blockIndex, clusterBounds, sceneId}）
   ↓
S2 材质分桶          ShaderRoute → RenderSlotCache 材质槽（按渲染器划分）
   ↓
S3 CPU 构建器（并行） EditorBuild*（Worker）消费桶 → CullData[]（逐实例 1:1 不合批，
                    groupId = 段内命令索引）+ IndirectCommand[]（每 BatchKey 一条完整命令）
   ↓
S4 拼接上传          FrameSyncAccumFlatten → SetCullData + SetSegmentTables
                    （culldata 段表 + 批次段表两张 SRV）
   ↓
S5 GPU 剔除 CS       DispatchCulling：逐实例视锥 + HZB 遮挡（消费上一帧 HZB）
                    → CullResult + InstanceCount 原子累加
   ↓
S6 间接绘制          一次 ExecuteIndirect（MaxCommandCount=总命令数，InstanceCount=0 批次自动无绘制）
   ↓
S7 阴影剔除          每光源独立 dispatch（cullTask=1），输入 = 大一统候选集
                    —— ✅ 2026-12-03 **已回归**：独立阴影构建器（每几何一条整索引区间命令）
                       作为段表第三段（opaque | billboard | shadow），阴影 pass 按段表区间
                       ExecuteIndirect，数据源 = 光源视口（view1）自己的命令流/紧凑实例
                    —— 2026-08-27 改造定案：gViewMask 统一 32 位掩码 + ViewFrustumData 每视口数组 + CullParams 瘦身
                       + HZB 改 Texture2DArray（Slice=视口索引）+ 掩码随 gVisibleList(uint3) 三元组承载
                       （详见 S7_ShadowCulling.md「改造定案」节，已落地）
                    —— ⏸ 2026-08-18 ~ 2026-12-03 期间停用状态已解除（原"注释停用，尚未回归"为历史）
```

---

## 文件 → 阶段映射

| 文件 | 阶段 | 状态（2026-08-27） |
|:--|:--|:--|
| `CullingBlueprint.md` | S0 总蓝图（L1/L2/L3 三层模型） | 📋 历史设计蓝图（L2 数据流已被无桶流程取代，保留为历史） |
| `S1_SpatialCulling.md` | S1 CPU 空间粗筛（空间哈希 + Raycaster） | ⚠️ 历史设计方案（核心思路已落地为 `SpatialHashGrid`） |
| `CullingPipeline.md` | S1~S5 管线总架构（管道/生产者边界） | ⚠️ 部分过时（桶接口废弃，框架仍有效） |
| `S5_HZBOcclusion.md` | S5 GPU 剔除（L3 HZB 遮挡层） | ✅ 活跃（2026-08-27 验证：剔除能力完全正常化，City 60 / City4 50 FPS） |
| `S7_ShadowCulling.md` | S7 阴影剔除（每光源 dispatch） | ✅ **2026-12-03 已回归**：`ShadowRenderItemBuilder` 段（每几何整区间命令 + 每实体一条实例）→ 段表第三段 → 阴影 pass 消费 view1 本段命令（详见文档「回归实施（2026-12-03）」节 + `Docs/bugs/BugFix_ShadowBuilderSegment_20261203.md`）；2026-08-27 改造定案（gViewMask/ViewFrustumData/CullParams 瘦身/HZB Texture2DArray/gVisibleList(uint3)）均已落地；2026-08-18 起"注释停用"为历史状态 |
| `PerViewResources.md` | **独立视口独立资源设计**（每视口自己的命令/计数/紧凑列表） | ✅ 2026-12-02 设计稿 → **2026-12-03 已落地为唯一路径**：每视口独立 `DrawCommandsUAV_V{v}` / `CompactInstanceData_V{v}`（`ViewRegistry` 登记）+ 每视口一次 dispatch（A1）；共享段"一份缓冲分多段"代码已删除 |

> **命名说明**：S 编号与上方链路阶段一一对应；总览类（跨多阶段）不编号，具体阶段文档带前缀。
> 各文件内部按阶段重排（现行内容前置 + 历史/桶时代内容归并末尾归档节）进行中。
