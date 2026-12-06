# 大气环境层（Environment Layer）

> 日期：2026-12-03　状态：~~**S0 + S1 已落地**~~ → ❌ **已拆除（2026-12-06）**：`EnvironmentLayer` 类整体删除（47 处调用点改为直连管理器单例 `FogManager::GetInstance()` / `WeatherManager::GetInstance()` / `HdrManager::GetInstance()` / `WaterManager::GetInstance()`）；环境参数下发改由 `World::WorldController::ApplyEnvironment()` 统一驱动，管理器各自判断哨兵有效性。原文保留为历史记录。
> 定位：**层（layer），不是管理器** —— 只做命名与聚合入口，**不持有状态、不持有 GPU 资源、不做 CB 上传、不合并 CB**。
> 缘起：`Fog / Weather` 原本与 AO/Bloom/SSR 等纯后处理平铺在 `Effects/` 下，`WaterManager` 又在 `Scene/`；
> 同时雾常量为了塞新参数**借用 `CameraPos.w` / `SunDirection.w`**（通道盗窃），排查时极易误判。
> 现按"大气环境"这一类概念收拢成层，并把借用改为显式字段。

---

## 一、目录结构（2026-12-03 迁移后）

```
Engine/Renderer/
├── Environment/            ← 大气环境层（只收大气相关）
│   ├── EnvironmentLayer.h/.cpp   聚合入口 + AtmosphereParams 快照 + 成员初始化
│   ├── Fog/FogManager.h/.cpp      雾（原 Effects/Fog）
│   ├── Weather/WeatherManager.*   天气（原 Effects/Weather）
│   └── Water/WaterManager.*       水（原 Scene/WaterManager）
├── Effects/                ← 纯渲染特效（不再含环境逻辑）
│   └── AO / AutoExposure / Bloom / Hzb / SSR / Taa
└── Scene/                  ← 场景对象管理（Light / ReflectionProbe / Terrain / Struct）
```

## 二、层规则（用户定案，勿违背）

1. **不合并 CB**：雾 CB、水波浪 CB 各自独立、各自按自己的频率上传；天气是纯数据。
   把"更新频率不同的东西塞进同一个常量缓冲"会让水被迫按雾的频率刷新，是错误方向。
2. **不接管所有权**：`FogManager/WeatherManager/WaterManager` 仍是各自参数的唯一真相源。
3. **不承载状态机**：天气渐变、雨天关 CSM 之类的过渡与开关属后续话题，不进本层。
4. **层负责内部模块的初始化/关闭**：`EnvironmentLayer::Initialize(device)` 依次初始化
   `FogManager`（UPLOAD 环缓冲）与 `WaterManager`（波浪常量环缓冲）；`WeatherManager` 纯数据无需初始化。
   上层（Editor/Game）只调本层，**不再逐个初始化成员**（幂等，重复调用安全）。

## 三、成员与更新频率

| 成员 | 位置 | 更新频率 | 自有 GPU 资源 |
|:--|:--|:--|:--|
| `FogManager` | `Environment/Fog` | 每帧 | 是（UPLOAD RingBuffer + 每帧 CB 上传） |
| `WeatherManager` | `Environment/Weather` | 低频（状态机/参数变化时） | 否（纯数据） |
| `WaterManager` | `Environment/Water` | 每帧（波浪常量上传 + `CollectFromECS`） | 是（RingBuffer + 波浪 CB） |

## 四、入口

```cpp
// 方式一：层单例（渲染系统内部用）
auto &layer = Renderer::Environment::EnvironmentLayer::Get();
layer.Fog().GetCBAddress();      // 雾常量地址
layer.Water().GetWaterCBAddress();
layer.Weather().GetRainParams();

// 方式二：经场景管理器（上层用）
auto &layer = sceneMgr->GetAtmosphereLayer();   // 注意：GetEnvironment() 返回的是 EnvironmentDesc，不是本层
```

`AtmosphereParams GetParams()` 提供一次性快照（雾密度/最大可视距离/湿润度/闪电倍率/雨强度），
仅作便捷聚合，**不复制、不缓存**，不构成第二真相源。

## 五、S0：借通道清理（同批完成）

| 位置 | 改动 |
|:--|:--|
| `FrameResourceTypes.h`（`FogConstants`） | 新增 `SurfaceParams`：x = 地表湿润度、y = 闪电倍率；`CameraPos.w` / `SunDirection.w` 恢复为预留 |
| `Shaders/Fog.hlsl` | `FogParams` 增 `SurfaceParams`；闪电读点 `SunDirection.w` → `SurfaceParams.y` |
| `Shaders/lighting.hlsl` | 湿地面读点 `gFog.CameraPos.w` → `gFog.SurfaceParams.x` |
| `FogManager.cpp` | 写 `SurfaceParams`，`CameraPos.w`/`SunDirection.w` 置 0（不再借） |

## 六、迁移状态

| 项 | 状态 |
|:--|:--|
| 目录迁移（Fog/Weather/Water → `Environment/`） | **✅ 完成**（include 全库更新，旧路径 0 残留；CMake 走 glob 无需改） |
| 层骨架 + `AtmosphereParams` + 初始化职责 | **✅ 完成** |
| `SceneManager::GetAtmosphereLayer()` 入口 | **✅ 完成** |
| `EditorRenderPipelineSystems.cpp` 的 8 处消费点改走层 | **✅ 完成** |
| 其余文件（`SceneConstructor` / `EditorViewport` / `EditorRenderCulling/Builder` / `EditorSceneManager` / `Editor.cpp` / `GameRenderPipeline`） | **✅ 已全收敛（2026-12-03）**：上层 19 处 `XxxManager::GetInstance()` 全部改为 `DX12Engine::World::FogManager::GetInstance()/Weather()/Water()`；全库仅剩三个管理器**自身实现文件**内的 `GetInstance()`（自引用，正常） |
| 天气渐变状态机、雨天跳过 CSM 的 dispatch/pass | **⏳ 未做**（属消费者侧改造，见 `Priority_20261203.md` 风格的分级） |

> 命名冲突提醒：`SceneManager::GetEnvironment()` 早已存在（返回场景描述的 `EnvironmentDesc`），
> 因此层的访问器命名为 **`GetAtmosphereLayer()`**，不要混用。
