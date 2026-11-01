# 方向光阴影正交投影跟随方案调整（Shadow Camera Follow Replan）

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

- [ ] 相机平移：正交盒跟随（阴影内容稳定，仅盒覆盖位置平移）
- [ ] 相机转动：盒方向不变（光源方向），覆盖位置随观察点平移——边缘子网格阴影平滑
- [ ] texel 对齐生效：相机移动无 sub-texel 抖动
- [ ] 边界淡出：盒边缘无硬切
