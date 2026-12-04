> **状态（2026-12-05 文档整理）：批次 A/B 已完成，后续方向并入 [`TODO.md`](../TODO.md)「P2 · 清理残留」，本文件归档保留为历史（清理方法学参考）。**

# 代码残留清理记录（2026-12-02）

> 触发：源码里存在一类"迁移完成但旧系统还挂着"的注释承诺，例如
> `// 2026-08-10 迁移：调用点改走剔除层门面 …（旧系统 OctreeSystem 保留作参考，稳定后移除）`。
> 本文记录按注释标记普查后的判定与清理结果，作为同类清理的方法参考。

---

## 一、方法

1. 按标记词普查：`保留作参考` / `稳定后移除` / `旧系统` / `迁移：` / `已废弃` / `deprecated` / `legacy` / `临时|暂不|暂未`；
2. 对每条命中判断**三类之一**：
   - **可删死代码**：注释掉的代码块、其下已无成员的分区注释、指向已删文件的承诺；
   - **仅订正注释**：代码仍在用，但注释说"已废弃/保留"与事实不符；
   - **暂不可动**：分支仍可达、或属有意保留的兼容/防御逻辑。
3. 删除前必须**取证无引用**（grep 符号 + CMake 源列表 + 是否被其它文件 include）。

## 二、批次 A：删除死代码（4 处）

| 位置 | 内容 | 取证 |
|:--|:--|:--|
| `Editor/EditorLib/Core/Editor.cpp` | 注释掉的 `m_viewportInput->Shutdown()/reset()` 关闭块 | 全仓 `m_viewportInput` 仅剩注释；`EditorViewportInput` 类型已不存在 |
| `Editor/EditorLib/Core/Editor.cpp` | 视口缩放分支里注释掉的 `m_viewportInput->SetViewportSize()` 两行 | 同上 |
| `Editor/EditorLib/Core/Editor.h` | 注释掉的 `std::unique_ptr<EditorViewportInput> m_viewportInput;` 成员声明 | 同上（改为一句历史说明，保留"输入已由 EditorCameraSystem 接管"的事实） |
| `Engine/Renderer/Effects/AO/AmbientOcclusionManager.h` | `// ---- 法线绘制 PSO/根签名 ----` + `// （已废弃…）` 分区注释 | 其下**没有任何成员声明**；AO 已改为读 G-buffer 法线，无 `NormalPSO/DrawNormals` 残留 |

> 说明：`OctreeSystem.cpp/.h` 本身**早已删除且不在 CMake 源列表**，因此本轮没有文件级删除。

## 三、批次 B：订正过期/错误注释（10 处）

| 位置 | 原注释问题 | 订正 |
|:--|:--|:--|
| `Engine/Renderer/CullingLayer/SpatialHashGrid.cpp:15` | 称原文件"保留作参考，稳定后移除" | 改为"该文件已于 2026-08-10 删除，逻辑完整迁移至本文件"（保留溯源） |
| `Editor/EditorLib/Core/Editor.cpp:521` | 同上 | 改为"旧系统 OctreeSystem 已于同日删除" |
| `Editor/EditorLib/Core/Systems/EditorOctreeCullingSystem.cpp:39` | 同上 | 去掉"（旧系统保留作参考）" |
| `Editor/EditorLib/Scene/EditorSceneManager.cpp` ×4（121/144/281/1078） | 同上 | 统一改为"（旧系统文件已删除）" |
| `Engine/Asset/IO/Loader/SceneDescription.h`（`EntityDesc::children`） | 标注"已废弃，向后兼容" | **与事实不符**：`SceneLoader` 解析、`SceneConstructor` 与 `EditorSceneManager` 递归消费 → 改为"实体子层级（包含/组合关系）" |
| `Engine/ECS/Core/Components/Water.h`（`waveParamIndex`） | 标注"已废弃" | **与事实不符**：`WaterRenderItemBuilder` 仍在赋值、`WaterManager` 按索引使用 → 改为"由构建器填充的运行时状态" |
| `Editor/EditorLib/Scene/EditorSceneManager.cpp:153`（空路径→默认场景） | 标注"已废弃，保留代码兼容" | 该分支**仍可达**（无场景文件时兜底）→ 改为"兼容分支：无场景文件时的兜底" |

## 四、明确保留（本轮不动，原因记录）

| 项 | 原因 |
|:--|:--|
| `SceneDescription.h` 的二进制 `.scene` 相关字段、`waterBlocks` 等 | 用户已定案"二进制格式退役、不考虑兼容"，但字段仍被解析器读取，删除需连带改解析路径 → 单独立项 |
| `deprecated`（13 文件）/ `legacy`（16 文件）/ `临时|暂不|暂未`（25 文件） | 规模大且多数是**有意保留**（旧路径对照、兼容入口、被注释掉的实验代码）；逐条判断需要单独评审，避免误删仍可用逻辑 |
| `EditorSceneManager.cpp:1045` 的"L2a/L2b 旧路径已废弃（2026-08-10 完整清理）" | 陈述的是**已完成的清理**，不是待办承诺 → 保留 |

## 五、验证

- `保留作参考` / `稳定后移除`：**全仓 0 命中**；
- 两处错误的"已废弃"注释：0 命中；
- 删除处语法完整（`Editor.h` 成员区、`Editor.cpp` 退出流程上下文完好）；
- CMake 源列表无 `OctreeSystem`，无指向已删文件的 include；
- 剩余 `OctreeSystem` 字样全部是**历史溯源注释**（"已于某日删除"），属有意保留。

## 六、后续可继续的清理方向

1. **孤儿文件扫描**：列出 `Engine/**/*.cpp` 中未出现在 CMake 源列表里的文件（可能有整文件死代码）；
2. **符号级审计**：对 `deprecated` 标记的成员/函数做引用计数，归零的成对删除（声明 + 定义 + 类型）；
3. **二进制场景路径退役**：`LoadFromFileBinary` / `waterBlocks` 等按既定定案单独一轮清理。
