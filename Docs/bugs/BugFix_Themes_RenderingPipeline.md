# 主题归并 · 渲染管线与描述符

> **2026-12-05 文档整理**：原 `Docs/bugs/` 下 41 份独立记录按主题归并为 6 份（本文件是其中之一）。
> 原文全部保留在 `archived/`（顶部无改动），本表只做定位与结论索引；**细节一律以原文为准**。
> 相关现行规则见 `Docs/API_Constraints.md` 与 `.atomcode.md` 的编号规则。

| 原文 | 问题 | 结论 / 关键点 |
|:--|:--|:--|
| [archived/BugFix_GridShader_RowMajor.md](archived/BugFix_GridShader_RowMajor.md) | Grid 着色器矩阵无效 | HLSL 缺 `row_major`（C++ `XMMATRIX` 行主序），非矩阵类型不能加修饰（→ 规则 13） |
| [archived/BugFix_LightingPass_RootSigSampler.md](archived/BugFix_LightingPass_RootSigSampler.md) | 光照 PASS 的 PSO 创建失败且无编译错误 | 根签名必须完整声明着色器使用的**静态采样器**（→ 规则 6） |
| [archived/BugFix_PSOFactory_FormatMapping_20261202.md](archived/BugFix_PSOFactory_FormatMapping_20261202.md) | G-buffer 第 6 靶格式不匹配 | `PSOFactory` 格式名映射缺 `R16G16_FLOAT` → 解析成 `UNKNOWN`；补齐映射表 |
| [archived/BugFix_RTV_GenerationTruncation.md](archived/BugFix_RTV_GenerationTruncation.md) | 窗口 resize 崩溃 | RTV 槽位泄漏 + Generation 值截断（两问题叠加） |
| [archived/BugFix_RTV_HeapTag_CrossTag.md](archived/BugFix_RTV_HeapTag_CrossTag.md) | rtvSlot 溢出 | RTV 描述符槽位**跨 HeapTag** 复用（多堆编辑器模式） |
| [archived/BugFix_EditorViewport_ClearValueMismatch.md](archived/BugFix_EditorViewport_ClearValueMismatch.md) | 离屏视口颜色异常 | RT 优化用的 Clear Value 与实际 Clear 颜色不一致 |
| [archived/BugFix_DescriptorSlotAllocator_DoubleAlloc.md](archived/BugFix_DescriptorSlotAllocator_DoubleAlloc.md) | 描述符描述被覆盖 | 槽位**双重分配**（同一槽给两个消费者） |
| [archived/BugFix_BlankTextureProvider_InvalidDescriptorHandle.md](archived/BugFix_BlankTextureProvider_InvalidDescriptorHandle.md) | `LightingRenderer` envMapSrv 无效描述符崩溃 | 管理器空白纹理缺失 → 句柄未初始化即被绑定（另见规则 33：0 句柄禁止绑定） |
| [archived/BugFix_TextureSRV_HeapTag_CrossHeap.md](archived/BugFix_TextureSRV_HeapTag_CrossHeap.md) | `gTextureMaps` 越界 / 描述符错乱 | 纹理 SRV 跨堆错配（`Default` vs `EditorViewport`）→ 规则 17 / 27 |
| [archived/BugFix_RenderDoc_UnboundedTable_CaptureFail.md](archived/BugFix_RenderDoc_UnboundedTable_CaptureFail.md) | RenderDoc 抓帧失败 | 无界纹理表（unbounded table）+ 条件绑定，抓帧工具无法解析 |
| [archived/BugFix_SSAO_AmbientResourceStateMismatch.md](archived/BugFix_SSAO_AmbientResourceStateMismatch.md) | `ResourceBarrier` 状态不匹配 | SSAO 环境贴图资源状态错乱 → 对称屏障规则（规则 10） |
| [archived/BugFix_CityRender_UVWindingTintClamp.md](archived/BugFix_CityRender_UVWindingTintClamp.md) | City 地图视觉四连异常 | UV 镜像 / 绕序 / baseColor 黑 tint / 平铺 clamp 四个独立根因 |
| [archived/terrain_debug.md](archived/terrain_debug.md) | 地形渲染形变 | 根因分析与结论见原文（本表不复制细节） |

---

**延伸阅读**：现行渲染管线规范 `architecture/rendering/RenderPipelineSpecification.md`；
描述符/堆约束 `API_Constraints.md`；管线五层模型见 `architecture/rendering/` 总览。
