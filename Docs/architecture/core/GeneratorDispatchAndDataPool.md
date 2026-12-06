# 生成器分发与共享数据池边界（设计记录）

> 日期：2026-12-04　状态：**仅记录设计，未实施**
> 优先级：**低于**当前编辑器加载/会话管线改造（见 `Docs/architecture/editor/documents/EditorDocumentModel.md` §六、§七）
> 起因：准备新增第二个生成器（预制体 / 脚本 JSON）时，发现"事件侧纯整数索引"与"数据侧字符串 key"的**形态错配**，
> 顺带厘清了共享数据池两套机制的边界。本文字面为"生成器分发"，实际是一份**通用的异步产物投递规范**，
> 任何"后台产出 → 帧相位消费"的链路都适用，不只是生成器。

---

## 一、现状（2026-12-04 核对）

### 1.1 事件侧：单一事件 + payload 双段索引

| 环节 | 代码 | 内容 |
|:--|:--|:--|
| 事件定义 | `Engine/Event/EventRegistry.h:27-28` | `GeneratorTaskCompleteEvent (0x00000500, P2_Normal)`，注释原文：**"通用生成器任务完成事件（payload 高位编码生成器类型，低位编码任务数据）"** |
| 生成器类型 | `Engine/Scene/SceneConstructor.h:36-41` | `constexpr uint32_t GENERATOR_TYPE_SCENE_CONSTRUCTOR = 0;`，约定"各生成器在各自头文件中定义自己的类型 ID，引擎 CORE 不感知具体类型" |
| 发送端 | `Engine/Scene/SceneConstructor.cpp:1499` | `payload = (genType << 32) \| sceneId` |
| 消费端（Editor） | `Editor/EditorLib/Scene/EditorSceneManager.cpp:271-276` | 拆高位 → `if (generatorType != GENERATOR_TYPE_SCENE_CONSTRUCTOR) return;`（静默路由掉） |
| 订阅方式 | `EditorSceneManager.cpp:303-305` | `.phase = EarlyUpdate`、`ThreadType::Main`、`interestedMessages = {GeneratorTaskCompleteEvent}` |
| 数据分工 | 根 `README.md:124` | "跨线程数据传递通过 **SharedDataStore** 中转，配合 **Event System** 的 64-bit Payload 完成通知，**不直接共享指针**" |

**设计要点（已经正确，无需改动）**：事件只携带**索引**（类型 + 任务号），数据留在共享池；事件的 64 bit 正好分成两个 32 bit 段。

**现状缺口**：全工程只有 `GENERATOR_TYPE_SCENE_CONSTRUCTOR = 0` 一个实现者。这套"多生成器靠 payload 路由"的**能力已具备，但多生成器并存从未被跑通过**。

### 1.2 数据侧：两套机制并存，职责不同

| | **A. 二进制槽位池** | **B. 类型擦除 any 表** |
|:--|:--|:--|
| 定义 | `DataSlotPool` + `DataPool` + `DataSlotHandle` | `SharedDataStore::m_typedDataStore`（`SharedDataStore.h:126`） |
| 存储类型 | `unordered_map<string, AssetInfo>` + `void*` | `unordered_map<std::string, std::any>` |
| 句柄 | `DataSlotHandle { index:18 \| generation:10 \| poolId:4 }`，整体 **32 bit**，可 `operator uint32_t()` / `FromUint32()`（`DataSlotPool.h:17-36`） | 字符串 key |
| 访问接口 | `AllocateSlot(poolId)` / `RegisterData(handle, void*, size)` / `StoreData(handle, ptr, size)` / `void *GetData(handle)`（`SharedDataStore.h:38-55`） | `StoreTypedData<T>` / `GetTypedData<T>` / `RemoveTypedData`（`:74-91`） |
| 生命周期 | 状态机 `Empty→Loading→Ready→Error→PendingRelease`（`DataSlotPool.h:14`）+ 引用计数 + **fence 延迟回收**（`ScheduleRelease(handle, pendingFence)` / `Reclaim(fence)`） | 手动 `RemoveTypedData`，无自动回收 |
| 类型信息 | **无**（纯字节，符合"二进制无类型"的定位） | 有，运行时存在 `std::any` 内 |
| 承载对象 | 顶点 / 索引 / 纹理 / PCM 等**大块二进制**，按 `ResourceSystemConfig` 预分配池预算 | **生成器产物**（`SceneConstructData` 等结构化 C++ 对象） |

### 1.3 三处形态错配（这才是要解决的问题）

| # | 错配 | 证据 | 后果 |
|:-:|:--|:--|:--|
| 1 | 事件是**整数索引**，数据却是**字符串 key** | key 拼在 3 处：`SceneConstructor.cpp:1290`、`EditorSceneManager.cpp:278`、`GameSceneManager.cpp:59`，均为 `"scene_construct_" + to_string(id)` | 新增生成器必然漏改一处 → 取不到数据；每次消费都要 `to_string` + 字符串哈希 |
| 2 | taskId 是**各生成器私有的自增** | `SceneConstructor.cpp:1288-1289`：`static std::atomic<uint32_t> s_sceneId{0}` 是**函数级 static**，只被 `SceneConstructor::OnDependenciesLoaded` 自增 | 第二个生成器必然另起计数器，两个都从 1 开始 → **payload 低 32 位与 key 同时冲突** |
| 3 | 产物**无自身身份字段** | `SceneConstructData`（`SceneConstructor.h:57+`）里没有 `genType` / `taskId` | 消费方拿到数据无法自校验"这是不是我这类型产生的" |

---

## 二、故障模型（含一条对早期认知的更正）

`GetTypedData<T>` 的实现是：

```cpp
// SharedDataStore.h:79-86
template <typename T> std::shared_ptr<T> GetTypedData(const std::string &key) const {
    std::shared_lock lock(m_assetMutex);
    auto it = m_typedDataStore.find(key);
    if (it != m_typedDataStore.end()) {
        return std::any_cast<std::shared_ptr<T>>(it->second);   // it->second 是 const std::any&
    }
    return nullptr;
}
```

**更正**：此前曾认为"类型不匹配只会返回空指针（静默失败）"。实际**不成立** ——
`std::any_cast<T>(const std::any&)` 走的是**值返回重载**，类型不匹配时**抛 `std::bad_any_cast`**（返回 nullptr 的是 `any_cast<T>(any*)` 指针重载）。

三种错误形态的真实症状：

| 错误 | 症状 | 定位难度 |
|:--|:--|:--|
| key 拼错（前缀/编号不一致） | `GetTypedData` 返回 `nullptr`，上层若判空 → 静默不加载 | 中（需比对日志里的 key） |
| key 对、**类型不对** | **抛 `std::bad_any_cast`**；System 回调里若无 try/catch → terminate | 高（崩在消费相位，栈指向 any_cast） |
| 两个生成器编号撞车 | 后者覆盖前者产物 / 前者取到后者数据 | 极高（表现为"偶尔串数据"） |

**由此得出的硬约束**：类型校验必须在 `any_cast` **之前**，用 `std::any::type()` 比对；不能靠"cast 完判空"。
好消息是 `std::any` 自带 `type()`，这个前置校验是免费的。

---

## 三、设计

### 3.1 整数 key 通道（消除字符串拼接）

既然事件只带索引，而 any 表用字符串 key，就补一条**整数 key 通道**（纯新增重载，不动现有字符串接口，也不动 A 池）：

```cpp
// SharedDataStore 新增
void             StoreAny(uint64_t key, std::any value);
const std::any*  FindAny(uint64_t key) const;    // 先查 type()，再决定是否 cast
void             RemoveAny(uint64_t key);
// 内部：std::unordered_map<uint64_t, std::any> m_indexedDataStore;
```

**关键推论：payload 本身就是 key。** 于是：

| 现状 | 改后 |
|:--|:--|
| key = `"scene_construct_" + to_string(id)`，拼在 3 处 | key = **payload**（`genType << 32 \| taskId`） |
| 消费方必须知道 key 格式 | 消费方手里已有 payload，直接查 |
| `MakeConstructKey` 这类字符串构造层 | **不需要存在** |
| 字符串哈希 + 每次 `to_string` | 整数哈希 |

### 3.2 全局 taskId

```
Engine/Core/GeneratorTaskId.h
    uint32_t NextTaskId();      // 进程级 atomic，所有生成器共用
```

替代 `SceneConstructor.cpp:1288` 的私有 `s_sceneId`。收益不止"不撞号"：**taskId 全局唯一之后，它可以直接充当"归属会话 id"**，
从而让未来 `sessionId == taskId`，`ownerDocumentId` 那类手工透传字段可以退场（见 `EditorDocumentModel.md` §6.7 的会话层收敛方向）。

### 3.3 注册表 + 单一分发系统

这是 `AssetManager` 的镜像：

```
AssetManager ：1 个 Load 入口 + N 条 RegisterLoader 注册
生成器侧     ：1 个分发 System + N 条 RegisterGenerator 注册
```

```cpp
// Engine/Core/GeneratorRegistry.h
struct GeneratorEntry {
    uint32_t            genType;
    const char         *name;          // 日志 / 可枚举（未来喂给"文件类型 → 构造器"UI）
    std::type_index     productType;   // ★ cast 前用 any.type() 比对，杜绝 bad_any_cast
    std::function<bool(uint64_t key)> handler;   // 取产物 + 装配，返回成功
};
void      RegisterGenerator(GeneratorEntry entry);
const GeneratorEntry *FindGenerator(uint32_t genType);
std::vector<const GeneratorEntry *> EnumerateGenerators();
```

分发 System（**全工程只有这一个**，`.phase = EarlyUpdate`、`ThreadType::Main`、订阅 `GeneratorTaskCompleteEvent`）：

```
on GeneratorTaskCompleteEvent:
    (genType, taskId) = UnpackPayload(ctx.payload)
    entry = FindGenerator(genType)
    if (!entry)                    → Warn("未注册的生成器类型 %u") 后 return      # 不再静默
    any = FindAny(ctx.payload)
    if (!any)                      → Warn("产物缺失 key=%llu") 后 return
    if (any->type() != entry->productType)
                                   → Error("类型不匹配: 期望 X, 实际 Y") 后 return  # 不 cast，不抛
    ok = entry->handler(ctx.payload)
    if (ok)                        → RemoveAny(ctx.payload)
```

**为什么选它（三方案对比）**：

| 方案 | 优点 | 缺点 | 结论 |
|:--|:--|:--|:--|
| 每生成器一个 System，各自订阅同一事件（事件系统支持多订阅：`SystemRegistry.cpp:23-25` 的 `s_messageToSystems[msgType]` 是 vector） | 职责最单一 | 系统数随生成器线性增长；类型校验逻辑必然复制 N 遍 | ❌ |
| 单一 System 内 `switch(genType)` | 少一个系统 | 分支里直接写装配，职责混杂；新增生成器要改这个系统 | ❌ |
| **单一分发 System + 注册表** | 新增生成器 = 加一条注册 + 一个入口函数，**不动调度、不动分发器**；注册项可枚举；类型校验只有一份 | 共用一个相位（本来也该一致） | ✅ |

### 3.4 池边界（硬规范，写死以免反复讨论）

| 通道 | 承载 | 禁止 |
|:--|:--|:--|
| **A. 二进制槽位池**（`DataSlotHandle` + `void*`） | 大块二进制：顶点 / 索引 / 纹理 / PCM / 异步加载缓冲 | **禁止**承载非 POD 结构（`std::string` / `vector` / `unordered_map` 的构造析构搬进 `void*+size` 需要 placement-new，对齐/移动/异常全是雷）；**禁止**把一次性中转产物塞进来挤占资源池预算 |
| **B. any 通道**（字符串 key 或整数 key） | 结构化 C++ 对象：`SceneConstructData`、未来的脚本/预制体产物 | **禁止**承载大块二进制（`std::any` 存大 vector 会多一次堆分配与拷贝语义，且失去 fence 生命周期管理） |

**为什么生成器产物不迁 A 池**（曾评估过，结论是不做）：
`DataSlotHandle` 32 bit 确实正好塞进 payload 低段，但（1）产物非 POD；（2）槽位索引 18 bit，池预算来自 `ResourceSystemConfig` 预分配，生成器产物会与资源抢预算；
（3）A 池的 fence 回收语义面向"资源长期驻留"，而生成器产物是"消费即弃"，用 fence 反而更重。

---

## 四、与既有文档的关系

| 文档 | 关系 |
|:--|:--|
| `AssetPipeline.md` §二.2 / §五 | **不变**。本文不改"loader 解析、构造器编排、依赖用计数聚合"这三条定案；只统一"完成后怎么投递"这一段 |
| `EventSystemAndDataLayer.md` §方向 B | 相关但不同：那里的待办是"**地形**改用 `StoreTypedData` 替代 `shared_ptr` lambda capture"；本文是"**生成器侧**统一投递通道"。两者可一并做，也可分开 |
| `EditorDocumentModel.md` §六 / §六点八 | 刀序不变。本文的 Step 1 是纯重构，不阻塞编辑器管线改造 |
| 根 `README.md:124` | 本文是其"事件带索引、数据放池"原则的具体化 |

---

## 五、落地顺序（未立项，仅供参考）

| 步 | 内容 | 行为变化 | 验证 |
|:-:|:--|:-:|:--|
| **1** | 整数 key 通道 + `NextTaskId()` + `Pack/UnpackPayload` + `GeneratorRegistry`（先只注册 genType=0 一条）+ 分发 System 接管现有消费 | **零行为变更**（场景加载完全不变，只是日志 key 呈现方式改） | 场景加载照旧；`EnumerateGenerators()` 打印出唯一一条 `SCENE_CONSTRUCTOR(0)` |
| **2** | 新增第二生成器（建议**预制体 `.prefab.json`**：产物复用 `SceneConstructData`，不引入第二契约） | 新增能力 | 两生成器交替：taskId 单调不重号、两个 key 不同、各自消费方只处理自己那条；反向验证另一系统零日志 |
| **3** | 若需要"纯数据模板"（`entities` 可为空）再给产物加 `kind` 语义 | 可选 | —— |

第 1 步是纯重构、可独立提交；第 2 步才引入新能力。**不要跳过第 1 步直接做第 2 步**——否则又会多一份私有 taskId 与私有 key 拼接。

---

## 六、验证断言（编译后照此核对）

```
1) 单生成器回归（Step 1 后）
   场景加载日志与改动前逐项一致；不再出现任何字符串 key 字样
   [GeneratorDispatch] genType=0 taskId=N → handler ok（新增的可观测点）

2) 双生成器（Step 2 后）
   [GeneratorDispatch] genType=0 taskId=1 …（场景）
   [GeneratorDispatch] genType=1 taskId=2 …（预制体）      ← taskId 全局单调
   两个消费方各自只处理自己那条（对方 genType 不出现自己的日志里）

3) 负向
   未注册 genType → 明确 Warn（含数值），不崩
   产物类型不匹配 → 明确 Error（含期望/实际类型名），不崩、不抛
   产物缺失 → 明确 Warn（含 key），不崩
```

---

## 七、Game 端边界

**定案（2026-12-04）**：Game 端**无限期延期**，待编辑器端成型后再改造。

因此本文所有设计**不为 Game 保留兼容**：

- 整数 key 格式可自由统一，无需保留 `"scene_construct_"` 旧字符串；
- `GameSceneManager.cpp:52-81` 与 `EditorSceneManager.cpp` 是两份重复实现（且相位不同：Game 为 `TaskPhase::Render`），**未纳入本次设计**，Game 改造时一并收敛；
- `CMakeLists.txt:293` 的 `add_executable(DX12_Game)` 目前是**无条件**目标。既然延期，构建系统侧的门控（`EXCLUDE_FROM_ALL` / option）**暂不需要做**——但需知晓：只要它被构建，其消费端会因 key 格式变化而运行时静默失效（非编译错误）。

---

## 八、运行时 id 发号器（RuntimeIdGenerator）：会话 id 与构建票号解耦

> 2026-12-04 定案。本节记录一个**被否决的方案**与替代方案，避免后续再次把两者绑死。

### 8.1 被否决的方案：`sessionId == buildTicket`

曾提议让编辑器会话 id（`EditorSession::id`）直接等于生成器构建票号（payload 低 32 位），
好处是 `ownerDocumentId` 那类手工透传字段可一次性退场。**否决**，三条理由：

| # | 理由 |
|:-:|:--|
| 1 | **语义绑死**：等价会强迫"一次构建 = 一个会话"。而中间结果、子任务、临时资源都需要票号，却不该变成会话 |
| 2 | **中间结果无家可归**：一次构建可能产出多个中间产物（打包 / 烘焙 / 预览缓存），只能挤在会话上 |
| 3 | **多窗口脆弱**：现有两个 id 生成器都是**管理器成员**，多窗口各从 1 开始必然相撞（见 8.3） |

### 8.2 替代方案：中性票号发号器

```
Engine/Core/RuntimeIdGenerator.h
    class RuntimeIdGenerator {
        static uint32_t Next();     // 0 保留为"无效"，不发出
        static uint64_t Next64();
    };
```

四条设计约束：

1. **不承载语义**：刻意**不叫** `TaskId` / `GeneratorTaskId` —— 一旦叫"生成器任务号"，就会有人把它当生成器的专属物；
2. **进程级而非成员**：`static atomic`，各窗口 / 各管理器共用一个号段，**多窗口天然安全**；
3. **同源不同义**：`sessionId` 与 `sceneId` 都从它取号，但**是两个不同的号**，仍不等价；
4. **不预设使用方**：谁需要谁取，不预留语义字段。

### 8.3 现有三个发号器（都应收敛到它）

| 发号器 | 位置 | 生命周期 | 问题 |
|:--|:--|:--|:--|
| `m_nextSceneId` | `Editor/EditorLib/Scene/EditorSceneManager.h:361` | 管理器成员 | 每实例各从 1 开始 → 多窗口相撞 |
| `m_nextId` | `Editor/EditorLib/Core/EditorDocumentManager.h:141` | 管理器成员 | 同上 |
| `s_sceneId` | `Engine/Scene/SceneConstructor.cpp:1288` | 函数级 static | 已是进程级，但只此一家在用 |

### 8.4 使用方与接入顺序

| 使用方 | 接入时机 | 说明 |
|:--|:--|:--|
| 生成器票号（payload 低 32 位） | 本文 §五 Step 1 | 替代 `s_sceneId` |
| `EditorSession::id` | 编辑器会话迁移（见 `../../editor/documents/EditorDocumentModel.md` §七） | 替代 `m_nextId` |
| `EditorSession::sceneId` | 同上 | 替代 `m_nextSceneId`，**独立取号** |
| 中间结果 / 异步请求关联 | 用到时 | 不预留字段 |

### 8.5 边界：`SceneSnapshot` 不在本轮范围

`SceneSnapshot`（`EditorSceneManager.h:142-196`）是为**场景切换**设计的 per-Tab 状态载体
（含磁盘缓存 `SaveTo` / `LoadFrom`）。**定案（2026-12-04）**：当前不做场景切换，故本轮**不动**它
—— 不提取、不合并、不改归属、不改磁盘格式。

后果：编辑器侧"统一 session"暂时只覆盖资产文档与文本文档，场景 Tab 仍走既有流程；
等场景切换重新立项时再合并。
