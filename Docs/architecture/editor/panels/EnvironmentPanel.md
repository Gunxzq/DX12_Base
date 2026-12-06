# 环境属性卡（Environment Panel）— 设计与参数归属

> 日期：2026-12-03　状态：**设计定稿，开始落地**
> 缘起：原「渲染设置（Render Settings）」卡把**场景相关**参数（曝光/色调/泛光）和**引擎全局**参数
> （TAA / SSR）混在一张卡里，且全部写 `renderer.json` —— 场景切换时无法区分"这个场景该多亮"。
> 现改为 **环境属性卡**，参考大型引擎（UE 的 `World Settings` + `PostProcessVolume`、Unity 的
> `Lighting` + `Volume`）按**归属**拆开：**环境相关进场景文件，引擎全局留在 renderer.json**。

---

## 一、参考大型引擎的归属划分

| 归属 | 大型引擎对应 | 本引擎落点 | 理由 |
|:--|:--|:--|:--|
| 环境光照/大气/天气 | UE `World Settings`（Lightmass/Atmosphere）、Unity `Lighting` | `sceneEnvironment`（已有 `ambient`/`skybox`/`fog`/`weather`） | 同一份关卡数据、随场景走 |
| 曝光 / 色调 / 泛光 | UE `PostProcessVolume`（Exposure/Bloom/Color Grading）、Unity `Volume` | **新增** `sceneEnvironment.hdr` | 阴天场景该更亮、晴天地图该更冷 —— 属**场景美术**而非引擎设置 |
| TAA | UE `Project Settings → Rendering`（非关卡级） | `renderer.json` 的 `taa`（保留） | 抗锯齿是**引擎/游戏整体**的技术状态，不随场景变化 |
| SSR / 质量档 / HDR 开关本身 | 同上（Project Settings） | `renderer.json`（保留） | 同上 |

## 二、环境属性卡的分组（目标形态）

| 分组 | 控件 | 归属 |
|:--|:--|:--|
| **1. 光照与大气** | 环境光 `ambientLight`（rgb+强度）、天空盒（纹理/horizon 融合）、太阳（只读摘要，编辑仍在光源卡） | 场景 |
| **2. 雾** | 颜色/密度/start/end/高度基准/高度衰减/高度密度倍率/太阳散射/各向异性/`maxViewDistance`；**第二层高度雾**（密度/falloff/色偏）；**贴地雾**（高度带/密度/噪声尺度/滚动速度） | 场景 |
| **3. 天气** | 雨（enabled/intensity/fallSpeed/盒尺寸/风角/雨丝长宽/不透明度/淡出）、地表湿润度、闪电（开关/间隔/时长/强度/冷色）、**积水阈值**、**镜头雨效**（水滴开关/数量/尺寸/不透明度/湿镜头暗角） | 场景 |
| **4. 曝光与色调** | `exposure`、`ev`、自动曝光（enabled/key/minScale/maxScale/speedBrighten/speedDarken/deadbandEV/maxStepEV）、`tonemap` operator、`saturation`、`contrast`、`srgbEncode`、`debugOverRange` | **场景（迁移）** |
| **5. 泛光** | `enabled`、`threshold`、`softKnee`、`intensity`、`upsampleWeight` | **场景（迁移）** |
| **6. 引擎全局（只读/置灰）** | TAA（blendWeight/sharpen/varianceGamma/normalTol）、SSR coneScale、HDR locked、质量档 | renderer.json（**不迁**） |

## 三、场景侧数据结构（`sceneEnvironment.hdr`，与 renderer.json 的 `hdr` 段 1:1）

```cpp
struct AutoExposureDesc {
    bool enabled = false;
    float key = 0.18f;            // 目标中灰
    float minScale = 0.5f, maxScale = 2.0f;
    float speedBrighten = 1.0f, speedDarken = 3.0f;
    float deadbandEV = 0.1f, maxStepEV = 0.2f;
};
struct BloomDesc {
    bool enabled = true;
    float threshold = 1.0f, softKnee = 0.5f;
    float intensity = 0.35f, upsampleWeight = 0.85f;
};
struct HdrDesc {
    float exposure = 0.6f, ev = 1.0f;
    std::string tonemap = "ACES";   // ACES / Reinhard / Clamp
    float saturation = 1.2f, contrast = 1.0f;
    bool srgbEncode = true, debugOverRange = false;
    AutoExposureDesc autoExposure;
    BloomDesc bloom;
};
```

**四端一致性**（与 fog/weather 同一套，规则 23）：

1. `SceneDescription.h`：`HdrDesc` 等结构 + `SceneEnvironment.hdr` + 容错 `from_json`（**全部 `j.value` 缺键取默认**，规则 31）+ `to_json`；
2. 加载：JSON 路径由 `SceneEnvironment::from_json` 覆盖（`.scene` 二进制已退役）；
3. 应用：`SceneConstructor` 把 `hdr` 灌进 `DeviceContext` 的 `SetHdr*` / `SetTaa*` 之外的场景项 + `AutoExposureManager/BloomManager::SetParams`（与面板 `SyncManagers()` 同一条路径）；
4. 回写：`EditorSceneManager::ExportToDescription` 从 `DeviceContext` 读回写 `desc.sceneEnvironment.hdr`。

> **TAA 不参与**上面四端：它留在 `renderer.json`，面板只显示为"引擎全局（不随场景保存）"。

## 四、面板改造

| 项 | 改动 |
|:--|:--|
| 类/文件 | `RenderSettingsPanel` → **`EnvironmentPanel`**（`Editor/EditorLib/Panels/EnvironmentPanel.{h,cpp}`） |
| 窗口名 | 用 `EditorStrings::Get("env_panel_title", "Environment")`，Dock 注册同步改（规则 18） |
| 语言包 | `editor_strings_zh-CN.json` / `en-US.json` 新增 `env_*` 键（曝光/泛光/雾/天气/全局） |
| 控件语义 | 曝光/泛光组编辑**场景描述**并即时应用；新的"保存"由场景保存统一带走（不再写 renderer.json） |
| 全局组 | TAA/SSR 只读展示 + 提示"引擎全局，改 renderer.json" |

## 五、落地顺序

1. `SceneDescription.h` 增 `HdrDesc`/`AutoExposureDesc`/`BloomDesc` + `SceneEnvironment.hdr` + 序列化（本卡基础）；
2. `SceneConstructor` 应用 + `EditorSceneManager` 导出回写（闭环）；
3. 面板改名 + 新增"场景 HDR/自动曝光/泛光"分组，删掉会误写全局的 TAA 编辑项（改为只读）；
4. 语言包 + Dock + 文档索引同步。

## 六、落地状态（2026-12-03）

| 项 | 状态 |
|:--|:--|
| `SceneEnvironment.hdr`（`HdrDesc`/`AutoExposureDesc`/`BloomDesc`，40+ 字段） | **✅ 已实施**：`SceneDescription.h` 结构 + 容错 `from_json`/`to_json`（全 `j.value`，缺键取默认） |
| 场景加载应用 | **✅ 已实施**：`SceneConstructor` → `DeviceContext::SetHdr*` + `AutoExposureManager/BloomManager::SetParams`（与面板同一路径） |
| 场景导出回写（改 → 存 → 载闭环） | **✅ 已实施**：`EditorSceneManager::ExportToDescription` 从 DeviceContext 读回写（`GetHdrExposure()/2^EV` 反推基础曝光，tonemap operator ↔ 字符串互转） |
| 面板改名 | **✅ 已实施**：`RenderSettingsPanel` → **`EnvironmentPanel`**（文件/类/窗口名 `Environment###Environment`/语言包键 `environment`/`DockWindowId::Environment`） |
| TAA / SSR 归属调整 | **✅ 已实施**：改为**引擎全局只读展示**（`ImGui::BeginDisabled` + “edit renderer.json”提示），不再提供会“改了却不保存”的编辑项 |
| 面板新增 雾/天气/光照 分组 | **✅ 已实施（2026-12-03）**：新增 **光照与大气**（环境光 → `LightManager::SetAmbientLight`，自带置脏、上传发生在场景数据同步点）、**雾**（`FogManager::Params` 值拷贝逐项编辑 → `SetParams`，含第二层高度雾与贴地雾）、**天气**（`RainParams`/`SetWetness`/`LightningParams`）；三者均即时生效并按既有四端随场景保存 |
| 天气进阶参数四端（P2-1） | **✅ 已实施（2026-12-03）**：雾的 `mist*`/`mistLayer*`（8 项）进 `sceneEnvironment.fog`；闪电 / 镜头雨效（水滴数量/尺寸/不透明/暗角）/ **积水阈值** 进 `sceneEnvironment.weather`；面板新增「积水阈值 + 镜头雨效」控件（中英键齐全）；积水阈值经 `WeatherManager → FogManager → FogConstants.SurfaceParams.z → lighting.hlsl` 真正生效 |
| 环境光的**单向数据流**（2026-12-03 修复） | **✅ 已闭合**：此前每帧从场景描述回灌（`Editor.cpp` 灯光重建块）导致面板改动被立即覆盖。现在：①`LightManager` 自持 `m_ambientLight` 作为**运行期唯一来源**；②`ResetLightData()` 的 `memset` 之后用它回填；③**加载时**由 `SceneConstructor` 注入一次（`sceneEnvironment.ambient`）；④运行中**不再**回灌；⑤导出以 `LightManager::GetAmbientLight()` 为准写回 `sceneEnvironment.ambient` |
| 归属说明 | 环境光是**运行期自行设置**的参数（API/面板写入），**不参与任何计算推导**；场景文件只承担"加载初值 + 保存快照"两个角色 |

> 说明：曝光/泛光在面板里仍是“改 `DeviceContext` 即时生效”，保存时由场景导出写进 `sceneEnvironment.hdr`——
> 与 `fog`（`FogManager`）/`weather`（`WeatherManager`）同一套“运行时单例 + 导出回写”模式，不引入第二个真相源。

| 语言包 | **✅ 已补齐（2026-12-03）**：环境卡用到的 **37 个 `env_*` 键**在 `editor_strings_zh-CN.json` / `en-US.json` 中**全部命中**（递归校验 0 缺失）；另新增 `component_light_shadow_bias_dir_hint`（方向光 bias 说明） |
| 其他"颜色类"参数的双向同步审计 | **✅ 审计通过（2026-12-03）**：逐项检查了 `fog`（色/密度）/`weather`（雨/湿度）/`skybox`（色/强度）/`HDR`（曝光/饱和度/对比度）的写入路径——**均只有单一写入者**（面板或加载注入），未发现除环境光之外的"每帧从场景描述回灌"；光源颜色走 ECS → `LightManager`（ECS 是唯一来源，单向） |

