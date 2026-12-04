> **状态（2026-12-05 文档整理）：设计储备（未实施），中期六步与接口草案并入 [`TODO.md`](../TODO.md) 的「专项 4 · 视口聚合器」；本文件归档保留为历史。**

# 视口聚合器 / FrameViews 重新规划（待办）

> **状态（2026-11-01）**：📋 待办（设计储备，尚未实施）
> **触发背景**：`GameContext::predictedCameraData` 成员被删除后，"预测相机"的归属与派生视图的
> 组织方式需要重新规划。本文档是那次讨论的结论沉淀，供后续实施时接手。
> **前置阅读**：`Docs/architecture/culling/README.md`（剔除链路阶段图）、
> `Docs/architecture/rendering/AdaptiveFarPlane.md`（双视锥：渲染 FarPlane / 剔除 CullFarPlane）

---

## 一、结论：预测相机是"主相机的衍生视图"，不是独立数据实体

**判断依据（2026-11-01 讨论定案）**：

1. 预测相机由主相机派生而来（`Position += Velocity × dt × factor`、`FOV × 1.05`），
   没有独立生命周期，不该作为工程级数据实体存在。
2. 一旦做成 **`GameContext` 里的成员**，它就变成跨系统共享的**可变状态**——谁先写、谁后读、
   读的是哪一帧，全部依赖隐式时序约定。这正是 2026-11-01 清理时"删掉成员 → 三处引用全断"
   的根源。
3. `GameContext` 的定位是**依赖注入容器**（指针 + `raycastResult` 一个值数据），
   每帧变化的业务数据放进来会持续越界。

**大型引擎的对应物不是"预测相机"这个类，而是"每帧视图集合"**：

| 引擎 | 对应物 | 说明 |
|---|---|---|
| UE | `FMinimalViewInfo`（相机真值）→ 每帧构建 `FSceneView`（视图） | 剔除用 `FSceneView::CullingFrustum`，历史用 `PrevViewMatrix` |
| Unity | `Camera` + `UniversalAdditionalCameraData` | 剔除直接用相机视锥 + 外扩；历史重投影用 `previousViewProjection` |
| 共同点 | 「预测」不是引擎级对象 | 只是**构造剔除视锥时的一种保守化策略** |

## 二、必须分清的两类需求（此前被混在一起）

| 需求 | 真正需要的 | 用途 |
|:--|:--|:--|
| **剔除延迟补偿** | 一个**保守放大**的视锥（覆盖下一帧相机可能移动到的范围） | 只用于剔除 |
| **历史重投影**（TAA / 运动模糊） | **上一帧**的 `ViewProj` | 后处理 |
| **渲染本身** | **主相机原样** | 代入预测值会导致画面"拖拽"、跟随抖动 |

> **铁律**：预测值只进入剔除视图（CullView），**绝不进入渲染视图（MainView）**。

## 三、目标形态

```
Camera（唯一真值，CameraManager 持有，每帧 UpdateMainCamera 刷新）
   │
   ├─ GetMainCamera()                 → MainView（渲染用，原样）
   ├─ GetPredictedCamera(dt, factor)  → 纯函数衍生视图（剔除保守化的输入素材）
   │
   ↓ 每帧一次性生成（由视口聚合器持有）
FrameViews / ViewportAggregator
   ├─ MainView    : 原样（渲染）
   ├─ CullView    : 主相机 + 保守外扩策略（剔除）
   ├─ PrevView    : 上一帧 ViewProj（供未来 TAA / 运动模糊）
   └─ LightViews  : 各光源视锥（阴影）
        ↓
   viewBit / hzbIndex / hzbMipCount 由聚合器统一分配
```

### 3.1 聚合器职责边界（拟定）

| 职责 | 说明 |
|:--|:--|
| 生成视图集合 | 每帧从相机/光源收集，构造 Main/Cull/Prev/Light 四类视图 |
| 分配视口元数据 | `viewBit = 1u << slot`（slot 0 = 主视口）、`hzbIndex`/`hzbMipCount` 按视口类型分配 |
| 提供只读访问 | 剔除层、构建器、后处理各自取需要的视图，禁止互相写 |
| **不做** | 不做剔除、不做渲染、不缓存跨帧状态（除 PrevView） |

### 3.2 CullView 的构造要点（比"预测相机"更重要）

预测只补偿了位移，缺失的两块必须补上：

1. **位移外扩**：`maxSpeed × dt × factor`
2. **角度外扩**：`maxAngularSpeed × dt × factor` → 换算为 FOV 增量，或把视锥角点沿旋转方向
   外扩后重建平面（快速转头时侧后方物体转进视野，纯位移预测完全覆盖不到）
3. **远平面放宽**：沿用现有 `CullFarPlane`（2500 → 4500）

## 四、当前已知缺口（附代码证据，2026-11-01 核查）

| # | 缺口 | 证据 |
|:--|:--|:--|
| 1 | **FOV / 角点外扩随重构丢失** | `FrustumUtils::BuildFromCamera` 直接用 `cam.FOV`；旧 `CullingSystem::m_cullFrustum` 的 1.1× 外扩全仓已搜不到 |
| 2 | **旋转零补偿** | `CameraManager::GetPredictedCamera` 只做 `Position += Velocity × dt × factor` + `FOV × 1.05` |
| 3 | **预测因子未配置化** | 已收敛为 `CameraManager::kDefaultPredictionFactor = 2.0f`（2026-11-01），但仍非配置项 |
| 4 | ~~`viewBit` / `hzbIndex` 无分配者~~ **（2026-12-01 已核实解决，条目删除）** | ~~`SpatialHashGrid::SetFrustum/UpdateFrustum` 只存视锥~~：现由 `SpatialHashGrid.cpp:465-481` 分配 `viewBit`、`CullingLayer.cpp:45-55` 分配 `hzbIndex` |
| 5 | ~~主视口 HZB 遮挡未启用~~ **（2026-12-01 已核实解决，条目删除）** | 运行日志实测主视口 `hzb=0/10`，`HZBOcclusionTest` 已参与剔除 |

> 缺口 4/5 已于 2026-12-01 关闭。仍然成立的是缺口 1/2/3（FOV·角点外扩丢失、旋转零补偿、预测因子未配置化），
> 以及"分配职责应收进聚合器"这一**架构诉求**（功能上已可用，聚合器化仍属本待办主体）。

## 五、短期已完成的四步（2026-11-01 ✅ 已实施）

| 步骤 | 内容 |
|:--|:--|
| 1 | `CameraManager::GetPredictedCameraData` → **`GetPredictedCamera`**；`.cpp` 返回类型与头文件对齐（`Camera`）；预测因子收敛为 `kDefaultPredictionFactor = 2.0f` |
| 2 | 两处消费方改为**即时调用**（`EditorCameraSystem` 拾取射线、`EditorRenderBuilderSystems` 构建器视锥），不再依赖跨系统缓存；顺带修掉构建器里的 `Frustum &` 未初始化引用与旧成员式 `BuildFromCamera` |
| 3 | `CullingLayer::SetFrustum` / `UpdateFrustum` 保留为**包装方法**（`const Camera &`，内部调 `FrustumUtils::BuildFromCamera`），并在头文件补声明 |
| 4 | `EditorOctreeCullingSystem` 恢复**主视锥（key=0）每帧注册**（此前该调用被注释，主视口视锥从未注册） |
| 附 | 删除 `EditorCullingCameraUpdate` 系统（LateUpdate 写 `GameContext` 成员，成员删除后无任何消费者） |

## 六、中期实施步骤（本待办的主体）

1. 新增 `FrameViews`（建议置于 `Engine/Renderer/Scene/` 或 `CullingLayer/`，由 Editor/Game 共用）
2. 帧驱动器在帧开头生成一次视图集合（顺带取代被删的 `EditorCullingCameraUpdate` 位置）
3. `CullView` 按 §3.2 三条策略构造（位移 + 角度 + 远平面）
4. `viewBit` / `hzbIndex` / `hzbMipCount` 分配**收进聚合器**，`SpatialHashGrid::SetFrustum`
   改为只接受已标定的视锥（或由聚合器直接写 `m_frustums`）
5. 剔除层、构建器、拾取射线、后处理分别从对应 View 取数据
6. 预测参数（`maxSpeed` / `maxAngularSpeed` / `factor`）进 `renderer.json`

### 6.1 接口草案（未定稿）

```cpp
// 每帧视图快照（只读，由聚合器生成）
struct FrameViews {
    Camera main;   // 渲染视图（原样）
    Camera cull;   // 剔除视图（保守外扩）
    Camera prev;   // 上一帧（TAA / 运动模糊）
    // 光源视图由 ViewFrustumData 数组承载（见 CullingLayer）
};

class ViewportAggregator {
public:
    void BeginFrame(const Camera &mainCam, float dt);   // 生成 Main/Cull/Prev
    const FrameViews &GetFrameViews() const;
    // 与剔除层的交接：把视锥 + viewBit/hzbIndex 推给 SpatialHashGrid
    void PushToSpatialIndex(CullingLayer::SpatialHashGrid &grid) const;
};
```

## 七、不实施本待办也可以接受的现状

短期四步落地后，系统处于「**纯函数即时取预测相机 + 主视锥正常注册**」的状态：

- ✅ 不存在跨系统可变状态，不存在时序隐式依赖
- ⚠️ 无角度外扩 → 快速转头会漏剔（缺口 2）

因此**缺口 4 必须优先于本待办解决**（哪怕先临时在 `SpatialHashGrid::SetFrustum` 里按 key
分配 `viewBit`），否则剔除链路无法闭环。

## 八、相关文档

| 文档 | 关系 |
|:--|:--|
| `Docs/architecture/culling/README.md` | 剔除链路阶段图（S1~S7），本聚合器是 S1 的输入来源 |
| `Docs/architecture/rendering/AdaptiveFarPlane.md` | 双视锥（渲染/剔除远平面分离），CullView 的前置定案 |
| `Docs/architecture/culling/S7_ShadowCulling.md` | `ViewFrustumData` 每视口数组 + `viewBit` 动态分配（缺口 4 的设计出处） |
| `Docs/architecture/culling/S5_HZBOcclusion.md` | HZB `Texture2DArray`，Slice = 视口索引（缺口 5 的接入处） |
