> **状态（2026-12-05 文档整理）：方案已实施，剩余 4 项验收并入 [`TODO.md`](../TODO.md) 的「专项 2 · 阴影」，本文件归档保留为历史。**

# 方向光阴影正交投影跟随方案调整（Shadow Camera Follow Replan）

> **状态（2026-12-03）：✅ 已实施（按"紧凑单级联跟随相机"落地）**——用户定案：方向光投射面积过大
> （此前 auto-fit 到场景范围上限 300 → 盒 600×600 摊在 2048² 上 texel≈0.29 世界单位，几乎覆盖整张地图），
> 参考大型引擎改为**盒跟随主相机 + 小半宽**：
> · `LightManager.h`：`m_shadowDistance` 默认 **300 → 60**（texel≈0.059）；新增运行期开关
>   `SetShadowFollowCamera/GetShadowFollowCamera`（默认 true）与 `ClearShadowCenter()`；
> · `LightManager.cpp`：跟随条件由 `static constexpr` 改为成员开关（`m_shadowFollowCamera && !m_shadowCenterSet`）；
> · `EditorRenderCullingSystem.cpp`：删除"按场景世界范围 auto-fit"块，改为 `ClearShadowCenter()` +
>   `SetShadowFollowCamera(true)` + `SetShadowDistance(60)`，日志 `[ShadowFit] 阴影盒跟随相机 … texel=…`；
> · `ShadowRenderItemBuilder`：新增 `SetShadowCullRadius(halfRange)`，构建期按「盒半对角线(halfRange·√3)
>   + 实体包围半径」×1.2 剔除盒外投射体（盒外投射体对画面无贡献，不必画进影子图）。
> 代价（标准单级联限制）：**盒外不再有投影**；盒边缘由 `ShadowSampling.hlsl` 的 2 texel 边界淡出收口。
> 下文清单保留为设计意图记录（相机平移跟随 / 盒方向不变 / texel 对齐 / 边界淡出四项均已满足）。

> 日期：2026-08-15
> 背景：阴影子网格割裂修复后（BugFix_ShadowMap_SubMeshSplit_StaticArgs），阴影基本修正。
> 剩余问题：**相机角度变化导致某些子网格阴影不绘制**（正交盒边缘 UV 越界硬切，已加边界淡出缓解，
> 但盒覆盖跟随仍需调整）。用户定案方向：**正交投影应平移到相机观察点（偏移语义，方向光无位置）**。
> 关联：`Engine/Renderer/Scene/LightManager/LightManager.cpp` ComputeDirShadowMatrix、
> `Docs/architecture/culling/S7_ShadowCulling.md`、UE CSM PreShadowTranslation（ShadowSetup.cpp）、
> 2026-08-15 texel 对齐（正交盒中心 snap 到阴影贴图像素网格）

---

## 一、现状（ComputeDirShadowMatrix 跟随逻辑）

- `m_shadowCenterSet` 分支：固定场景中心立方体（半宽 SHADOW_DISTANCE=300）
- 回退分支（默认）：`shadowCamera = mainCamera`，视锥角点 AABB（跟随主相机视锥）→ 正交盒随相机移动
- 已做：范围扩大（30→300）、texel 对齐（正交盒中心 snap 到像素网格）
- 残余问题：**相机转动时正交盒随主相机视锥重建，盒边缘子网格 UV 越界 → 阴影硬切消失**（已加边界淡出缓解）

## 二、用户定案方向（2026-08-15）

**方向光正交投影平移到相机观察点（偏移语义）**：

- 方向光**没有位置**（平行光，方向无穷远）——正交投影只关心**方向**与**覆盖范围**
- 正交投影应**基于相机的观察点（视点位置）**，把正交盒**平移到该观察点**（平移 = 偏移，非 LookAt）
- 即：`正交盒中心 = 相机观察点`（而非固定场景中心/相机视锥角点 AABB）——盒跟随相机平移，
  但**投影矩阵只做平移偏移**，不做旋转（方向由光源方向决定，与相机朝向无关）

## 三、方案要点（待细化实施）

| 项 | 方案 |
|----|------|
| 正交盒中心 | `相机观察点（Camera Position）`——每帧平移到相机位置（偏移） |
| 盒方向 | 光源方向（与相机朝向无关）——view 矩阵仍由 lightDir 决定 |
| 覆盖范围 | SHADOW_DISTANCE（300）半宽（已扩大） |
| texel 对齐 | 保留（正交盒中心 snap 到阴影贴图像素网格，消除相机移动 sub-texel 抖动） |
| 与边界淡出 | 保留（盒边缘 UV 越界平滑过渡） |

## 四、实施建议

1. `ComputeDirShadowMatrix` 回退分支：`shadowCamera = mainCamera` 改为**仅取相机位置**（观察点），
   正交盒中心 = `mainCamera.Position`（+ 可选深度偏移），盒半宽 = SHADOW_DISTANCE
2. 不构建相机视锥角点 AABB（改用固定盒平移）——盒覆盖稳定（相机移动只平移不缩放）
3. 保留 texel 对齐（snap 到像素网格）
4. 验证：相机移动/转动时阴影稳定、盒边缘子网格不再硬切消失（边界淡出配合）

## 五、验证清单

> **2026-12-03 状态对齐**：以下 4 项是**验收标准**，不是"未实现待办"——实现已按顶部状态落地：
> `LightManager::SetShadowFollowCamera/GetShadowFollowCamera/ClearShadowCenter`（`LightManager.h:105-108`、
> `m_shadowDistance` 默认 300→60、`m_shadowFollowCamera` 默认 true）、`LightManager.cpp:617` 的跟随分支、
> `EditorRenderCullingSystem.cpp:263-267` 的 `ClearShadowCenter() + SetShadowFollowCamera(true) + SetShadowDistance(60)`
> 与 `[ShadowFit]` 日志、`ShadowRenderItemBuilder::SetShadowCullRadius`。
> **保留未勾选 = 尚未运行验收**，不代表缺代码。验收判据：`[ShadowFit]` 日志 texel 值 + 相机平移/转动观察阴影稳定。

- [ ] 相机平移：正交盒跟随（阴影内容稳定，仅盒覆盖位置平移）
- [ ] 相机转动：盒方向不变（光源方向），覆盖位置随观察点平移——边缘子网格阴影平滑
- [ ] texel 对齐生效：相机移动无 sub-texel 抖动
- [ ] 边界淡出：盒边缘无硬切
