# 资产路径解析（Asset Path Resolution）

> **归属声明（2026-12-05 定案）**：路径解析**属于异步资源管线**，不属于场景编排器、ECS 装配、渲染或 UI。
> 编排/装配层假定拿到的已经是**绝对路径**（虚拟绝对 `/Content/...` 或物理绝对），**不做任何目录判断**。
>
> 唯一实现：`Engine/Core/Vfs.h`。本文是该实现的权威说明，其它文档提到路径时以本文为准。

---

## 1. 为什么需要它

引擎里所有 loader 内部都是裸 `std::ifstream`（相对**进程 CWD**，即 exe 目录），而资产文件里写的是逻辑引用
（`/Content/Models/KD-03/kd-03.dxmesh` 或 `Models/x.dxmesh`）。因此必须有一层把"逻辑引用"变成"物理路径"。

要求（也是踩过的坑）：

| 要求 | 违反的后果 |
|---|---|
| 基准只能有一套 | 2026-12-03～12-05 期间同时存在 ContentRoot / 项目根 / `Root+baseURL` 三套基准，同一相对串在不同链路解析成不同物理路径 |
| 解析只发生一次 | 编排器解析一遍、`AssetManager` 再解析一遍，口径一旦分叉就静默走错路径 |
| 结果必须归一化 | 解析结果同时是 `AssetManager` 的 cache key；`a/../b` 与 `b` 不归一化就是两条缓存 |
| 写回文件必须可移植 | 把 `D:/project/...` 展开结果写回场景 JSON，会让资产绑定本机盘符 |

---

## 2. 三条解析规则

| # | 引用形态 | 解析 |
|---|---|---|
| 1 | 盘符 / UNC 绝对路径（`D:/x`、`\\server\x`） | 原样，仅归一化 |
| 2 | 以 `/` 开头（`/Content/x`） | **虚拟绝对**：按挂载表最长前缀匹配 → `物理目录 + 余下部分` |
| 3 | 其它（`Models/x`） | 相对 `base`：`base` 为物理绝对目录 → 直接拼；为虚拟目录 → 先拼再查挂载表 |

出口统一 `weakly_canonical`（失败降级 `lexically_normal`）并统一正斜杠 —— 同一资产的任何写法收敛成同一个字符串。

API（`namespace DX12Engine::Core::Vfs`）：

| 函数 | 用途 |
|---|---|
| `Mount(vprefix, physicalDir)` | 注册只读挂载；同前缀重复注册即替换；空物理目录被忽略 |
| `Resolve(ref, base = {})` | 三规则解析 → 物理绝对路径 |
| `ResolveFromRoot(path)` | 以虚拟根为基准（等价旧的 "Root + 相对路径"） |
| `ResolveToVirtual(ref, base)` | 解析后转虚拟绝对 —— **解析器归一化专用** |
| `ToVirtual(physical)` | 物理 → 虚拟；不在任何挂载下时原样返回 |
| `DescribeMounts()` | 挂载表快照（启动日志诊断） |

---

## 3. 挂载表与虚拟根

虚拟根 = **项目根**：`Bootstrap::InitializeModules()` 步骤 0b 执行 `Core::Vfs::Mount("", ProjectConfig.Root)`。

选项目根而不是 `Content` 的直接好处：存量 `Content/...` 写法**天然是合法虚拟路径**，场景文件、
`AssetTool` 生成点、`.mat` 纹理引用都零迁移。

- 挂载表在 bootstrap 写一次，之后**只读**；读路径持 `shared_lock`（worker 线程解析资产安全）
- 必须在任何 PSO / 渲染器描述文件解析之前完成（`PSOFactory` 要读 `Content/Renderers/*.renderer.json`）
- 将来要加 Mods/DLC，只需再 `Mount("Mods", "<dir>")` 一条

---

## 4. 资产文件里的引用标准

| 容器 | 引用写法 | 解析基准 |
|---|---|---|
| `.scene.json` | 推荐**虚拟绝对** `/Content/...`；相对写法仍兼容 | 相对 `baseURL`（虚拟目录）；`baseURL` 缺省 = 场景文件所在目录 |
| `.character` | 虚拟绝对 `/Content/...`（迁移后）或相对自身目录（兼容） | `.character` 文件自身目录 |
| `.mat` | `Texture/...` 这类引用按虚拟路径 | 虚拟根（经 `ResolveFromRoot`） |

`baseURL` 的语义：**场景内引用的虚拟目录前缀**，不是文件系统拼串参数。有了虚拟绝对写法它可以是可选的
（留给"引用相对 baseURL"的写法用）。

> `.character` 曾经没有任何标准（临时生成），2026-12-05 补齐 `Schemas/character.schema.json` 作为唯一规范。

---

## 5. 各层职责（这是本方案的核心）

| 层 | 做什么 | 不做什么 |
|---|---|---|
| **解析器**（`SceneLoader::LoadFromFile` / `ParseCharacterFile`） | 知道容器在哪，把容器内引用归一化成**虚拟绝对**（`ResolveToVirtual`） | 不碰 GPU、不建 ECS 实体 |
| **资产管线入口**（`AssetManager::Load/LoadBatch/LoadAnimation`、`SkeletonLoader::LoadSkeletonFile`、`AnimLoader::LoadAnimationFile`、`Async::ParseMaterialFile`、`AssetLoader`） | 用 `ResolveFromRoot` 把虚拟绝对 / 物理绝对统一转物理；生成 cache key | 不再需要调用方告诉它基准；**2026-12-06**：`Skeleton/AnimationManager::LoadFromJSON` 已删除，路径解析只在资产层 |
| **编排器**（`SceneTaskOrchestrator` / `CharacterTaskOrchestrator`） | 依赖收集、提交批、组装、发事件 | **不做目录处理**（不再算 baseURL / 容器目录，不再改写依赖路径） |
| **装配层**（`SceneEditor` / `CharacterEditor` 的实体装配） | 读 `EntityDesc` 建组件 | **不调解析函数** |
| 渲染 / 剔除 / 阴影 | 消费句柄 | 完全不感知路径 |

判据：**如果一段代码需要知道"容器文件在哪"，它属于解析器；如果需要知道"物理文件在哪"，它属于管线入口；
其它层一律只持有已经解析好的字符串。**

---

## 6. 已删除的入口（历史）

| 旧实现 | 基准 | 删除原因 |
|---|---|---|
| `Core::ResolveContentPath` | ContentRoot | 与场景 baseURL 基准分叉，两者无法同时成立 |
| `AssetLoader::ResolveAssetPath` + `Initialize(contentRoot)` | 项目根（wstring） | 双份拼接逻辑 |
| `SceneTaskOrchestrator::resolve` | `Root + baseURL` | 编排器做目录决策，职责错位 |
| `GameContext::ResolvePath` | 项目根 | 同上（现转发 `ResolveFromRoot`） |
| `PSOFactory` ×3 / `RendererManager` ×1 字符串硬拼 | `root + "/Content/Renderers/"` | 硬拼不可维护，改走虚拟路径 |

`ProjectConfig.ContentRoot` 字段**保留**，但只用于编辑器 UI 的浏览根（`EditorAssetManager` / `EditorFileManager`），
不参与任何资产解析。

---

## 7. 校验与迁移

- schema：`Schemas/scene.schema.json`、`Schemas/character.schema.json`（路径字段均声明了解析基准）
- 迁移/巡检脚本：`scripts/migrate_paths_to_vfs.mjs`
  - 默认 **dry-run**，只报告将要改动的条目
  - `--write` 才写盘，并对每个文件生成 `.bak-vfs` 备份
  - 规则：把能确定绝对落点的相对引用改写成 `/Content/...`；无法确定（指向不存在的文件）只报告不修改

---

## 8. 相关文档

- `Docs/architecture/core/ProjectConfigSystem.md` —— 项目配置与 Vfs 接口
- `Docs/architecture/assets/CharacterAsset.md` §11.3 —— 角色资产的路径归属
- `Docs/architecture/scene/SceneFileAndLoading.md` —— 场景 `baseURL` 语义
- `Docs/architecture/editor/EditorDocumentModel.md` —— 文档层与 worker 线程约束
