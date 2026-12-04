# BugFix：多视口阴影闪烁 / 错乱（2026-12-02 ~ 12-03）

> 范围：现象、走过的弯路、根本原因、解决方法与验证。方法论与清理记录不在此文。

## 一、现象

1. **City**：阴影**逐帧不同**（相机静止也变），相机移动后更混乱；主视口画面正常。
2. **shadow_test**：阴影图内容**随相机变化**（阴影本应与相机无关）。
3. **直绘 vs 间接 A/B**：`DrawInstanced` 直绘始终正常；`ExecuteIndirect` 消费剔除产物则出错 → 错误只在"间接独有链路"。
4. 次级症状（修掉主因后暴露）：阴影尺寸错误、出现本不该投射阴影的物体、帧率异常升高。
5. 改造期事故：**整份帧资源配置加载失败 → 所有 Allocate 返回 0 → 剔除命令整体不发出**（症状伪装成"剔除层未适配"）。

## 二、走过的弯路（每条都标了证伪方式）

| # | 方向 | 做了什么 | 证伪 |
|:--|:--|:--|:--|
| 1 | 多视口共享资源/地址竞争 | 核对视锥数组填充、`viewFrustums` 单槽、`CullParams` 单份、HZB 共用 | 是**真实缺陷**（见根因 1/2 与 GBV），但修完**仍闪**，不是本次主因 |
| 2 | **ring buffer 地址每帧漂移** | `fixedSlots=3` 固定槽特化（RingBuffer/FrameResourceManager/配置） | 固定地址后实测"**并没有变化**" → 非必需改造 |
| 3 | 每视口 scratch 共享 | 方案 A：组计数/可见列表/可见计数按视口切片 + 分片清零/回读 | 非根因（作为"显式契约"改进保留，成本低） |
| 4 | 光源视口剔除**数据**不可用 | 镜像二分：主视口改用 `_V1` 数据 + CPU 独立复算 | CPU 复算 ≈ GPU 回读 → **数据可用** |
| 5 | 阴影图**生成**侧（矩阵/PSO/深度约定） | 直绘路径 + 理论深度值对照（`Tools/ShadowMath.js`） | 直绘正常、理论值吻合 → **生成侧无问题** |
| 6 | 消费链静态审计 | 对照阴影与 Opaque 的签名/根参数/输入布局 | 结论正确但**判据不足**：只验证了"绑定地址正确"，未验证"着色器是否真的读该寄存器" |
| 7 | 配置解析 | 给 `RingBufferConfig` 新增字段 | 直接塞进 `NLOHMANN_DEFINE_TYPE_INTRUSIVE` → 必填键 → 旧配置解析抛异常 → 整份配置为空（见根因 5） |

**弯路内因**：先改了多视口资源模型，之后所有异常都默认归因"刚改的东西"；且把"地址对/资源独立/GBV 归零"当成"通路正确"，从未反查着色器侧是否真的接收该通道。

## 三、根本原因

### 3.1 视锥数组"紧凑填充 + unordered_map 未定义顺序"（阴影随相机变化）

`SpatialHashGrid::GetViewFrustumData` 按 `m_frustums` 的**遍历顺序** `push_back` 到数组，
而容器是 `unordered_map`（无序）→ **数组索引与视口 key 不再一一对应**：
某些帧阴影视口（key=1）拿到的是相机视锥，主视口拿到光源视锥 →
阴影内容跟随相机、逐帧变化。主视口因"光源正交盒更保守"而看不出异常（只是多画）。

### 3.2 光源视锥被"瞬时无效"注销（阴影跳变/不写）

`lightValid == false` 时执行 `ClearFrustum(1)` + `UnregisterView(1)`：
①粗筛（`QueryAllFrustums` 并集）丢失光源视锥 → 候选集变小；
②`WasFrameWritten(1)=false` → 该帧阴影 pass 不绘制 → 内容跳变/明暗交替。

### 3.3 ★着色器静默错误：`gStartInstance` 没有落到 b5（真主因）

`Shaders/Shadow.hlsl` 原写法是**裸全局**：

```hlsl
uint gStartInstance : register(b5);
```

fxc **忽略该 `register`**，把它编进隐式 `$Globals`（绑定 **b0**）。反汇编证据（修复前）：

```
// cbuffer $Globals { uint gShadowLightIndex[unused]; uint gStartInstance; }
// cbuffer cbDirShadow
dcl_constantbuffer CB0[...]   ← $Globals = b0
dcl_constantbuffer CB1[...]   ← cbDirShadow = b1
                              ← **没有 CB5**
```

而阴影命令签名的 `D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT` 指向 **根参数 6 = `InitAsConstants(1, 5, …)` = b5** →
写进去的 `startInst` **无人读取**；`gStartInstance` 实际读 b0 偏移 4（`BeginOffscreen` 把 b0 绑成了 light CB）→
`gInstanceData[垃圾 + instanceID]` 越界/错位 → **每批画到错误实例**。

- 为什么只有间接错：`DirShadowVS_Indirect` 读 `gStartInstance`；直绘 `DirShadowVS` 用 `SV_InstanceID` + 每对象地址，**不读它**。
- 为什么主视口正常：`color.hlsl` 用的是显式 `cbuffer cbInstanceStart : register(b4)` → 正确生成 `CB4`。

### 3.4 per-view 模式误清"共享命令模板段地址"（材质/矩阵错乱，移动后明显）

`CullingLayer::Upload` 的"消费即清零"在逐视口分支里把**三项**一起清了：

```cpp
if (perViewResMode) {
    m_pendingDrawCmdsAddr    = 0;   // ← 错：这是【共享】的 CPU 命令模板 ring 段地址
    m_pendingDrawCmdsUAVAddr = 0;   // 每视口（应清）
    m_pendingCompactAddr     = 0;   // 每视口（应清）
}
```

`m_pendingDrawCmdsAddr` 由 builder **每帧只注入一次**（共享给所有视口）→ view0 消费后清零 →
**view1 的 Upload 拿到 0 → 回退到 ring 资源基址（不是本帧段）** → 从**旧段**拷贝命令模板；
空批次保留旧 `instanceCount` → 幽灵绘制（错实例范围、错材质、错矩阵）。
ring 推进（相机移动/内容增长）后才明显 → 对应"静止初期正常、一动就乱"。

### 3.5 配置解析"必填键"（改造期事故）

给 `RingBufferConfig` 新增 `fixedSlots` 时直接加入 `NLOHMANN_DEFINE_TYPE_INTRUSIVE`：
该宏用 `j.at(key)`，**新字段成为必填键** → 旧配置条目缺键抛异常 → 整份配置为空 →
所有 `Allocate` 返回 0 → 剔除因资源缺失整体跳过。

## 四、解决方法

### 4.1 视锥索引（对应 3.1）

- `GetViewFrustumData` 改为**按 key 固定占位**（`index == key`），空槽写**禁用占位**：
  `viewBit = 0`、`hzbIndex = 0xFFFFFFFF`、`hzbMipCount = 0`；
- 阶段一 CS 增加守卫：`if (selfView.viewBit == 0u) return;`
- 视口位掩码在 `SetFrustum` 统一分配（`f.viewBit = 1u << key`），且 `key >= 1` 强制 `hzbIndex = 0xFFFFFFFF`。

### 4.2 光源视锥沿用（对应 3.2）

- 新增 `s_hasLastLight`：光源矩阵**瞬时无效**时沿用上一帧已注册的视锥，**不** `ClearFrustum` / `UnregisterView`。

### 4.3 寄存器落地（对应 3.3，真主因）

```hlsl
// 必须写成显式 cbuffer，裸全局会被编进 $Globals(b0)、register 被忽略
cbuffer cbShadowLightIndexBuf : register(b2) { uint gShadowLightIndex; };
cbuffer cbShadowInstanceStartBuf : register(b5) { uint gStartInstance; };
```

验证（复编后反汇编）：

```
dcl_constantbuffer CB0[...]        ← cbDirShadow(b1)
dcl_constantbuffer CB1[5:5][1]     ← **b5，1 dword** ✅
iadd r0.x, v1.x, CB1[5][0].x       ← instanceID + gStartInstance
```

### 4.4 模板段地址不被误清（对应 3.4）

```cpp
if (perViewResMode) {
    m_pendingDrawCmdsUAVAddr = 0;
    m_pendingCompactAddr     = 0;
    // m_pendingDrawCmdsAddr 保留给同帧后续视口（builder 每帧重新注入）
}
```

并加一次性错误守卫（不再静默回退基址）：

```
[CullingLayer] DrawCommands 模板段地址未注入（view=N）→ 回退到资源基址，本帧命令模板可能来自旧段（幽灵绘制）
```

### 4.5 配置解析容错（对应 3.5）

- `RingBufferConfig` 移除 `NLOHMANN_DEFINE_TYPE_INTRUSIVE`，改为手写 `from_json`：
  `j.value("key", 默认值)`，**`fixedSlots` 缺失 = 0**（= ring 原行为）；配套 `to_json`；
- 声明放在结构体之后、**定义放在枚举 `adl_serializer` 之后**（`get_to` 需要适配器在定义点可见）。

### 4.6 顺带硬化

- `InstanceData` 精确断言：`sizeof == 160`，`World@0 / WorldInvTranspose@64 / MaterialIndex@128 / BillboardParams@144`；
- 规则：**新增配置字段禁止直接进 `NLOHMANN_DEFINE_TYPE_INTRUSIVE`**（写入 `.atomcode.md` 规则 31）；
- 规则：**root constant 必须用显式 `cbuffer : register(bN)`**（规则 32）。

## 五、验证基线（回归用）

1. **fxc 反汇编**：`DirShadowVS_Indirect` 的 asm 中必须存在 `CB5`，且 `gStartInstance` 由 `CB1[5][0]` 提供；
2. **启动日志**：出现"已加载 N 个 ring buffer 条目"，无"配置中没有该条目"；
3. **运行时日志**：不出现"`DrawCommands` 模板段地址未注入"；`readback: view=0` / `view=1` 各一条；
4. **GBV**：`#938` 为 0，`#935 / #939` 不回归；
5. **画面**：相机静止与移动时阴影都不再逐帧变化；间接绘制与直绘结果一致；材质/矩阵错乱消失；
6. **取证方法**（可选）：同一 EID 导两帧 `ShadowMap_Depth` DDS，用 `Tools/ShadowDiff.js` 逐字节比对（相邻帧应完全一致）。

## 六、排查方法（本次真正用上的手段）

### 6.1 二分法（最有效，四个维度）

| # | 二分维度 | 做法 | 一次判定的结论 |
|:--|:--|:--|:--|
| 1 | **生成侧 vs 消费侧** | `kShadowUseDirectDraw`：直绘 `DrawInstanced` vs `ExecuteIndirect` | 直绘正常 → 矩阵/PSO/深度约定**无问题**，问题只在间接消费链 |
| 2 | **数据 vs 消费** | 镜像实验：主视口改用 `_V1` 的剔除产物；再叠加 CPU 独立复算 | 主视口也乱 → 数据可疑；但 CPU 复算 ≈ GPU 回读 → **数据可用**，回到消费侧 |
| 3 | **时间维度** | 同一 EID 取两帧 `ShadowMap_Depth`（DDS），逐字节比对 | 判定"是否真的逐帧变化"；避免把"加载期内容增长 / 跨 EID 取样"当成闪烁 |
| 4 | **寄存器落地** | `fxc /T vs_5_1 /E DirShadowVS_Indirect /Fc out.asm` 对照根签名/命令签名 | 10 分钟直接命中：`gStartInstance` 无 `CB5` |

### 6.2 已排除的方向（附证伪依据，避免重复走）

| 方面 | 排除依据 |
|:--|:--|
| 光照矩阵 `gDirLightViewProj` | 两帧内容一致，且反解为合法 45° 正交（深度跨度相同） |
| t12 绑定 / 段偏移对齐 | 两帧都绑 `CompactInstanceData_V1`，偏移均为 160 的整数倍 |
| `InstanceData` 结构 / 字段偏移 | HLSL 与 C++ 同源 160B，且有静态断言 |
| 每视口地址一致性 | 生产端（剔除 UAV 描述符）、消费端（`ViewRegistry`）、builder 登记取同帧同址 |
| 剔除筛选（`castsShadow`） | 非主视口按 `castsShadow` 过滤；CPU 独立复算与 GPU 回读一致 |
| 命令签名 / PSO 输入布局 | 与 Opaque 同构（56B；POSITION@0；步长由命令携带） |
| 帧内时序 | 剔除在 `Dispatch`、阴影在 `PrePass`，阴影读的是**本帧** `_V1` |
| 第二写入者 | `BeginOffscreen` 仅一处调用，阴影 DSV 无其它写入者 |
| ring buffer 地址漂移 | 改成固定地址后现象**不变** |
| 光源视口剔除数据 | CPU 复算 ≈ GPU 回读（两次不同实现互相印证） |
| 阴影图生成侧 | 直绘正常 + 理论深度值吻合 |

### 6.3 经验原则

1. 猜想 → **最小可证伪实验**；若结果显示"改了没变化"，立刻回到证伪，而不是加码改造；
2. **"绑定地址正确 / GBV 归零"只是必要条件**，不等于"着色器真的读到了该通道"——必须核对 `dcl_constantbuffer` / `dcl_resource`；
3. **cheapest-first**：先花 10 分钟反汇编与格式核对（日志里的 `rtvFormats`、`dcl_*`），再决定是否动架构；
4. **不对称症状要当主线**："直绘正常、间接异常"已把范围压到"间接独有环节"（`gStartInstance`、命令参数、t12 绑定），不应先怀疑共享资源竞争。
