# BillboardAsset 快照（2026-08-15）

> 公告牌复合资产序列化：从"讨论定案"到"Schema + 复合资产 JSON + 位置纹理 DDS"落地。
> 本快照详细记录会话情况（含 node PATH 可用性），供新终端/新会话恢复上下文。

## 一、会话核心定案（公告牌全脉络）

### 1. 公告牌二分法（用户定案）

| 维度 | LOD 代理公告牌 | 环境装饰公告牌 |
|:--|:--|:--|
| 本质 | 3D 模型替身（性能优化） | 2D 场景布景（美术表现） |
| 生命周期 | 动态（随 LOD 切换） | 静态（始终存在） |
| 归属 | `LODComponent`（按距离动态启用） | **视为一种资源**（公告牌管理器管理，非实体） |

**City 树 = 环境装饰公告牌**（装饰品，静态布景，无 3D 真身/LOD/交互）。

### 2. 公告牌复合资产（用户定案）

```json
// billboardGroups 数组元素（复合资产，JSON 引用原子资产）
{
    "texture": "tree_tex",
    "positionTexture": ["trees_pos_row0", "trees_pos_row1", "trees_pos_row2", "trees_pos_row3"],
    "aspectRatio": [1.0, 2.0],
    "mode": "xcross",
    "castShadow": false,
    "instanceCount": 3767
}
```

- **贴图纹理**（原子资产引用）+ **空间位置纹理**（4 张行纹理）+ **宽高比**（JSON 参数）
- **位置纹理 = 完整紧凑 float4x4**（用户定案 2026-08-15 二轮）：实例可独立旋转——XCross 双交叉平面固定朝向**不等于**实例不可旋转

### 3. 位置纹理定案（解耦 + 容量 + 紧凑化 + 4 行纹理）

- **解耦**：块纹理方案废弃（按剔除块拆分 = 耦合剔除系统）→ **全局位置纹理解耦**（采样按视锥可见性 VT/流式）
- **容量**：2048×2048 = 419 万纹素 vs City 树 3767（0.09%）——远足
- **紧凑化**：**位置纹理不与地形地图匹配**（匹配 = 灰度图，稀疏浪费）——纹素 = 实例，纹理尺寸 = f(实例数)；City 树 3767 → 64×64
- **4 行纹理（用户定案，二轮）**：float4x4 64B/纹素非硬件原生格式（RGBA32F 原生 16B）→ 拆为 **4 张 RGBA32F 行纹理**（各存矩阵一行）：
  - 索引 0/1/2 = 矩阵 row0/1/2（旋转缩放行，行主序 R*S）
  - 索引 3 = row3（位置行 (px,py,pz,1)）——**可见性剔除/流式只采样此张**（位置单独一张，剔除零矩阵重组）
  - 显存总量不变（4×4096×16B = 256KB）；GS 顺序采样 4 次重组矩阵（16K 次采样可忽略）

### 4. 编辑器模式（用户定案）

```
公告牌管理器（块纹理 + sceneEnvironment，非 ECS）
  ├─ 大纲视口：纹理反序列化数据输入（非 ECS 驱动——数据视图）
  ├─ 选中 → 属性卡：序列化 ECS 组件驱动属性卡（临时实体化）
  └─ 运行时下游：剔除-构建器-渲染器依赖纹理/环境参数，非 ECS
```

### 5. XCross 模式（已实施）

- `BillboardMode::XCross`（Render.h）：X 交叉双平面固定朝向、不旋转（场景树）
- `Billboard.hlsl` GS：maxvertexcount 4→8，Mode==3 生成 0°/90° 双交叉平面

## 二、交付物（2026-08-15 序列化落地，4 行纹理方案）

| 文件 | 内容 | 状态 |
|:--|:--|:--|
| `Schemas/billboard_groups.schema.json` | 复合资产 Schema（draft-07，billboardGroups：texture/positionTexture[4]/aspectRatio/mode/castShadow/instanceCount） | ✅ |
| `Content/City/city_trees_billboard.json` | 复合资产（树 3767：texture=tree / positionTexture=4 行纹理 / aspectRatio=[1,2] / mode=xcross / instanceCount=3767） | ✅ |
| `Content/City/city_trees_pos_row0.dds` | 位置纹理 row0（64×64 RGBA32F，旋转缩放行） | ✅ |
| `Content/City/city_trees_pos_row1.dds` | 位置纹理 row1（64×64 RGBA32F，旋转缩放行） | ✅ |
| `Content/City/city_trees_pos_row2.dds` | 位置纹理 row2（64×64 RGBA32F，旋转缩放行） | ✅ |
| `Content/City/city_trees_pos_row3.dds` | 位置纹理 row3（64×64 RGBA32F，位置行 (px,py,pz,1)——剔除只采样此张） | ✅ |

**树数据**（City.scene.json 筛选 geometry=tree/tree2/tree5）：
- 树实体 **3767**（tree 1393 + tree2 281 + tree5 2093），占 City 总实体 13708 的 **27.5%**
- 位置 X[1309.9, 1752.1] / Z[-1764.1, -1262.7]（局部区域，非全地图）
- 贴图：树材质 mat_5754a57993d4 → baseColor=**tree**

## 三、⚠️ node PATH 可用性（重要——新终端可用）

- **当前 bash 会话 node 不可用**（`node: command not found`——会话 PATH 未刷新）
- **node 在 D 盘**（用户确认），**新开终端 PATH 自然可用**——需要时新终端运行 node 脚本，或提供 D 盘确切路径（常见路径均无 node.exe：`/d/nodejs`、`/d/Program Files/nodejs` 等均未找到）
- 本次序列化用 **perl 备用方案**完成（JSON::PP 解析 + DDS 二进制生成）——node 可用后可重写脚本

## 四、验证结果（2026-08-15，4 行纹理方案）

- ✅ Schema + 复合资产 JSON 合法（JSON::PP 解析）
- ✅ 复合资产结构正确（billboardGroups：positionTexture 4 元素 / aspectRatio / mode / castShadow / instanceCount）
- ✅ 4 张 DDS 均可识别：Magic=DDS、头大小=124、DX10 格式=2（R32G32B32A32_FLOAT）、64×64、pitch=1024（16B/纹素原生格式）
- ✅ row3（位置行）首纹素 (1726.2, -0.1, -1756.3) 均在树位置范围 [X1309-1752 / Z-1764~-1263] 内；3767 纹素 w=1（有效），尾部零纹素 (0,0,0,0)
- ✅ row0/1/2（旋转缩放行）首纹素 (-0.719, 0, -0.695 | 0, 1, 0 | -0.695, 0, 0.719)——四元数 → 3×3 旋转矩阵正确
- ✅ DDS 头结构曾出错（DX10 偏移/数据错位/64B 纹素非原生格式）——已修正为 4 张 16B/纹素原生格式重新生成

## 五、关键文档

- `Docs/architecture/rendering/BillboardSystemArchitecture.md`：二分法 / 概述（材质槽+GS 扩展）/ 方案一~四（XCross City 树）/ 编辑器模式 / 位置纹理定案
- `Docs/architecture/culling/CullingBlueprint.md`：区块化聚合（500 单位块 + 实例矩阵数组——块世界矩阵纹理前身）
- `Docs/architecture/scene/SceneFileAndLoading.md`：场景文件内嵌扁平化（材质内联、扁平 + ID 引用）
- `Docs/architecture/assets/ResourceManager.md`：异步加载接口（为未来流式加载做准备）

## 六、后续（见 todos/BillboardManager_Replan.md）

1. **node 重写序列化脚本**（新终端 PATH 可用后）
2. **位置纹理引擎加载支持**（DDS RGBA32F 读取 + 采样）
3. **公告牌管理器实施**（复合资产加载 → 块级/可见性剔除 → GS XCross 采样）
4. **编辑器环境视口**（大纲数据驱动 + 选中序列化 ECS 属性卡 + 双向同步）
