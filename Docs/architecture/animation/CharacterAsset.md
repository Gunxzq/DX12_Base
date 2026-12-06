# 角色与动画资产格式（`.bone` / `.character` / `.anim`）

> **状态：2026-12-06 重做规范。本文件整体覆盖 2026-12-04 版 `CharacterAsset.md`，旧内容直接丢弃，不做逐节索引。**
> 本文件只定义**资产 JSON 格式**与**装配契约**；引擎实现现状逐条列在 §九「可行性矩阵」，标注 `已有 / 待实现 / 仅格式保留`。
> 动画-角色系统整体重做：**先定格式，再定实现顺序**。格式不因实现缺席而删字段；暂不支持的能力标为"仅格式保留"，实现跟上时无需改格式。

---

## 〇、原则

| # | 原则 | 含义 |
|:--:|:--|:--|
| **P1** | **原子资产 + 共享** | 句柄只指向原子资产（mesh / material / texture / skeleton / clip）。**不引入复合句柄**（`CharacterHandle` 一类），不引入"角色句柄" |
| **P2** | **复合靠组件，不靠结构体** | 运行期没有角色专属结构。角色 = 若干实体 + ECS 组件；断肢/换装 = 实体增删，不经过资产层 |
| **P3** | **数据不含句柄、不含播放状态、不含实例偏移** | 文件只描述"原料"。`loop / playSpeed / timePos`、相机肩位微调、逐实例偏移都不进文件 |
| **P4** | **灵活性优先** | 格式允许可选段与未来扩展；能力用状态标注，而不是删字段 |
| **P5** | **唯一真相** | 每个概念只在一处定义：网格只在 `parts[].geometry`；材质只在槽位；挂点只在 `.bone` 或部件的 `anchors`；剪辑路径只在 `clips` |

### 术语（本文件内含义固定）

| 术语 | 定义 | 资产/运行期 |
|:--|:--|:--|
| **骨架 rig** | `.bone` 资产：骨骼树 + rest pose + **锚点表** | 原子资产，可跨角色共享 |
| **部件 part** | 一份 `.dxmesh` + 自己的材质槽 + 自己的锚点 + 挂接声明 | 配方单位；装配后 = **1 个实体** |
| **子网格 submesh** | 部件内部按材质切出的索引段 | 1 子网格 = 1 材质槽 = 1 次 draw |
| **锚点 anchor / socket** | 有名坐标系：名字 + 父骨骼（或"部件自身"）+ 局部 TRS | 数据，不是几何、不是骨骼 |
| **剪辑 clip** | `.anim` 原子资产 | 原子资产 |
| **动画集 animation set** | 名字 → 剪辑的可共享集合 | **设计储备**，本版不实现（见 §四.3） |

---

## 一、三类资产分工、路径规则、版本

### 1.1 分工

| 资产 | 扩展名 | 承载 | 不承载 |
|:--|:--|:--|:--|
| 骨架 | `.bone` | 骨骼树（名字/层级/局部 TRS）、**锚点表** | 几何、材质、剪辑、角色身份 |
| 角色 | `.character` | 部件表（几何 + 材质槽 + 锚点 + 挂接）、角色级骨架引用、剪辑表 | 位置、实例状态、句柄、绑定姿势以外的骨骼数据 |
| 剪辑 | `.anim` | 单条剪辑的骨骼通道与键帧 | 骨架、角色、播放状态 |

网格（`.dxmesh`）与材质（`.mat`）是更底层的原子资产，本文件只规定**引用方式**。

### 1.2 路径规则（唯一口径）

| 写法 | 含义 |
|:--|:--|
| `"kd-03.dxmesh"` | **相对本文件所在目录** |
| `"/Content/Models/KD-03/kd-03.dxmesh"` | **虚拟绝对路径**（虚拟根 = 项目根） |
| 盘符 / UNC（`D:/...`、`//server/share/...`） | 物理绝对路径 |

- 归一化在**资产管线入口**完成（`Core::Vfs::ResolveToVirtual(p, 本文件目录)`）。
- **编排器与装配层不做任何目录处理**，拿到的就是虚拟绝对路径。
- 内联材质里的 `textures.*` 同规则。

### 1.3 版本断代

| 资产 | 当前版本 | 策略 |
|:--|:--:|:--|
| `.bone` | **2**（v2 起有 `sockets[]`；v1 无锚点，仍可加载） | 版本号不匹配 → 明确报错并给出迁移指引，**禁止静默降级** |
| `.character` | **4**（v2 = `mesh.materials` + 顶层 `materials{}`；v3 = 槽位内嵌材质；两者均不再接受） | 同上，出现旧键即报错 |
| `.anim` | 1（本版不改） | 见 §四 |

---

## 二、`.bone`（骨架，含锚点表）

### 2.1 顶层键

| 键 | 类型 | 必填 | 说明 |
|:--|:--|:--:|:--|
| `version` | integer = 2 | ✅ | 格式版本 |
| `name` | string | — | 骨架名 |
| `boneCount` | integer ≥ 1 | ✅ | 必须等于 `bones` 长度 |
| `bones` | array | ✅ | 骨骼表，深度优先顺序，`index 0` 为根 |
| `sockets` | array | — | **锚点表**（挂点），本版新增；缺省 = 无锚点 |
| `metadata` | object | — | `source` / `sourceFormat`（`hod`/`ani`/`gltf`/`fbx`） |

### 2.2 `bones[]` 字段

| 字段 | 类型 | 必填 | 说明 |
|:--|:--|:--:|:--|
| `index` | integer ≥ 0 | ✅ | 在数组中的索引 |
| `name` | string | ✅ | 骨骼名，须与蒙皮网格的骨骼命名一致 |
| `parent` | integer ≥ -1 | ✅ | 父骨骼索引，`-1` = 根 |
| `position` | number[3] | ✅ | 相对父骨骼的平移 |
| `rotation` | number[4] | ✅ | 相对父骨骼的四元数 `[x,y,z,w]` |
| `scale` | number[3] | — | 缺省 `[1,1,1]` |
| `matrix` | number[4][4] | — | 原始 4×4（行主序），保留转换精度用 |
| `children` | integer[] | — | 子骨骼索引（可由 `parent` 推导） |

### 2.3 `sockets[]` 字段（锚点，L0）

| 字段 | 类型 | 必填 | 说明 |
|:--|:--|:--:|:--|
| `name` | string | ✅ | 锚点名，骨架内唯一。建议前缀区分用途：`grip_*` / `vfx_*` / `ik_*` / `cam_*`（**仅命名约定，非语义**） |
| `bone` | string | — | 父骨骼名。**空 = 挂骨架根部**（供无蒙皮道具/静态件留口） |
| `position` | number[3] | — | 相对父坐标系平移，缺省 `[0,0,0]` |
| `rotation` | number[4] | — | 相对父坐标系四元数 `[x,y,z,w]`，缺省 `[0,0,0,1]` |
| `scale` | number[3] | — | 缺省 `[1,1,1]` |

**锚点不设"用途标记"**：同一锚点可被武器、特效、IK、相机同时使用，用途由消费者决定（标记会迫使美术重复建点）。

### 2.4 完整示例

```json
{
    "version": 2,
    "name": "kd-03",
    "boneCount": 4,
    "bones": [
        { "index": 0, "name": "root",     "parent": -1, "position": [0, 0, 0],   "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] },
        { "index": 1, "name": "spine_01", "parent": 0,  "position": [0, 40, 0],  "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] },
        { "index": 2, "name": "hand_r",   "parent": 1,  "position": [18, 20, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] },
        { "index": 3, "name": "foot_l",   "parent": 0,  "position": [6, 0, 0],   "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] }
    ],
    "sockets": [
        { "name": "grip_r",         "bone": "hand_r",   "position": [1.5, 0.0, 0.0],   "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] },
        { "name": "vfx_thruster_l", "bone": "spine_01", "position": [-12.0, 6.0, 18.0], "rotation": [0.7071, 0, 0, 0.7071] },
        { "name": "cam_shoulder_r", "bone": "spine_01", "position": [14.0, 12.0, -20.0], "rotation": [0, 0, 0, 1] },
        { "name": "ik_foot_l",      "bone": "foot_l",   "position": [0.0, 6.0, 0.0] }
    ],
    "metadata": { "source": "Content/Models/KD-03/kd-03.kid", "sourceFormat": "hod" }
}
```

### 2.5 校验（解析期）

| # | 规则 | 违规处理 |
|:--:|:--|:--|
| 1 | `boneCount == bones.length` | 报错 |
| 2 | `bones[i].index == i`，`-1 ≤ parent < i` | 报错 |
| 3 | 骨骼名唯一 | 报错 |
| 4 | `sockets[].name` 唯一；`sockets[].bone` 为空或存在于骨骼表 | 报错 |
| 5 | 同一骨骼可挂多个锚点 | 合法 |
| 6 | `version` 不在支持范围 | 报错并提示迁移 |

---

## 三、`.character`（角色配方，v4：顶层平表 + 下标）

> 依据规则 #35：**源文件即平表 + 索引**。被结构位置引用的原子资产放顶层数组，`parts[]` 只存整数下标；全部路径集中在顶层表。

### 3.1 顶层键

| 键 | 类型 | 必填 | 说明 |
|:--|:--|:--:|:--|
| `version` | integer = 4 | ✅ | 格式版本（v2/v3 旧写法不再接受，见 §七） |
| `name` | string | — | 角色名；缺省 = 文件名去扩展名。用于根部件实体名 |
| `meshes` | string[] | — | 网格平表（`.dxmesh` 路径），由 `parts[].mesh` 下标引用 |
| `skeletons` | string[] | — | 骨架平表（`.bone` 路径）；角色通常 1 条，仍保留表（见 §3.1a） |
| `materials` | array | — | 材质平表；元素为内联定义或 `{ "path": "*.mat" }`，见 §3.3 |
| `skeleton` | integer ≥ 0 | — | → `skeletons[]` 下标；空 = 非蒙皮角色。全角色共用一份 |
| `parts` | array | ✅ | 部件表，至少 1 项；`parts[0]` 为根部件 |
| `clips` | object | — | 剪辑表：名字 → `.anim` 路径（**名字键是 F2a 例外**，见规则 #35） |
| `defaultClip` | string | — | 默认剪辑名，必须是 `clips` 的键；缺省 = `clips` 首项 |

> 角色**不承载**：位置/旋转/缩放、实体数量、播放状态、句柄。

### 3.1a 顶层表的三条硬约束

| # | 约束 | 理由 |
|:--:|:--|:--|
| 1 | 表由**工具**生成，按**归一化虚拟绝对路径字典序**排序 | 插入/删除不重排已有下标，diff 稳定 |
| 2 | 同一路径在表内**只出现一次** | 去重后才谈得上共享同一句柄 |
| 3 | `parts[].mesh` / `parts[].slots[]` / `skeleton` 的下标必须**在范围内** | 越界硬报错，不做兜底 |

### 3.2 `parts[]` 字段

| 字段 | 类型 | 必填 | 说明 |
|:--|:--|:--:|:--|
| `name` | string | ✅ | 部件名，文件内唯一 |
| `mesh` | integer ≥ 0 | ✅ | → `meshes[]` 下标 |
| `slots` | integer[] | — | → `materials[]` 下标；**数组顺序 = 子网格槽位顺序**（槽位 i ↔ 子网格 i）；见 §3.3 |
| `anchors` | array | — | 部件级锚点（L1），见 §3.4；父坐标系 = 部件自身 |
| `parent` | string | — | 父**部件**名：跟随父部件变换。空 = 无父（根部件必须为空） |
| `socket` | string | — | 挂到骨架的**锚点名或骨骼名**。与 `parent` 互斥 |
| `group` | string | — | 互斥变体组名；同组内最多一个部件激活，见 §3.5 |
| `variant` | integer ≥ 0 | — | 组内序号，缺省 `0` |
| `castsShadow` | boolean | — | 缺省 `true`（装配须显式写入 `MeshComponent`，其缺省是 `false`） |
| `receivesShadow` | boolean | — | 缺省 `true`（同上） |

挂接三选一：**根**（`parent`/`socket` 都空且是 `parts[0]`）、**子部件**（`parent`）、**挂骨骼**（`socket`）。

### 3.3 `materials[]`（顶层平表，两种形态互斥）

| 形态 | 字段 | 说明 |
|:--|:--|:--|
| **内联** | `shader`（必填）、`name`、`params`、`textures`、`extraParams`、`hash` | 与 `.mat` / 场景 `MaterialDesc` 同构，无文件 IO |
| **引用** | `path`（必填，唯一字段） | 指向 `.mat`；多个槽位引用同一下标 → 句柄复用（原子资产共享） |

- `parts[].slots[i]` = `materials[]` 的整数下标；**槽位 i ↔ 子网格 i**。
- 同一元素同时出现 `shader` 与 `path` → **报错**（双重真相）。
- `slots` 长度 < 子网格数 → 告警：缺槽子网格无材质；长度 > 子网格数 → 告警并忽略多余项。
- `textures.*` 存**路径**，不存键。纹理**不单独提表**：只被材质引用，`TextureManager` 加载期按路径去重。

### 3.4 `anchors[]`（部件级锚点，L1）

| 字段 | 类型 | 必填 | 说明 |
|:--|:--|:--:|:--|
| `name` | string | ✅ | 锚点名；与骨架级同名即**覆盖**骨架级（见 §5.2） |
| `position` | number[3] | — | 相对部件自身坐标系，缺省 `[0,0,0]` |
| `rotation` | number[4] | — | 四元数 `[x,y,z,w]`，缺省 `[0,0,0,1]` |
| `scale` | number[3] | — | 缺省 `[1,1,1]` |

部件级锚点**没有 `bone` 字段**：父坐标系恒为"该部件自身"（它已经通过 `socket`/`parent` 定了位置）。

### 3.5 `group` / `variant`（互斥变体）

- 同组内**最多一个**部件处于激活状态，缺省取 `variant: 0`；未声明 `group` 的部件 = 常驻。
- 用途：换装（躯干甲片）、断肢（`arm_l` ↔ `arm_l_stump`）、部件隐藏（组内不给几何即隐藏）。
- 装配契约：**组内切换 = 销毁/隐藏旧部件实体、创建新部件实体**，不经过资产层。
- 校验：同组内 `variant` 唯一；组名与部件名不得冲突。

### 3.6 完整示例

```json
{
    "version": 4,
    "name": "KD-03",

    "meshes": [
        "kd-03.dxmesh",
        "kd-03_armor_t1.dxmesh",
        "kd-03_stump_l.dxmesh",
        "gun.dxmesh"
    ],
    "skeletons": [ "kd-03.bone" ],
    "materials": [
        {
            "name": "body_dark",
            "shader": "PBR/Standard",
            "params": { "baseColor": [0.090196, 0.090196, 0.094118, 1.0], "metallic": 0.0, "roughness": 0.0, "ao": 1.0 },
            "textures": { "baseColor": "Textures/kd-03_body_d.png", "normal": "Textures/kd-03_body_n.png" }
        },
        { "path": "Materials/hull.mat" },
        { "path": "Materials/armor_t1.mat" },
        { "path": "Materials/gun.mat" }
    ],

    "skeleton": 0,
    "parts": [
        {
            "name": "body",
            "mesh": 0,
            "slots": [0, 1],
            "castsShadow": true,
            "receivesShadow": true,
            "anchors": [
                { "name": "cam_shoulder_r", "position": [0.0, 12.0, -20.0] }
            ]
        },
        {
            "name": "armor_t1",
            "group": "torso",
            "variant": 1,
            "mesh": 1,
            "parent": "body",
            "slots": [2]
        },
        {
            "name": "arm_l_cut",
            "group": "arm_l",
            "variant": 1,
            "mesh": 2,
            "parent": "body",
            "slots": [1]
        },
        {
            "name": "gun",
            "mesh": 3,
            "socket": "grip_r",
            "slots": [3],
            "anchors": [
                { "name": "muzzle", "position": [0.0, 0.0, 24.0] },
                { "name": "grip_l", "position": [0.0, -3.0, -6.0] }
            ]
        }
    ],

    "clips": {
        "stand": "/Content/Animations/robo_stand_1.anim",
        "walk":  "/Content/Animations/robo_walk01_2.anim"
    },
    "defaultClip": "stand"
}
```

注意示例中 `arm_l_cut.slots = [1]` 与 `body.slots[1] = 1` **共用同一个材质下标**——这就是平表带来的共享。

### 3.7 校验（解析期，Schema 表达不了的部分）

| # | 规则 | 违规处理 |
|:--:|:--|:--|
| 1 | `version == 4`；出现 v2/v3 旧键（`mesh` 字符串、`geometry`、`materialSlots`、顶层 `materials{}` 名字表、`materialPaths`） | 报错并指向 §七 |
| 2 | `parts.length ≥ 1`；`parts[i].name` 唯一 | 报错 |
| 3 | `parts[0]` 必须无 `parent` 且无 `socket`（根部件） | 报错 |
| 4 | `parts[].mesh` ∈ `meshes[]`；`parts[].slots[i]` ∈ `materials[]`；`skeleton` ∈ `skeletons[]` | 报错（下标越界） |
| 5 | `slots` 长度与子网格数不匹配 | 告警（见 §3.3） |
| 6 | 表内出现重复路径 | 告警（应由工具去重） |
| 7 | 表未按字典序排列 | 告警（工具生成规范，见 §3.1a） |
| 8 | `parent` 指向的部件不存在 / 不更靠前 / 成环；`parent` 与 `socket` 同时出现 | 报错 |
| 9 | `socket` 名在骨架锚点表与骨骼名里都找不到 | 告警（允许直接写骨骼名简写） |
| 10 | `clips` 非空但 `skeleton` 为空 | 报错（动画无骨架不可播放） |
| 11 | `defaultClip` 不是 `clips` 的键 | 告警并回退 `clips` 首项 |
| 12 | 同 `group` 内 `variant` 重复 | 报错 |
| 13 | 锚点名在骨架级与部件级同名 | **合法**，部件级覆盖（见 §5.2） |

---

## 四、`.anim`（剪辑，本版不改格式）

### 4.1 引用契约

| 项 | 约定 |
|:--|:--|
| 权威剪辑名 | **`.character` 的 `clips` 键**（`.anim` 自带的 `name` 仅用于无键时的回退与工具显示） |
| 引用方式 | `clips: { "stand": "路径.anim" }`，一个剪辑可被多份 `.character` 引用 |
| 骨骼对位 | 通道 `bone` 名与骨架 `BoneNames[]` 按名字匹配（一次性建表，与序号无关） |
| 播放状态 | `loop` / `playSpeed` / `timePos` / `playing` **属实例**（`SkinnedComponent`），不进 `.anim`、不进 `.character` |
| 格式 | 见 `Schemas/animation.schema.json`（`version` / `name` / `duration` / `fps` / `loop` / `channels[]` / `metadata`） |

`.anim` 内含 `loop` 字段属历史字段：本版语义为"剪辑的默认循环倾向"，**运行期以组件为准**。

### 4.2 剪辑与角色的职责边界

```
.anim   → "骨骼怎么动"（通道 + 键帧，原子资产，可跨角色共享）
.bone   → "骨骼树长什么样 + 锚点在哪"
.character → "这个角色由哪些部件组成、部件用哪些材质、初始剪辑是哪个"
```

### 4.3 设计储备：动画集资产（Animation Set，本版不实现）

当出现"同骨架多个角色共享整套剪辑"的需求时，引入**独立原子资产**而不是把表塞进骨架或角色：

| 项 | 设想 |
|:--|:--|
| 资产 | `.animset`（名字 → `.anim` 路径 + 可选默认值） |
| 引用 | `.character` 可有 `clipSets: ["sets/humanoid.animset"]`，本地 `clips` 覆盖同名 |
| 为什么不放骨架 | 骨架是 rig（几何绑定的锚点），动画集是内容；同骨架可有多套动画集（人形/机甲/坐骑） |
| 为什么不放角色 | 表不可共享 → 每角色复制一份，改一次要改 N 处（本版 `clips` 留在角色，仅因暂不共享） |

---

## 五、锚点（socket）与四类消费者

### 5.1 四类消费者

| 用途 | 本质 | 运行时表达 | 解析时机 |
|:--|:--|:--|:--|
| **武器 / 配件** | 实体挂到锚点 | `RelationshipComponent{kind=Socket}` + `SocketAttachmentComponent` + `MeshComponent` | 最终姿态后 |
| **特效口（含本体）** | 实体（发射器）挂到锚点 | 同上，实体带特效组件（本版无通用 VFX 系统） | 最终姿态后 |
| **摄像机肩位** | 相机实体挂到锚点 | 同上，实体带 `CameraComponent`（**不给 `CameraComponent` 加锚点字段**） | 最终姿态后 |
| **IK 目标** | **不是"挂"，是"读"** | IK 求解器读取锚点世界变换作为求解输入 | **求解之前** |

### 5.2 三级存储与覆盖规则

| 级别 | 存储 | 典型内容 | 生命周期 |
|:--|:--|:--|:--|
| **L0 骨架级** | `.bone` 的 `sockets[]` | 本体特效口（推进器/喷口）、握点、脚 IK 目标、相机肩位 | 随骨架共享 |
| **L1 部件级** | `parts[].anchors[]` | 武器枪口/握把、某角色特有的挂点 | 随部件 |
| **L2 运行时偏移** | `SocketAttachmentComponent` 的本地偏移（本版新增字段） | 玩家调相机肩位、体型微调 | 逐实例，不写资产 |

**覆盖**：L1 与 L0 同名时，L1 优先（部件级覆盖骨架级）。解析顺序：`L0 表 → 被所属部件的 L1 覆盖 → 叠加 L2 运行时偏移`。

### 5.3 解析时序（两段，必须分开）

```
① 剪辑采样 → 骨骼中期矩阵
② 【IK 段】解析 IK 目标锚点 → 世界变换        ← 求解输入
③ IK 求解（两骨 / FABRIK）
④ 最终骨骼矩阵
⑤ 【姿态后段】解析其余锚点（武器 / 特效口 / 相机肩位）
⑥ 变换系统 / 渲染 / 特效发射
```

| 约束 | 说明 |
|:--|:--|
| IK 目标锚点**不得**挂在自己要影响的骨骼链上 | 否则自反馈（脚 IK 目标挂脚骨 = 死循环） |
| 左手持枪链：`hand_r` → 武器 → 武器 `grip_l` 锚点 → 左手 IK 目标 | 跨资产依赖链，必须按序解析（右手姿态先求出） |
| 同一锚点可被多个消费者同时使用 | 不做互斥，不做"用途锁" |

### 5.4 解析契约与不变量

| # | 不变量 | 检查时机 |
|:--:|:--|:--|
| 1 | 锚点的父骨骼存在于该骨架（或 `bone` 为空 = 骨架根部） | 骨架加载期 |
| 2 | 部件 `socket` 能解析到 L0/L1 锚点，或直接解析到骨骼名（简写，偏移取骨骼原点） | 装配期 |
| 3 | 非蒙皮角色（`skeleton` 为空）不得使用 `socket` 与 IK | 解析期 |
| 4 | 多部件共享骨架时，骨骼姿态与锚点只解析一次（根部件所属骨架），部件不各自解析 | 帧更新 |

---

## 六、装配映射（产物 → ECS）

### 6.1 一个部件 = 一个实体

| 部件类型 | 组件组合 |
|:--|:--|
| 根部件（`parts[0]`） | `TransformComponent` + `NameComponent` + `MeshComponent` + `RenderSlotComponent` +（有骨架时）`SkinnedComponent{skeleton, clip, currentClip}` |
| 子部件（`parent`） | `MeshComponent` + `RenderSlotComponent` + `RelationshipComponent{target=父实体, kind=Parent}` +（有骨架时）`SkinnedComponent{skeleton}` |
| 挂骨骼部件（`socket`） | 同上 + `RelationshipComponent{kind=Socket}` + `SocketAttachmentComponent{socketName, 偏移}` |

**装配顺序约定**：按 `parts[]` 数组顺序装配，`parent` 只能指向**已装配（更靠前）**的部件——`RelationshipComponent.targetId` 存的是 `persistentId`，父实体必须先存在。该约束由解析期强制（§3.7 #8），装配因此**一次成型**，不需要拓扑排序、不需要二次遍历。

### 6.2 字段 → 组件（逐项）

| 来源 | 落点 | 备注 |
|:--|:--|:--|
| `meshes[parts[].mesh]` | `MeshComponent.lodMeshHandle` | 表内路径先加载成原子几何句柄 |
| `materials[parts[].slots[i]]` | `RenderSlotComponent.slots[i].material` + `subMeshRanges[i]` | 下标先解析成 `MaterialHandle`；区间取自 `GetSubMeshInfo`；`shaderType` 由材质路由（规则 24） |
| `parts[].castsShadow` / `receivesShadow` | `MeshComponent.castsShadow` / `.receivesShadow` | **必须显式写**（组件缺省为 `false`，与文件缺省 `true` 相反） |
| `skeletons[skeleton]` | `SkinnedComponent.skeletonHandle` | 全角色一份句柄 |
| `clips` + `defaultClip` + 构建参数 `startClip` | `SkinnedComponent.clip` + `.currentClip` | **只解析选中的那一条**；整张表不进组件（共享时另立动画集资产，见 §4.3） |
| `parts[].parent` / `socket` | `RelationshipComponent` + `SocketAttachmentComponent` | 父子用 `persistentId` 连边 |
| `anchors[]` / `.bone` `sockets[]` | 不入组件（数据在资产里） | 消费者按名解析 |

### 6.3 运行期没有角色专属结构

| 结论 | 说明 |
|:--|:--|
| 不存在"角色复合资产/角色句柄" | `CharacterData` / `CharacterHandle` 属已废止设计，不重建 |
| 断肢 / 换装 / 隐藏 | 实体**增删**或组内 `variant` 切换，不经过资产层 |
| 材质替换 | 换 `RenderSlot.material` 的 `MaterialHandle`（或指向另一 `.mat` 重新绑定） |

### 6.4 多部件与骨骼矩阵（已知代价）

未做 master pose 时，每个带 `SkinnedComponent` 的部件各自持有**一份整套骨架骨骼矩阵**（`boneBufferAddress`），N 个部件 = N 倍计算与显存。设计上的出路（后续实现，不改格式）：

| 方案 | 做法 |
|:--|:--|
| master pose | 只由根部件推进骨骼矩阵，子部件引用同一缓冲地址（`SkinnedComponent` 增"矩阵来源实体"或独立 `MasterPoseComponent`） |
| 装配期合并 | 共骨架且生命周期相同的部件在装配时合并为单网格（属优化，不反向约束格式） |

---

## 七、版本与迁移

### 7.1 `.character` v2 / v3 → v4 键对照

| 旧（v2 / v3） | v4（本规范） | 处理 |
|:--|:--|:--|
| `version: 1/2/3` | `version: 4` | 改号 |
| `mesh`（字符串）/ `parts[].geometry` | `meshes[]` + `parts[].mesh` **下标** | 路径入表，部件存下标 |
| `mesh.materials[]` + 顶层 `materials{}`（名字表） | `materials[]` + `parts[].slots[]` **下标** | 名字匹配改为位置绑定 |
| `parts[].materialSlots[]`（v3 槽位内嵌） | `materials[]` 元素 | 槽位内嵌上提为顶层平表 |
| `materialPaths[]` | 删除 | 已被平表统一 |
| `mesh.castsShadow` / `mesh.receivesShadow` | `parts[].castsShadow` / `receivesShadow` | 沿用 v3（逐部件） |
| `skeleton`（路径） | `skeletons[]` + `skeleton`（下标） | 路径入表 |
| `clips` / `defaultClip` | 不变（名字键，F2a 例外） | 保留 |
| —（新增） | `parts[].parent` / `socket` / `group` / `variant` / `anchors` | 多部件与挂接 |

### 7.2 `.bone` v1 → v2

| 变化 | 处理 |
|:--|:--|
| 新增 `sockets[]` | 可选；v1 文件仍可加载（无锚点） |
| `version` 1 → 2 | 含锚点时必须为 2 |

### 7.3 KD-03 迁移要点

| 内容 | 做法 |
|:--|:--|
| 主体网格（8 个子网格 / 8 个材质） | 1 个 `.dxmesh` 入 `meshes[]`；8 个 `Materials/kd-03_00X.mat` 进 `materials[]`（字典序 = 000..007）；`parts[0].slots = [0,1,2,3,4,5,6,7]` |
| 骨架 | `skeletons: ["kd-03.bone"]` + `skeleton: 0`；锚点延后（`sockets` 省略或空数组占位） |
| 武器 | 新增 `meshes[]` 条目 + `parts[]` 一项 + `"socket": "grip_r"`（需锚点数据，延后） |
| 特效口（本体） | 写进 `.bone` 的 `sockets[]`（无几何），由 AssetTool 后续产出 |
| 断肢（若需要） | 制作阶段把对应件切回独立 `.dxmesh`，配 `group` + `variant`；**不在运行期切网格** |
| `.scene`（KD-03 场景文件） | **本轮不动**（后续处理）——仍为旧的键引用形态 |

---

## 八、可机器检查项

| 层 | 手段 | 覆盖 |
|:--|:--|:--|
| Schema 结构 | `Schemas/character.schema.json`、`Schemas/skeleton.schema.json`（`additionalProperties: false` + `anyOf` 区分材质两种形态） | 键存在性、类型、必填、未知键、下标为整数 |
| 资产内跨字段 | 解析器校验（§2.5 / §3.7） | 下标越界、引用存在性、无环、组内 variant 唯一、槽位与子网格数匹配、表内去重与排序 |
| 跨资产 | 装配期校验（§5.4） | 锚点/骨骼名可解析、非蒙皮角色无 socket |
| 示例一致性 | 文档内 JSON 示例用 `node` 脚本做结构 + 下标校验（本机无 python/jsonschema） | 文档与 Schema 不同步立刻暴露 |

---

## 九、可行性矩阵（实现现状）

> 状态含义：`已有` = 代码已实现；`待实现` = 格式已定、代码未写；`仅格式保留` = 只在格式层留口，无实现计划。

| # | 能力 | 状态 | 依据 |
|:--:|:--|:--|:--|
| 1 | `.bone` 解析（骨骼树 + rest pose） | **已有** | `SkeletonLoader`（只校验 `bones`，无版本检查） |
| 2 | `.bone` `sockets[]` | **待实现** | `SkeletonData` 只有 `BoneHierarchy/BoneOffsets/BoneNames/Animations` |
| 3 | `.character` v4 平表 + 下标 | **已有** | `CharacterLoader.cpp`：v4 解析 + 平表/下标 + 引用内联展开（材质 `.mat` → `MaterialDesc`、骨架 → `SkeletonData`、剪辑 → `AnimationClip`） |
| 4 | 材质槽内联形态 | **已有** | `MaterialDesc` 解析 + `CharacterLoader` 内联分支 |
| 5 | 材质槽 `.mat` 引用 | **已有** | `Async::ParseMaterialFile` |
| 6 | 部件 = 实体（多组件组合） | **已有** | `MeshComponent` / `RenderSlotComponent` / `RelationshipComponent` / `SocketAttachmentComponent` 均在 |
| 7 | 父部件跟随（`parent`） | **已有**（组件层） | `RelationshipKind::Parent`；装配实现随新装配器落地 |
| 8 | 挂骨骼（`socket`）组件 | **已有**（组件层） | `RelationshipKind::Socket` + `SocketAttachmentComponent` |
| 9 | `SocketAttachmentComponent` 本地偏移（L2） | **待实现** | 现只有 `socketName` |
| 10 | 锚点解析器（骨骼矩阵 × TRS，两段式） | **待实现** | 全仓只有 `socketName` 字段，无解析方 |
| 11 | 部件级锚点 `anchors[]` | **待实现** | 同上（与 10 同批） |
| 12 | 互斥变体组 `group`/`variant` 切换 | **待实现** | 需装配/控制器侧支持实体增删（`WorldController::Create/RemoveEntity` 已有） |
| 13 | 骨骼推进（`AnimationAdvancer`） | **待实现** | `boneBufferAddress` 唯一写入方是 `Editor/EditorLib/Core/Systems/EditorAnimationSystem.cpp:99` |
| 14 | 蒙皮绘制 | **待实现** | `SkinnedRenderer.cpp` 在 `instanceBuffer == 0`（实例数据未上传/未回填）时**跳过绘制** |
| 15 | master pose（多部件共享骨骼矩阵） | **待实现** | `SkinnedComponent` 目前每实体一份 `boneBufferAddress` |
| 16 | 引擎内 IK 求解 | **待实现** | 引擎零 IK 代码；离线 FABRIK 在 AssetTool 侧（历史成果） |
| 17 | 通用 VFX 发射器（挂锚点） | **待实现** | 只有 `RainRenderer` / `BillboardRenderer` |
| 18 | 相机挂锚点（肩位） | **待实现** | 机制可用（实体挂 socket），缺锚点解析（#10）；`CameraComponent` 无需改动 |
| 19 | 共享武器资产自带锚点 | **仅格式保留** | `.dxmesh` 无元数据 sidecar（`DxMeshLoader` 只创建 VB/IB） |
| 20 | 布料 / BlendShape / 变形目标 | **未纳入本版格式** | 无对应字段，待需要时单独立项 |

---

## 十、缺口与优先级

| 优先级 | 事项 | 点亮的能力 |
|:--:|:--|:--|
| **P1** | `.bone` `sockets[]` + `SkeletonData::Sockets` + 骨架 Schema | 本体特效口、握点、相机肩位、IK 目标的数据基础 |
| **P1** | `SocketAttachmentComponent` 增本地偏移 | 逐实例微调（相机肩位/体型适配） |
| **P1** | 锚点解析器（两段式接口） | 让 `socketName` 真正可用 |
| **P1** | 蒙皮实例数据上传 + 地址回填 | 让蒙皮真正被绘制（否则 #1~#3 无视觉结果） |
| **P2** | `.character` v3 解析（`parts[]` / `materialSlots[]`） | 部件化落地 |
| **P2** | 部件级 `anchors[]` + 同名覆盖 L0 | 武器枪口/握把、角色特有挂点 |
| **P2** | 装配器（部件 → 实体，含 `parent`/`socket` 连边） | 多部件装配 |
| **P3** | `group`/`variant` 切换接口 | 换装 / 断肢 / 隐藏 |
| **P3** | 引擎内 IK（两骨 + 目标锚点 + pole 锚点） | IK 目标用途 |
| **P3** | 通用 VFX 发射器 | 特效口用途 |
| **P4** | master pose | 多部件性能 |
| **P4** | 共享武器资产自带锚点（sidecar） | 武器跨角色复用 |
| **P4** | 动画集资产（`.animset`） | 同骨架共享剪辑 |

---

## 相关文档

- `Docs/architecture/assets/AssetPathResolution.md` — 路径解析口径（本文件 §1.2 的依据）
- `Docs/architecture/assets/SkeletalMeshAssetPipeline.md` — 骨骼网格管线
- `Docs/architecture/animation/AnimationAsset.md` — `.anim` 格式细节
- `Docs/AssetPipeline.md` — Loader → 编排器 → 产物 → 装配 的三段划分
- `Docs/architecture/scene/WorldDataLayering.md` — 背景归 World（角色使用所在 World 的背景，角色不携带环境）
- `Schemas/character.schema.json` / `Schemas/skeleton.schema.json` / `Schemas/animation.schema.json` — 机器可校验格式


