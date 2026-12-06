# 编辑器抽象与视口位置化（规划记录）

> 日期：2026-12-04　状态：**规划已定，实施未开始**
> 关系：本文件是 `../documents/EditorDocumentModel.md` §七（统一 session）之后的一层——会话解决"打开什么"，
> 本文件解决"由谁呈现、呈现在哪"。
> 已落地的前置：`C1` 构建身份参数化、`C2` 第二构建器、`C3` 两段式 handler、`C4` 资产预览构建器（见 §八）。

---

## 一、问题：三个概念被揉在一起

| 现象 | 证据 | 后果 |
|:--|:--|:--|
| `EditorSceneManager` 既是 World 外壳、又是编辑器 | 持 Tab / 快照 / 选择 / 导出 / 构造编排（2228 行） | 它"看着像 World"，其实 90% 是编辑器职责 |
| 角色会话的实体由**场景管理器**构造 | `EditorSceneManager::OnSceneConstructReady` 的 `ownerDocumentId != 0` 分支（`:1103-1129`） | 打开角色文件时，装配发生在"场景编辑器"里 —— 概念偏离 |
| 构造系统是全局单例 | `RegisterSceneConstructSystem()` 注册 `EditorSceneConstructSystem` | 它被迫用 `ownerDocumentId` 猜"这次结果该给谁" |
| 会话宿主在做编辑器的事 | 默认方向光、打场景标签、`RefreshActiveSceneTag()`（`EditorDocumentManager`） | 灯与标签属"某个编辑器的 World 策略" |
| 容器自己 switch 类型 | `OutlinerPanel:179/:212/:226`、`EditorLayout:434/:447` | 应是"编辑器注入内容"，现在是"容器猜当前是什么" |
| `EditorViewport` 不是容器 | 持 `WindowFrameResources` / G-buffer 6 槽 / LDR 靶 / `SkyRenderer` / resize 防抖 | 它是**离屏渲染管线宿主**，与"位置"无关 |

**核心判断（用户定案）**：编辑器首先是**编辑器**；不同编辑器向固定的几个位置注入不同内容。
`EditorSceneManager` 就是编辑器，不是 World —— 名字与组织都应随之修正。

---

## 二、已定案与已否决

| # | 结论 | 来源 |
|:-:|:--|:--|
| 1 | **`SceneManager` 是引擎 CORE，不动**。它是运行时中枢（持 World、实体生命周期） | 用户 2026-12-04 明确 |
| 2 | **`SceneEditor` = `EditorSceneManager` 的新名字**，并组织成**层 / 文件夹** | 同上 |
| 3 | `SceneEditor` 文件夹内包含：场景编辑器本体 + **场景特化的大纲** + **场景特化的右侧容器** | 同上 |
| 4 | **视口是"位置"**，按内容介质抽象：3D 视口 / 文本视口 / 音乐（音频）视口 | 同上 |
| 5 | **不同编辑器可以复用同一个视口**（`SceneEditor` 与 `CharacterEditor` 共用 3D 视口） | 同上 |
| 6 | **`Scene3DViewport` 用单例** | 用户 2026-12-04 定案 |
| 7 | **`SceneEditor` 先搬后改**：先整体搬进 `Editors/SceneEditor/`，改名与改造另起一步 | 同上 |
| 8 | 组件可编辑性由**编辑器**声明（场景编辑器不一定能编辑角色的动画组件） | 用户 2026-12-04 定案 |
| 9 | 大纲的**虚拟列表**必须抽出来，才能支撑不同编辑器 | 同上 |
| ~~X~~ | ~~把 `SceneManager` 拆成 `SceneRuntime` + `SceneEditor`~~ | **已否决**（用户：`SceneManager` 是 CORE，不动） |

---

## 三、目标分层

```
Engine CORE
  ECS::World                    纯容器（Registry + 组件存储）
  Scene::SceneManager           运行时中枢（持 World、实体生命周期）—— **不动**

Editor/EditorLib/
  UI/                           ← 新增：可复用控件，不属于任何编辑器
      VirtualList               OutlinerPanel:286/326-330 的 ImGuiListClipper 段
      PropertyGrid              右侧容器的排版/折叠/搜索骨架
      TreeView                  实体树与骨骼树共用的层级渲染

  Viewports/                    ← 视口 = 位置，按内容介质分
      ViewportHost              ImGui 子窗口 / 尺寸 / 焦点 / resize 通知
      Scene3DViewport           **单例**；现在 EditorViewport 的全部渲染能力搬到这里
      TextViewport              只读文本 + 滚动
      AudioViewport             音乐 / 音频（占位）

  Editors/                      ← 编辑器 = 每个文件一种，组织成文件夹
      SceneEditor/              由 EditorSceneManager 演化
          SceneEditor.{h,cpp}           编辑器本体（Tab / 快照 / 构造编排 / 选择）
          SceneOutline.{h,cpp}          场景特化大纲（实体树）
          SceneProperties.{h,cpp}       场景特化右侧容器（ECS 组件卡 + 可编辑集）
      CharacterEditor/
          CharacterEditor.{h,cpp}
          SkeletonOutline.{h,cpp}       骨骼层级
          CharacterProperties.{h,cpp}   资产卡（剪辑 / 播放 / 材质槽）
      TextEditor/ · AssetPreviewEditor/

  Panels/                       全局容器：Console、AssetBrowser（**不属于任何编辑器**）
```

**"特化的大纲"与"抽出的虚拟列表"不矛盾**：`SceneOutline` 是"填什么"（数据模型 + 交互），
`UI::VirtualList` 是"怎么画"（滚动、行裁剪、行高）。前者在编辑器文件夹里，后者在 UI 基础层被复用。

---

## 四、视口位置化

### 4.1 方向：视口接收内容，编辑器不创建视口

```cpp
// Viewports/：与编辑器无关
class IViewport {
    virtual void SetContent(const ViewContent&) = 0;  // 3D: World*；Text: buffer；Audio: source
    virtual void Draw(const ImVec2& size) = 0;
};
```

`SceneEditor` 与 `CharacterEditor` 共用同一个 `Scene3DViewport` 单例，只是 `SetContent` 的 World 不同。

> 修订记录：本设计早期版本写成 `IEditor::CreateViewportContent()`（视口归编辑器所有），
> 与"不同编辑器可复用同一视口"冲突，**已改**为视口侧接收内容。

### 4.2 单例的代价与配套要求

`Scene3DViewport` 单例意味着**视口状态（相机）不再随编辑器**，因此：

- 相机状态必须存在 **session 快照**里，切换会话时 `SetContent(World, 相机状态)`；
- RT 只有一份 → 无论几个会话，显存占用恒定（这是单例的主要收益）；
- resize 只有一处（`ViewportHost` 通知单例）。

### 4.3 顺带修掉的两个现存问题

| 问题 | 现状 | 视口化之后 |
|:--|:--|:--|
| 文本视图画两处 | `EditorLayout.cpp:434-445` 与 `OutlinerPanel.cpp:226-239` 各画一份 | 只有 `TextViewport` 一处 |
| 文本会话时 3D pass 仍空跑 | 管线开关只看 `hasContent` | "挂的是 3D 视口"才是录 3D pass 的判据 |

### 4.4 已定案的边界

视口按**内容介质**分（3D / 文本 / 音频），**不按资产类型**分。
资产预览（网格 / 材质 / 纹理）复用 **3D 视口**，不再单独设"预览视口"
（C4 之后预览已是"实体进主视口"，差异只剩相机/灯光/环境，由编辑器提供）。

---

## 五、`EditorSceneManager → Editors/SceneEditor/` 拆分映射

现文件 2228 行，按下表逐项落位（**先搬后改**：第一步只搬，不改行为）：

| 现职责 | 去向 | 备注 |
|:--|:--|:--|
| Tab 生命周期（`SwitchScene` / `CloseTab` / `ProcessPendingTabSwitch` / `m_openTabs`） | `SceneEditor` | 编辑器本体 |
| per-session 状态（`SceneSnapshot` `:142-196` + `SaveTo/LoadFrom` + `ApplyTabState` + 相机恢复） | `SceneEditor` | 单例视口后相机必须走这里 |
| 构造系统注册 + `OnSceneConstructReady` + `ConstructEntity` 调用 | `SceneEditor` | 并**删掉 `ownerDocumentId != 0` 的角色分支**（归位到 `CharacterEditor`） |
| `m_entityDescs` + `GetMutableEntityDesc` / `UpdateEntityDesc` / `ExportToDescription` | 拆出 `SceneSerializer`（同文件夹） | 也可先留在 `SceneEditor` |
| `DrawTabBar` / `DrawSaveConfirmPopup` / `DrawTabBar` 相关 | `SceneEditor` | |
| 大纲内容（现散在全局 `OutlinerPanel`） | `SceneOutline` | 复用 `UI::VirtualList` |
| 右侧容器内容（现在 `EditorLayout` 的 kind 分支里） | `SceneProperties` | 复用 `UI::PropertyGrid` + `IEditor::CanEdit` |
| `m_sceneWorlds` + `EnsureWorldForScene` / `DestroySceneWorld` / `ResetEcsDerivedCaches`（`:1514-1555`，**外部零调用**） | 先原样跟着走 | World 归属定案后再决定接回或删 |
| `GetRegistry()` 转发（`:71`） | `SceneEditor` | 将来多 World 时改为"本编辑器的 World" |

---

## 六、编辑器接口（收敛后的六个方法）

```cpp
class IEditor {
    virtual ECS::World* World() = 0;                              // 3D 视口用
    virtual void FillOutline(OutlineModel&) = 0;                  // 左区
    virtual void FillProperties(ComponentList&) = 0;              // 右区（含 CanEdit 过滤）
    virtual bool CanEdit(ComponentTypeId) const = 0;              // 可编辑性由编辑器声明
    virtual ViewportKind Viewport() const = 0;                    // 3D / Text / Audio（不创建视口）
    virtual void OnConstructComplete(uint32_t genType, uint32_t taskId) = 0;  // 完成事件落点
};
```

**下区（控制台）与资产浏览器不进接口**，它们是全局容器。

### 6.1 `CanEdit` 而非注册表掩码

`ComponentEditorRegistry` 现在是**全局扁平**的 9 项注册
（Camera / Light / Mesh / Name / Collider / RigidBody / RenderSlot / Skinned / Transform），
没有"哪个编辑器可编辑"的概念——所以选中角色实体时场景编辑器照样弹出 Skinned 卡。

| 方案 | 形态 | 评价 |
|:--|:--|:--|
| A | 注册项带 `editorMask` 位掩码 | 快，但把"谁能编辑"耦合进注册表；新增编辑器要改注册表 |
| **B（定案）** | 注册表只管"怎么画"；`IEditor::CanEdit()` 回答"能不能画" | 语义归位；天然支持"同一组件在不同编辑器里可编辑字段不同" |

---

## 七、分步落地（每步可独立验证）

| 步 | 内容 | 风险 | 验证口径 |
|:-:|:--|:-:|:--|
| **V1** | `ViewportHost` + `IViewport` + `Scene3DViewport`（单例）：把 `EditorViewport` 的渲染能力整体搬进 `Scene3DViewport`，`EditorViewport` 退化为 `ViewportHost` | 中 | 单 Tab 场景渲染与现在**逐像素一致**；resize 正常 |
| **V2** | `TextViewport`：文本内容从 `EditorLayout:434-445` 与 `OutlinerPanel:226-239` 收敛到一处 | 低 | 打开 `.txt` 走文本视口；不再画两份 |
| **O1** | `UI::VirtualList` 抽出；`OutlinerPanel` 只留位置与状态 | 低 | 大纲树行为不变（选中/展开/滚动） |
| **O2** | `UI::PropertyGrid` + `IEditor::CanEdit`；删 `EditorLayout` 的 kind 分支与 `OutlinerPanel` 的 kind 分支 | 中 | 场景编辑器选中角色实体时**不出现** Skinned 卡；角色编辑器里出现 |
| **S1** | **先搬**：`EditorSceneManager` 整体搬进 `Editors/SceneEditor/`，`OutlinerPanel`/`EditorLayout` 的编辑器专属部分搬进 `SceneOutline`/`SceneProperties` | 中 | 全量重建；行为不变 |
| **S2** | **后改**：改名 `SceneEditor`；构造系统下沉为编辑器方法；删 `ownerDocumentId` 分支；接 `CharacterEditor` | 中 | 打开角色文件：实体在**角色编辑器**的 World；场景里丢 `.character` 仍注入当前场景 |
| **W1** | World 归属（每文件一 World） | **高** | 需单独立项，见 §九 |

顺序理由：**V/O 只动"显示层怎么取内容"，与 ECS 归属解耦**；先动 World 会分不清是"显示取错了"还是"数据写错了"。

---

## 八、与已完成工作的衔接

| 已完成 | 与本文件的关系 |
|:--|:--|
| **C1** `LoadScene(genType, ownerSessionId)` + `RuntimeIdGenerator` + 产物带 `genType/taskId` | 让消费端能**按数据定位编辑器/World**，而不是"按当前 Tab"——这是 S2 与 W1 的必要前提 |
| **C2** `CharacterConstructor`（genType=1） | S2 中归位到 `CharacterEditor` |
| **C3** 两段式 handler（`parse` / `build`） | 归位点明确：`parse` 进编辑器，`build` 调构建器 |
| **C4** `AssetPreviewConstructor`（genType=2），资产预览走会话层 | 4.4 的定案：复用 3D 视口，不设独立预览视口 |
| **C5**（未完成）删除旧预览体系 | **与本文件正交**，随时可单独收尾（旧路径运行时已不可达） |

---

## 九、未定与风险

| # | 事项 | 说明 |
|:-:|:--|:--|
| 1 | **每文件一 World（W1）** | 2026-12-03 实现当日即回退（多出默认 Tab / 切不出内容 / 多次切换闪退，见 `../scene/SceneWorldIsolation.md`）。且 `GetRegistry()` 有 **33 处 / 12 文件**假设"只有一个活跃 World"，entity handle 跨 Registry 会重复 → `ResetEcsDerivedCaches` 正是为此存在。**必须作为独立立项，按 P1 先只改"构造写入哪个 World"** |
| 2 | 构造系统下沉的粒度 | 是"每个编辑器一个完成处理器"，还是"一个分发器 + 注册表"（沿用 `GeneratorDispatchAndDataPool.md` 的形态）？倾向前者，因为处理器天然是编辑器的成员 |
| 3 | `SceneSnapshot` 的归属 | 单例视口后相机状态必须在 session 快照里；但 `ApplyTabState` 现在还是"整体套用"，未拆细。S1 搬动时一并确认 |
| 4 | Game 端 | 无限期延期（2026-12-04 定案）。本文件所有改动**不为 Game 保留兼容**；`SceneManager` 保持 CORE 不动即为对 Game 的唯一约束 |
