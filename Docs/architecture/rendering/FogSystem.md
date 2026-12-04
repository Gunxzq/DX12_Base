# 雾效系统（解析雾 = 保底档；Froxel 体积雾 = 后续可选，已暂缓）

> 状态（2026-12-03）：**解析距离雾 + 高度雾已实现并接线**（`lighting` / `sky` / `water` 三处共用一套参数）；
> **Froxel 体积雾暂缓**（用户 2026-12-03 定案：目前不太需要），设计保留在 §六。
> 本文档为雾效的**唯一说明源**：参数模型、根签名槽位约定、与剔除系统的协同、已知限制。

---

## 一、为什么这样分层（档位表）

| 档 | 名称 | 算法 | 新增 pass | 相对成本 | 目标 |
|:--|:--|:--|:--|:--|:--|
| 0 | Off | 无雾 | 0 | — | 调试 |
| **1** | **解析雾（现行）** | 距离 + 高度 + 太阳前向散射，PS 内解析积分 | **0**（直接写在 lighting/sky/water） | ~0.1ms 级 | 默认 / 低端保底 |
| 2 | Froxel-Lite | 注入 CS + 合成直接三线性采样（跳过积分） | 1 CS + 1 PS | ~0.3ms | 中端、无光柱 |
| 3 | Froxel 标准 | 注入（+HG 相位 + 阴影可见性）+ 沿 Z 积分 + 合成 | 2 CS + 1 PS | ~0.6ms | 高端、有光柱 |
| 4 | Froxel+ | +时域重投影/抖动、局部雾体积 | +1 CS | +2~3ms? | 关键镜头 |

原则：**所有档共用同一套参数（`FogManager::Params`）与同一观感**，切档只换计算路径，美术不重调。

## 二、参数模型（唯一来源：`Engine/Renderer/Environment/Fog/FogManager.h`）

C++ `FogManager::Params` ↔ GPU `FogConstants`（96B，6×float4，16B 对齐）一对一同序：

| 字段（GPU） | 语义 | C++ 来源 |
|:--|:--|:--|
| `ColorDensity` | rgb = 雾色（线性）；w = 基础密度 1/m | `Params::color/density` |
| `Distances` | x 起始距离 / y 终止距离 / z 高度基准 / w 高度衰减 1/m | `startDistance/endDistance/heightBase/heightFalloff` |
| `HeightParams` | x 高度权重 / y 太阳散射强度 / z 各向异性 g / **w 最大可见距离（0=禁用）** | `heightDensityScale/sunScatter/anisotropy/maxViewDistance` |
| `SunColor` | rgb 太阳散射色；w = 启用标志 | 取第一盏方向光的 `Strength.rgb`，`enabled` 决定 |
| `CameraPos` | xyz 世界相机位置 | 每帧由光照系统 `SetCameraPos` 写入 |
| `SunDirection` | xyz **指向光源**的单位方向 | 方向光 `Direction` 取反 |

上传：`FogManager::Update(submitFence, completedFence)` 每帧把 96B 写进自带 `RingBuffer`（**64KB**，256B 对齐 → 256 槽），暴露 `GetCBAddress()`。

> ⚠️ **环缓冲必须每帧 `Reclaim(completedFence)`**（坑已踩，2026-12-03）：
> 一开始只给了 4KB 且没回收，每帧 1 个 256B 槽 → **16 帧后写满**，之后 `AllocateUpload` 恒返回 0
> → `cbAddr=0` → 着色器读到全 0 → `gFog.SunColor.w=0` → `ApplyAnalyticFog` 直接早退 →
> **画面完全没有雾**（日志表现为每帧刷 `[RingBuffer] Allocate 回绕空间不足: name=FogManager_Constants`）。
> 判读入口：`[FogDiag] ... cbAddr=0x0` 即此症状。

## 二.5 场景配置（`sceneEnvironment.fog`）

雾参数**由场景文件驱动**（不接编辑器 UI，2026-12-03 定案）。四端一致：
`SceneDescription.h` 的 `FogDesc`（`from_json` 全字段 `j.value` 容错）→ `SceneEnvironment.fog`
→ `SceneConstructor` 灌入 `FogManager::SetParams` → `EditorSceneManager::ExportToDescription` 回写。

| JSON 字段 | 默认 | 语义 / 注意 |
|:--|:--|:--|
| `enabled` | `true` | 关掉即完全不参与光照与剔除截断 |
| `color` | `[0.55,0.60,0.68]` | 雾色（线性）。**应与天空/远裁剪色对齐**，"无限远"错觉靠它 |
| `density` | `0.025` | 基础密度 1/m（100m 处约 60% 雾） |
| `startDistance` | `10` | 起始距离 m；调太大会"近处无雾" |
| `endDistance` | `250` | 终止距离 m（≈完全遮蔽） |
| `heightBase` | `0` | 高度基准 y（其下不再变浓） |
| `heightFalloff` | `0.05` | 高度衰减 1/m |
| `heightDensityScale` | `1.0` | 高度项权重（0..1 混合） |
| `sunScatter` | `0.6` | 太阳前向散射强度（逆光更有"空气感"） |
| `anisotropy` | `0.6` | HG 各向异性 g（>0 前向散射） |
| `maxViewDistance` | `260` | **最大可见距离 = 剔除截断距离**（仅主视口）。**必须 ≥ `endDistance`**，否则还没被雾吞掉就被剔除 → 硬 popping |

示例（场景文件 `sceneEnvironment` 内）：

```json
"fog": {
    "enabled": true,
    "color": [0.55, 0.60, 0.68],
    "density": 0.025,
    "startDistance": 10.0,
    "endDistance": 250.0,
    "maxViewDistance": 260.0
}
```


## 三、根签名槽位约定（各 pass 的 b 槽不同，务必按此表）

| Pass | 雾常量槽 | 说明 |
|:--|:--|:--|
| lighting | **slot 13 / b3**（`cbFog`） | b1=cbPass、b2=cbLights，b3 空闲 |
| sky | **slot 4 / b3**（`cbFog`） | slot 3 是 root constants(b2)（gSkyIntensity），故雾排 slot 4 |
| water | **slot 11 / b4**（`cbFog`） | b3 被 `cbWater` 占用，故雾走 b4 |

`Shaders/Fog.hlsl` **不声明 register 绑定**（只提供 `FogParams` 结构与 `ApplyAnalyticFog`），
由各 pass 自己 `cbuffer cbFog : register(bN) { FogParams gFog; };` —— 这是为了跨 pass 复用同一函数而不抢槽。

## 四、雾公式（`ApplyAnalyticFog`）

```
distT   = saturate((dist - start) / (end - start))            // 距离淡出
height  = exp(-max(worldY - heightBase, 0) * falloff)         // 高度密度
τ       = density * (0.5 + 0.5*heightWeight) * height * dist * distT
T       = exp(-τ)
color'  = color*T + fogColor*(1-T) + sunColor*scatter*HG(cosθ,g)*(1-T)*4π
```

- 天空**不整体加雾**（会把天空染平、丢细节）：`sky.hlsl` 只在地平线带按 `(1-|dir.y|)²` 融雾，
  让"远端地形 → 雾 → 天空"无缝；
- 水面（唯一透明几何）颜色参与同一套雾，保证远处水面不会露出清晰边缘。

## 五、与剔除系统的协同（**opt-in**，2026-12-03 修正后）

**单一真相**：`FogManager::GetMaxViewDistance()` 仍是唯一来源，但**只有显式声明了可见距离的对象参与**：

| 消费方 | 用法 | 效果 |
|:--|:--|:--|
| 不透明构建器（CPU，**权威**） | `effCull = min(cullDistance×maxScale, maxViewDistance)`，仅当 `cullDistance > 0` | 减少实例/命令；**没有 cullDistance 的对象完全不参与** |
| GPU 剔除阶段一（`InstanceCulling.cs.hlsl`） | 仅当 `CullData.flags` 的 `bit1`（`kCullFlagFogCullOptIn`）置位，才按 `mul(float4(center,1), viewProj).w > maxViewDistance + radius` 剔除，**仅主视口** | 兜底复核，与 CPU 同口径 |
| 阴影段（`ShadowRenderItemBuilder`） | 仅当 `cullDistance > 0` 才 `distSq > (maxViewDistance + boundRadius)²` 剔除 | 远处投射体不进影子图 |
| 雾本身（lighting/sky/water） | `ApplyAnalyticFog` | 视觉遮蔽，让"截断"看起来自然 |

### 为什么是 opt-in（2026-12-03 误剔事件）

最初把雾截断做成"**全局**对所有实例生效"，结果 City 里 **381 个没有 `transform.cullDistance` 的
网格实体**（`mapChip03` 223 / `mapParts*` 71 / `mountain` 23 / `mapChip04,05` 30 /
`procedural://grid` 13 …）被无条件剔掉——这些正是"必须一直画"的地块 / 地形 / 程序化地面，
它们没有 `cullDistance` 就是因为**不打算**做距离剔除。表现：**抬高相机后地形被清空、远处露洞**。

三条路线的取舍：

| 方案 | 评价 |
|:--|:--|
| 全部关掉雾截断 | 最安全，但丢掉"可见距离统一闸门"的能力；对已声明 `cullDistance` 的对象本可免费收紧 |
| 按名称/类别硬编码豁免（terrain/map…） | 构建器看不到语义名，新场景/新资产类型会再次踩坑，规则散落易漏 |
| **按对象 opt-in（采纳）** | 语义自洽：**只有显式声明了可见距离的对象才被"可见距离"约束**，无 `cullDistance` = 永远画 = 天然豁免。与 UE 的 MaxDrawDistance / Cull Distance Volumes（opt-in，Landscape 永不参与）同思路 |

实现：`CullData.castsShadow`（uint32 @20）扩为 **`flags` 位域**（尺寸仍 64B、布局不变，四端同步）：

- `bit0 = kCullFlagCastsShadow`：投射者（CS 光源视口过滤，**必须按位判**，不再是"非 0 即真"）
- `bit1 = kCullFlagFogCullOptIn`：参与雾距离截断（构建器在 `cullDistance > 0 && 雾启用` 时置位）

注意点：

- **阴影视口不能做距离截断**：光空间的 `clip.w` 是"沿光源方向深度"，与相机距离无关，用了会误砍投射体
  （因此 CS 里限定 `viewBit == 1u`）。
- **`clip.w` 必须取乘积的 w 分量**：行向量约定下 w = dot(v, 矩阵的**第 3 列**)，即 `mul(v, viewProj).w`。
  写成 `dot(v, viewProj[3])`（矩阵第 4 **行**）得到的是投影 z 行，**其值随相机旋转剧烈变化**
  → 表现为"相机稍微一转，画面全被剔除"（2026-12-03 实际踩坑，与反向 Z 无关）。
- `CullParams` 尺寸仍为 **32B**：`_pad1`(28-31) 原位改成 `maxViewDistance`，C++ 结构 / 三个 CS 的 cbuffer /
  缓冲尺寸 / `memcpy` 全部不变（规避历史上"改布局漏改容量"那类 GBV 事故）。
- `maxViewDistance <= 0` 表示禁用截断，保持旧行为。
- **连续几何不要给它 `cullDistance`**：地形 / map 区块 / 程序化地面 / 水面都应保持"一直画"，
  否则一旦被 `cullDistance` 或雾截断命中就会露洞（本节的豁免机制正是为此）。

### 可观测性（节流 120 帧）

- `[CullingLayer][Diag] ... inst={} fogDist={:.1f} ...`：GPU 剔除输入规模与当前截断距离；
- `[ShadowFogCull] casters={} commands={} culldata={} fogDist={} fogCulled={} shadowBoxR={}`：
  阴影段规模 + 被雾距离裁掉的投射体数（与 `casters` 对照即收益）。

## 六、Froxel 体积雾（暂缓，设计保留）

方案要点（实现时按此落地，参数与解析雾共用）：

1. `GpuResourceManager::CreateTexture3D`（**已存在**，2026-12-03 加入——原 `CreateTexture2D` 硬拒绝非 2D 维度）；
2. 两张 RGBA16F 3D 纹理（注入体 + 积分体），默认 160×90×64 ≈ 7.4MB/张；
3. 注入 CS：逐 froxel 按对数切片反投影 → 世界坐标 → 高度密度 + 太阳 HG 相位 + 方向光阴影可见性；
4. 积分 CS：沿 Z 前向累加 → `(inscatter, transmittance)`；
5. 合成：两次全屏混合（`DEST_COLOR`×T 再 `ONE/ONE` 加 inscatter），**不需要拷贝场景色**；
6. 相位位置：`Transparent → PostProcess(天空) →【雾】→ TAA → Bloom/Tonemap`（HDR 空间、TAA 之前）。

## 七、已知限制

1. `sky.hlsl` 只做地平线融雾，天顶不受雾影响（有意为之）；
2. 水面的**透明度 alpha** 不参与雾（雾色按 alpha 混合，极薄水面吃到的雾偏少）；如需可在雾后按 `1-T` 抬 alpha；
3. 参数**由场景文件驱动**（`sceneEnvironment.fog`，见 §二.5），不接 `renderer.json` 也不接编辑器 UI
   （2026-12-03 定案）；缺省值 = `FogDesc` 默认值，等价于"编辑器默认雾"；
4. 体积雾未实现（见 §六），因此**目前没有体积光/光柱**；
5. 雾参数对 `FogManager` 是单例全局状态，尚未做按场景/区划的局部雾体积。

## 附：`FogConstants.SurfaceParams` 字段语义（2026-12-03 P2-1 更新）

`SurfaceParams` 是 2026-12-03 引入的**显式字段**（取代此前把湿润度/闪电倍率塞进 `CameraPos.w` / `SunDirection.w`
的借通道），现在三个分量都有确定归属：

| 分量 | 含义 | 数据源（场景文件键） | 消费方 |
|:--|:--|:--|:--|
| `.x` | 地表湿润度 0..1 | `sceneEnvironment.weather.wetness` | `lighting.hlsl`（湿地面/积水的前置） |
| `.y` | 闪电闪光倍率（1.0 = 无） | `sceneEnvironment.weather.lightning`（状态机即时值） | `Fog.hlsl`（雾色/散射提亮）、`LightManager`（方向光倍率） |
| `.z` | **积水阈值**（smoothstep 下界，越大积水越少） | `sceneEnvironment.weather.puddleThreshold` | `lighting.hlsl` 的积水遮罩 `smoothstep(lo, lo+0.12, noise)` |
| `.w` | 预留 | — | — |

数据流是单向的：`WeatherManager`（唯一来源）→ `FogManager::SetSurfaceWetness/SetPuddleThreshold`（每帧推送）
→ `FogConstants.SurfaceParams` → 着色器读取。**不要在着色器里再写死阈值**。
