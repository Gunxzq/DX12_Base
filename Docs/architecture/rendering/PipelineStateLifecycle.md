# PSO 数据驱动与生命周期状态机（记录，未实施）

> 日期：2026-12-03　状态：**仅记录设计，优先级待定，尚未实施**
> 背景：渲染器 ↔ 管理器已完成解耦（管理器归 `Environment/` 层、渲染器归 Editor/Game 持有并初始化），
> 渲染器现在只关心"pass 需要哪些 PSO"，正好可以把 PSO 的**描述数据化**与**生命周期**统一收口。

---

## 一、现状（2026-12-03 实测）

| 事实 | 数据 |
|:--|:--|
| PSO 创建点 | 引擎内约 **20 处**：`ShadowRenderer` 5、`RainRenderer` 3、`PSOFactory` 2、`TonemapRenderer` 2、`TerrainRenderer` 2、`SsaoRenderer` 2、`SsrRenderer` 2、`GridRenderer` 1、`WaterRenderer` 1…（不含第三方） |
| 已有工厂 | `Engine/Renderer/PipelineLayer/PSOFactory.*`（局部复用已存在，但**不是唯一入口**） |
| 数据驱动程度 | `renderer.json` **没有** `pipelines` / `pso` 段；各渲染器在代码里硬编码 `D3D12_*_DESC` |
| 失效处理 | `OnResize` 分散在每个渲染器，且状态分裂——`LightingRenderer::OnResize` 是空实现，`OpaqueRenderer`/`RainRenderer` 等会重建 |

## 二、设计：`PipelineStateRegistry`（把 PSOFactory 升格为唯一入口）

### 2.1 缓存键（缺一项就会命中错误 PSO）

```
key = { VS/PS(/GS) 入口+文件, 输入布局 id, RTVFormats[], DSVFormat,
        混合/深度/光栅状态哈希, 根签名 id }
```

这三个"历史坑"必须进键或进校验：

| 坑 | 规则 | 后果 |
|:--|:--|:--|
| `DSVFormat` 不一致 | `.atomcode.md` 规则 16 | `ERROR #615 DEPTH_STENCIL_FORMAT_MISMATCH_PIPELINE_STATE` |
| 根签名漏声明静态采样器 | 规则 6 | PSO 创建失败且**无编译期提示** |
| 输入布局与顶点结构不一致 | 规则 7 | `BLENDINDICES` 用 `R32G32B32A32_UINT` 会读错；`AlignedByteOffset` 错位 |

### 2.2 数据驱动

`renderer.json` 新增 `pipelines` 段：名字 → 着色器入口 + 状态块（blend/depth/raster/format）。渲染器按**名字**申请，不再持有 `ComPtr<ID3D12PipelineState>`。

### 2.3 生命周期状态机

```
Requested → Compiled → Active ──(失效事件)──> Stale → Rebuilt | Released
```

- **失效事件来源**：交换链/RT 格式变化、质量档切换（如雨天关 CSM 的变体）、着色器热重载、显存策略变更；
- **统一入口**：registry 响应失效并重建，渲染器只收到"handle 已更新"，不再各自实现 `OnResize → 重建 PSO`；
- **可观测**：PSO 数量 / 缓存命中率 / 重建次数可直接进 `MonitorHub`（现有 Modules 页可加一组统计）。

## 三、阶段划分（建议 S0 起步，行为不变）

| 阶段 | 内容 | 成本 |
|:--|:--|:--|
| S0 | `PSOFactory` 定为唯一创建入口；纳 3 个试点（`ShadowRenderer` / `RainRenderer` / `TonemapRenderer`），键与状态块先留在代码 | 1 天 |
| S1 | `renderer.json` 增 `pipelines` 段，registry 读配置建 PSO；试点渲染器改为按名字申请 | 1~2 天 |
| S2 | 状态机 + 失效总线（格式/质量档/热重载），替换各渲染器 `OnResize` 重建逻辑 | 1~2 天 |
| S3 | 迁移剩余渲染器（约 20 处）+ PSO 统计挂 MonitorHub | 1~2 天 |

## 四、与其它记录的关系

- 该方向与 `Docs/architecture/rendering/EnvironmentLayer.md` 的"层只做聚合、不管 pass"不冲突：PSO 属渲染层，不进 `Environment/`；
- 与 `Docs/todos/Priority_20261203.md` 的 P1（性能）相关但不等价：PSO 生命周期主收益是**正确性/可维护性**，性能收益（减少重建）次要。
