# BillboardManager Replan（公告牌管理器后续待办）

> 2026-08-15 会话定案：公告牌复合资产序列化已落地（Schema + 复合资产 JSON + 位置纹理 DDS），
> 后续按以下待办推进。关联快照：`../snapshots/BillboardAsset_Snapshot_20260815.md`。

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
