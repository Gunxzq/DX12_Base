# 复合资产展开（Expander）—— 展开在哪发生 · 任务归谁

> 状态：📋 **计划性规范（2026-12-06）** —— `Expander` / `ExpandedAsset` / `ExpandContext`、以及携带 type+context 的
> `LoadBatch` 重载**尚未实现**；**现状**是各 Loader 在解析函数内同步内联展开（`.character` 已落地：骨架/材质/剪辑展开为值；
> `.scene` 只做路径展开）。本文的重点**不是**"平表长什么样"，而是 **展开发生在哪个位置** 与 **这个任务归谁**。
>
> 规则归属：形态与不变量（平表 + 索引、I1~I7、顶层表范围、命名与顺序）见 **`AssetDefinition.md §二/§四`**，
> 本文不重复；四角色流程见 **`AssetPipeline.md`**。本文只保留展开专属的实现细节。

---

## 〇、一句话

展开 = 把"复合资产语义"落成"**值语义的平表模型**"的那一步。它**不属于资源加载**，属于**编排的前置步骤**：
由**消费者**（场景/角色各自的入口）发起，作为**纯 CPU 任务**在后台跑，产物交给编排器去 `LoadBatch`。

```
源文件（工具生成）          Expander（纯工具，可后台）              异步加载（原子资产）
平表 + 索引  ──────▶  递归展开 → 表合并 → 实体展平  ──────▶  AssetManager::LoadBatch
                       ↓                                        ↓
                   ExpandedAsset（内存态，值语义）           每个原子资产一个句柄
```

---

## 一、展开在哪发生

### 1.1 三个位置对照

| 位置 | 谁发起 | 现状 | 目标 |
|:--|:--|:--|:--|
| **Loader 解析函数内（同步）** | Loader 自己 | ✅ 现实现：`ParseCharacterFile` 内展开骨架/材质/剪辑为值；`SceneLoader` 只做**路径**展开 | ⚠️ 过渡保留 —— 复合资产变多后，Loader 会被撑成"半个编排器" |
| **后台纯 CPU 任务**（`LoadTask.cpuWork`，`gpuWork == nullptr`） | 消费者入口（编排器 / 文档 handler） | ❌ 未实现 | ✅ **目标态**：展开在 worker 线程跑，主线程只拿结果 |
| 装配期 / 渲染期 / UI | 装配器 / 渲染系统 / 面板 | ❌ 现在就不许 | ❌ **永远禁止** |

### 1.2 线程与阶段边界

| 阶段 | 线程 | 干什么 | 不干什么 |
|:--|:--|:--|:--|
| ① 解析 / 展开 | 现状：调用方线程；目标：**后台 worker** | 读文件、值解析、表合并/去重、实体展平、引用链归因 | 不碰 GPU、不注册句柄、不调 `AssetManager::Load*` |
| ② 批加载 | 主线程发起，后台执行 | `LoadBatch` 原子资产（扁平清单） | 不展开、不改结构 |
| ③ 装配 | 主线程 | 产物 → ECS 实体/组件 | 不展开、不加载、不解析文件 |

**关键事实（2026-12-06 核对）**：`BackgroundExecutor` **只在有 `gpuWork` 时才入 GPU 队列**；`gpuWork == nullptr`
的任务走 **Phase 5 延后主线程回调**（`BackgroundExecutor.cpp:104-110` / `:254`）。
→ 含义：所谓"纯 CPU 任务"的 `onComplete` **是回主线程执行的**；因此 cpuWork 里不要放会长时间阻塞的活，
展开本身应尽量在 worker 段完成，主线程只做"接结果 → 提交 `LoadBatch`"。

### 1.3 为什么必须是"装载期 + 后台 + 纯 CPU"

| 理由 | 说明 |
|:--|:--|
| 与 GPU 无关 | 展开只读文件 + 做值解析；塞进 GPU 录制任务只会白占渲染线程的时间片 |
| 可能递归多文件 | 复合 → 复合（`a.scene → b.character → c.mat`），放主线程会直接卡首帧 |
| 产物要能跨线程 | 展开结果必须是**值语义**（可拷贝），不能在后台产出句柄/管理器指针 |

---

## 二、任务归谁

### 2.1 Expander：无状态纯工具（不"持有"任务，只被调用）

- free function + 调用期 `ExpandContext`（栈上；`visited` 防环、`chain` 归因、`maxDepth`）；
- 不单例、不缓存可变状态、不知道"谁调用了我"；
- 失败返回 `error` + 引用链，**绝不产出半份模型**。

### 2.2 谁提交、谁不负责

| 角色 | 负责展开？ | 说明 |
|:--|:--:|:--|
| Loader（解析器） | ✅ **现状承担** | 过渡期：内联展开写在各 Loader 解析函数里 |
| **Orchestrator（编排器）** | ✅ **目标承担（发起者）** | 按文件类型拥有展开语义——它才知道"这类复合资产由哪些表组成、要加载什么" |
| AssetManager | ❌ | 只处理**原子资产**；不知道复合结构（见 `AssetPipeline.md §2.3`） |
| Assembler（装配器） | ❌ | 只吃**产物**；若它展开，装配期就会读文件 |
| 渲染系统 / 面板 / UI | ❌ | 任何渲染或 UI 路径都不许触发文件解析 |

**结论：展开任务归"消费者（编排器）发起"，Expander 只提供纯函数，AssetManager 只吃扁平清单。**

### 2.3 产物归属链

```
消费者入口（编排器 / 文档 handler）
  └─ 提交纯 CPU 任务 ──▶ Expander（后台 worker）
        └─ ExpandedAsset（值语义：平表 + 索引 + provenance）
              └─ 编排器：扁平依赖清单 ──▶ AssetManager::LoadBatch
                    └─ onAllComplete（主线程）：句柄回填 ──▶ 装配器
```

**产物只能是 `ExpandedAsset`（值语义）**：句柄、Manager 指针、GPU 类型一律不得出现在展开产物里。
`ExpandedAsset` 是**场景与角色共用**的装配输入类型——装配器只有一种入参，差别只在各自的 `Expand*`。

---

## 三、源格式形状（以角色为例，KD-03 实测）

```json
{
    "version": 4,
    "name": "KD-03",

    "meshes":    [ "kd-03.dxmesh", "gun.dxmesh" ],
    "skeletons": [ "kd-03.bone" ],
    "materials": [
        { "path": "Materials/kd-03_000.mat" },
        { "path": "Materials/kd-03_001.mat" },
        { "path": "Materials/kd-03_002.mat" },
        { "path": "Materials/kd-03_003.mat" },
        { "path": "Materials/kd-03_004.mat" },
        { "path": "Materials/kd-03_005.mat" },
        { "path": "Materials/kd-03_006.mat" },
        { "path": "Materials/kd-03_007.mat" },
        { "shader": "PBR/Standard", "params": { "baseColor": [0.9, 0.2, 0.2, 1.0] } }
    ],

    "parts": [
        { "name": "body", "mesh": 0, "skeleton": 0, "slots": [0, 1, 2, 3, 4, 5, 6, 7] },
        { "name": "gun",  "mesh": 1, "socket": "grip_r", "slots": [8] }
    ],

    "clips": {
        "stand": "/Content/Animations/robo_stand_1.anim",
        "walk":  "/Content/Animations/robo_walk01_2.anim"
    },
    "defaultClip": "stand"
}
```

| 键 | 类型 | 说明 |
|:--|:--|:--|
| `meshes[]` | string[] | 网格路径平表 |
| `skeletons[]` | string[] | 骨架路径平表（角色通常 1 条；仍保留表：与场景同构、便于表合并、未来换骨架变体可用） |
| `materials[]` | array | 材质平表：元素为 `{ "path": "*.mat" }` 或内联定义 |
| `parts[].mesh` | integer | → `meshes[]` 下标 |
| `parts[].slots[]` | integer[] | → `materials[]` 下标，**数组顺序 = 子网格槽位顺序** |
| `parts[].skeleton` | integer | → `skeletons[]` 下标（省略 = 继承角色级骨架） |
| `parts[].parent` / `socket` | string | 引用**部件名** / **锚点名或骨骼名**（名字键，见总纲 I6） |
| `clips` | object | 名字 → 路径（名字键：动画名是 gameplay 稳定标识） |

**嵌套深度**：`parts[] → slots[]`（2 层，元素是整数）；材质在顶层。相比"槽位内嵌材质定义"的最深 4 层，**层级减半**。

场景（`.scene`，同样由工具生成）形态一致：顶层 `meshes[] / materials[] / skeletons[] / terrains[]`，
`entities[].mesh` 存网格下标、`entities[].slots[]` 存材质下标、`entities[].skinned.skeleton` 存骨架下标。

---

## 四、Expander 结构（计划性骨架）

```cpp
namespace DX12Engine::Resource::Expand {

// 调用期上下文（栈上；非全局、非单例）
struct ExpandContext {
    uint32_t maxDepth = 4;
    Resource::HeapTag heapTag = Resource::HeapTag::Default;
    std::unordered_set<std::string> visited; // 归一化虚拟绝对路径：防环 + 去重
    std::vector<std::string> chain;          // 引用链（错误归因）
};

// 展开产物：平表 + 索引（值语义；无句柄、无管理器指针、无 GPU 类型）
struct ExpandedAsset {
    std::vector<std::string>  meshes;
    std::vector<std::string>  skeletons;
    std::vector<std::string>  terrains;
    std::vector<MaterialDesc> materials;      // 内联值
    std::vector<std::string>  materialPaths;  // 与 materials 同下标；非空 = 来自 .mat

    struct Entity {
        std::string          name;
        int32_t              mesh         = -1; // → meshes[]
        std::vector<int32_t> slots;             // → materials[]/materialPaths[]
        int32_t              skeleton     = -1; // → skeletons[]
        int32_t              clip         = -1; // →（展开期按名字选中的剪辑）
        int32_t              parent       = -1; // → entities[]（必须更靠前）
        std::string          socket;
        bool                 castsShadow    = true;
        bool                 receivesShadow = true;
    };
    std::vector<Entity> entities;

    struct Provenance { std::string assetPath; std::string partName; int32_t entityIndex; };
    std::vector<Provenance> provenance; // 1→N 展开来源
};

bool ExpandCharacter(const std::string &path, ExpandContext &ctx, ExpandedAsset &out, std::string &error);
bool ExpandScene(const std::string &path, ExpandContext &ctx, ExpandedAsset &out, std::string &error);

} // namespace DX12Engine::Resource::Expand
```

---

## 五、两级任务时序

```
第 1 轮（纯 CPU，可后台）  展开
  cpuWork   = 读文件 → 递归展开子复合 → 表合并/去重 → 实体展平 → 填 provenance
  gpuWork   = nullptr（无 GPU 工作）
  onComplete（主线程）= 得到 ExpandedAsset        ← 注意：无 gpuWork 的任务回调走 Phase 5（主线程）
        ↓
第 2 轮（单层）  AssetManager::LoadBatch(扁平清单)
  条目 = { path, type, context }（.anim 必须显式 type + 骨架上下文）
        ↓
批次 onAllComplete（主线程）→ 句柄回填 → 装配器
```

**禁止**在任务内部再提交任务（`AssetBatch` 单层完成判定 + `activeSubTasks` 手工计数，嵌套必然漏账）。

---

## 六、校验清单

| 层 | 检查 |
|:--|:--|
| Schema | 键类型、必填、下标为整数、平表元素形态 |
| 解析期 | 下标越界、表内重复路径（应去重）、`parent` 指向更靠前实体、`socket`/`clips` 名可解析 |
| 展开期 | 防环命中、深度超限、引用链完整、失败整份失败 |
| 装配期 | 句柄全部有效、槽位数与子网格数一致 |

---

## 七、推进顺序（计划性）

| 顺序 | 事项 | 依赖 |
|:--:|:--|:--|
| 1 | `ExpandedAsset` + `ExpandContext` 类型落地 | 无 |
| 2 | `ExpandCharacter` / `ExpandScene`（无状态） | 1 |
| 3 | `LoadBatch(std::vector<AssetLoadItem>)`（携带 type + context，支持 `.anim`） | 1 |
| 4 | 编排器改吃 `ExpandedAsset`，输出平铺句柄 | 2、3 |
| 5 | 装配器统一入参（场景 / 角色共用） | 4 |
| 6 | 只读依赖 registry（可选优化） | 2 |

---

## 八、待决

| # | 问题 |
|:--:|:--|
| 1 | `.scene` 源格式是否本轮一并改为平表 + 索引（AssetTool 侧改造）；还是先只做 `.character` |
| 2 | 只读依赖 registry 是否本版实现（建议不做） |
| 3 | `parts[].skeleton` 是否允许部件级覆盖（多骨架部件，如换骨架变体） |
| 4 | **现状过渡期**：Loader 内联展开与目标 Expander 并存多久、由谁先迁（建议：新增复合资产一律走 Expander，旧资产不回溯） |

---

## 九、规则归属（本文不重复规则本体）

| 规则组 | 落在哪 |
|:--|:--|
| 平表 + 索引、顶层表范围、六步扩展、命名与顺序 | `AssetDefinition.md §2.3 / §2.4` |
| 不变量 I1~I7（下标封闭 / 去重 / 无环 / 展平 / 名字键 / 确定性） | `AssetDefinition.md §2.2` |
| E 组（Expander 职责）、S 组（共享归属） | `AssetDefinition.md §4.1 / §4.2` |
| 四角色流程、路径职责、事件与产物流转 | `AssetPipeline.md` |
| 三大引擎对照（glTF / UE / Unity / Godot / Frostbite 的"工具生成 + 只读依赖图"共同点） | 见 `AssetDefinition.md §2.5`（glTF 对齐）与本文 §一.3（位置选择） |
