# 资产规范

> **[2026-12-06 整合注记]** "原子 vs 复合"的**定义级**内容（两类资产边界、原子资产标准、加载时序、非资产数据）
> 已归入 `AssetDefinition.md §〇/§一`，本文件 §一 只留指路；本文保留**字段级规范**（`.dxmesh` / `.material` /
> `.scene` / `.particle`）与加载器注册表接口。定义冲突时**以 `AssetDefinition.md` 为准**。
> 原 §五 `AssetType` 枚举定义已随该枚举从 CORE 删除而**整章删去**（2026-12-06）。

## 一、核心概念

> **本节已收口**：原子资产 / 复合资产的定义、边界、加载时序与非资产数据清单已归入
> `AssetDefinition.md §〇 / §一 / §二`（定义冲突以总纲为准）。本文件从 §二 起只写**字段级规范**。

## 二、三系统对应关系

```
磁盘                         运行时
┌─────────┐    DxMeshLoader    ┌──────────────────────┐
│ .dxmesh ├──────────────────► │ GeometryResource      │
│ Mesh     │   TriangleMesh     │  Manager              │
│         │   SkinCluster      │  ├─ TriangleMesh      │
│         │   PatchMesh        │  ├─ SkinnedMesh       │
└─────────┘                    │  ├─ PatchMesh         │
                               │  ├─ PointSet          │
┌─────────┐   MaterialLoader   │  └─ LineSet           │
│ .material├──────────────────► └──────────────────────┘
│ Material │                  ┌──────────────────────┐
│          │                  │ MaterialManager       │
└─────────┘                  │  ├─ MaterialHandle     │
                              │  └─ PSO 缓存          │
┌─────────┐   TextureLoader   └──────────────────────┘
│ .dds    ├──────────────────► ┌──────────────────────┐
│ Texture  │                  │ TextureManager        │
│ .png    │                  │ GpuResourceManager     │
│ .jpg    │                  │  ├─ TextureHandle      │
└─────────┘                  │  └─ SRV 描述符         │
                              └──────────────────────┘
┌─────────┐   SkeletonLoader  ┌──────────────────────┐
│ .bone   ├──────────────────► │ SkeletonManager      │
│ Skeleton│                   │  └─ SkeletonHandle    │
└─────────┘                   └──────────────────────┘
┌─────────┐   AnimLoader      ┌──────────────────────┐
│ .anim   ├──────────────────► │ AnimationManager     │
│ Animation│                  │  └─ ClipHandle        │
└─────────┘                   └──────────────────────┘

┌─────────┐   SceneLoader     ┌──────────────────────┐
│ .scene  ├──────────────────► │ SceneConstructor     │
│ (JSON)  │                   │  └─ ECS World        │
└─────────┘                   └──────────────────────┘
┌─────────┐  CharacterLoader  ┌──────────────────────┐
│ .character├─────────────────►│ SceneConstructor +   │
│ (JSON)  │                   │  动画 System          │
└─────────┘                   │  └─ Character Handle  │
                              └──────────────────────┘
```

## 三、文件格式规范

### Mesh (.dxmesh)

二进制格式，包含多个数据段。

```
[Header]
  magic: "DXMESH"
  version: uint32
  numSegments: uint32

[Segments]
  Segment 0: VertexBuffer (position, normal, uv, tangent, color)
  Segment 1: IndexBuffer (uint16 / uint32)
  Segment 2: BoneInfluences (可选) — blendIndices + blendWeights
  Segment 3: PatchControlPoints (可选) — 曲面细分控制点
```

详见 `Engine/Asset/Definitions/Mesh/DxMeshFormat.h`。

### Material (.material)

JSON 格式。

```json
{
  "shader": "shaders/standard.hlsl",
  "params": {
    "baseColor": [0.5, 0.5, 0.5, 1.0],
    "roughness": 0.8,
    "metallic": 0.0
  },
  "textures": {
    "albedo": "textures/body_albedo.dds",
    "normal": "textures/body_normal.dds",
    "roughness": "textures/body_roughness.dds"
  },
  "renderState": {
    "cullMode": "back",
    "blendMode": "opaque",
    "depthWrite": true
  }
}
```

### Scene (.scene)

JSON 格式，实体 + 组件 + 资产引用。

```json
{
  "version": 1,
  "dependencies": {
    "meshes": { "body": "Content/robo/body.dxmesh" },
    "textures": { "albedo": "Content/robo/albedo.dds" },
    "materials": { "bodyMat": "Content/robo/body.material" }
  },
  "entities": [
    {
      "name": "robot",
      "components": [
        { "type": "transform", "position": [0, 0, 0], "rotation": [0, 0, 0, 1] },
        { "type": "mesh", "mesh": "body", "material": "bodyMat" }
      ]
    }
  ]
}
```

### ParticleSystem (.particle)

JSON 格式。

```json
{
  "emission": {
    "rate": 100,
    "bursts": [{ "time": 0, "count": 50 }]
  },
  "particle": {
    "lifetime": { "min": 1.0, "max": 3.0 },
    "speed": { "min": 0.5, "max": 2.0 },
    "size": { "start": 1.0, "end": 0.1 }
  },
  "render": {
    "material": "materials/particle.mat",
    "texture": "textures/particle.dds",
    "blendMode": "additive"
  }
}
```

## 四、加载器注册表

### 接口

```cpp
class IAssetLoader {
public:
    virtual ~IAssetLoader() = default;
    virtual AssetType GetAssetType() const = 0;
    virtual std::vector<std::string> GetSupportedExtensions() const = 0;
    virtual void Load(const std::string &path, AssetCallback callback) = 0;
};
```

### 注册表

| 扩展名 | 加载器 | 输出 | 资产类型 |
|--------|--------|------|---------|
| `.dxmesh` | `DxMeshLoader` | `GeometryHandle` | Mesh |
| `.obj` | `ObjImporter` → `DxMeshLoader` | `GeometryHandle` | Mesh |
| `.dds` | `DDSLoader` | `TextureHandle` | Texture |
| `.png` / `.jpg` | `ImageLoader` → `DDSLoader` | `TextureHandle` | Texture |
| `.material` | `MaterialLoader` | `MaterialHandle` | Material |
| `.bone` | `SkeletonLoader` | `SkeletonHandle` | Skeleton |
| `.anim` | `AnimLoader` | `ClipHandle` | Animation |
| `.character` | `CharacterLoader` | `CharacterHandle` | Character |
| `.scene` | `SceneLoader` | ECS World | Scene |
| `.terrain` | `TerrainLoader` | `TerrainHandle` | Terrain |
| `.particle` | `ParticleLoader` | `ParticleSystemHandle` | ParticleSystem |

### 文件扩展名 → 资产类型（用于 UI 图标）

见 `FileIconProvider.cpp`，与加载器注册表保持同步。

## 五、几何系统内部类型

以下类型**不单独建模**（`AssetType` 已从 CORE 删除，这里只说明几何系统的内部子类型）：

| 内部类型 | 所属 | 说明 |
|----------|------|------|
| `TriangleMesh` | Mesh | 标准三角形网格 |
| `SkinCluster` | Mesh | 骨骼蒙皮数据（TriangleMesh 的附加数据） |
| `PatchMesh` | Mesh | 曲面细分控制点网格 |
| `PointSet` | Mesh / 粒子 | 点集（粒子系统使用） |
| `LineSet` | Mesh / 调试 | 线段集（调试可视化） |
| `ProceduralGeometry` | 非资产 | 运行时程序化生成 |
| `GridGeometry` | 非资产 | 编辑器辅助网格 |
| `QuadGeometry` | 非资产 | 全屏四边形 |
| `CapsuleGeometry` | 非资产 | 碰撞体 |

## 六、资产预览

| 资产类型 | 预览方式 | 实现状态 |
|----------|---------|---------|
| Mesh | 纯色渲染到离屏 RT | ✅ 已完成 |
| Material | 球体 + 材质渲染 | ❌ 待实现 |
| Texture | 显示纹理图像 | ❌ 待实现 |
| Scene | 完整场景渲染 | ❌ 待实现 |
| ParticleSystem | 粒子播放 + 暂停 | ❌ 待实现 |

## 七、规范变更流程

1. 新增原子资产 → 添加到 `AssetType` → 实现 `IAssetLoader` → 注册到 `AssetManager` → 更新 `FileIconProvider`
2. 新增复合资产 → 添加到 `AssetType` → 实现 `IAssetLoader` → 定义 JSON Schema → 注册到 `AssetManager` → 更新 `FileIconProvider`
3. 新增几何子类型 → 添加到 `GeometryResourceManager` 内部，不提升到 `AssetType`