# 编辑器面板系统设计

> 定义编辑器 Panel 的统一接口、EditorLayout 的缩减后职责、及各面板的实现规范。

---

## 一、背景与目标

### 当前问题
- `EditorLayout` 持有具体面板的值成员（`m_assetBrowser`、`m_assetManager`），知晓过多细节
- 每新增一个面板需要在 `EditorLayout` 中新增 `Draw*()` 方法 + 显隐标志 + 状态转发
- 面板的显隐管理分散在 Layout 和面板之间，职责不清
- Console 等面板的复杂功能（过滤、类型筛选）在 Layout 中难以独立发展

### 目标
- **EditorLayout 缩减**：只做 dock 布局 + 面板注册遍历调用，不持有任何具体面板的成员
- **面板自治**：每个面板通过 `IEditorPanel` 接口表达其窗口名、draw、显隐、生命周期
- **消除转发层**：`Editor` 直接持有各面板，不再通过 Layout 中转
- **规范统一**：所有面板的 `Draw(float deltaTime)` 签名一致，遵守相同的绘制规范

---

## 二、IEditorPanel 接口

```cpp
// Editor/EditorLib/Core/IEditorPanel.h

#pragma once

#include <cstdint>
#include <string>

struct ImGuiID;

/// 编辑器面板的绘制阶段
enum class PanelDrawPhase : uint8_t {
    UI = 0, ///< 标准 ImGui UI 面板（AssetBrowser, Console, Properties 等）
};

/// @brief 编辑器面板基类
///
/// 所有在编辑器 Dock 空间中占有一块区域的面板必须继承此接口。
/// EditorLayout 只通过此接口与面板交互，不关心具体类型。
class IEditorPanel {
public:
    virtual ~IEditorPanel() = default;

    // ── 元信息（注册时使用，必须为常量） ──

    /// 窗口标识名，格式 "窗口标题###ID"
    /// 必须与 ImGui::Begin() 的第一个参数完全一致
    /// 例: "Console###Console"
    virtual const char* GetWindowName() const = 0;

    /// EditorStrings 的语言包 key
    /// 例: "console"
    virtual const char* GetWindowLabelKey() const = 0;

    /// 目标 Dock 节点 ID（由 EditorLayout 的 InitializeDockLayout 定义）
    virtual ImGuiID GetTargetDockId() const = 0;

    /// 绘制阶段（默认 UI）
    virtual PanelDrawPhase GetDrawPhase() const { return PanelDrawPhase::UI; }

    // ── 绘制 ──

    /// 每帧绘制（由 EditorLayout 在对应阶段统一调用）
    /// @param deltaTime 帧间隔时间
    virtual void Draw(float deltaTime) = 0;

    // ── 显隐管理 ──

    /// 面板当前是否可见
    virtual bool IsVisible() const = 0;

    /// 设置面板显隐（Editor 可通过视图菜单等外部途径控制）
    virtual void SetVisible(bool visible) = 0;

    // ── 生命周期（可选覆盖） ──

    /// 初始化（在 EditorLayout::RegisterPanel 之前或之后由 Editor 调用）
    virtual bool Initialize() { return true; }

    /// 清理
    virtual void Shutdown() {}
};
```

---

## 三、EditorLayout 缩减后的设计

```cpp
// Editor/EditorLib/Core/EditorLayout.h

#pragma once

#include "Boot/GameContext.h"
#include "IEditorPanel.h"
#include "ThirdParty/imgui/imgui.h"
#include <memory>
#include <vector>

class EditorLayout {
public:
    explicit EditorLayout(DX12Engine::Boot::GameContext *context);
    ~EditorLayout();

    EditorLayout(const EditorLayout &) = delete;
    EditorLayout &operator=(const EditorLayout &) = delete;

    bool Initialize();
    void Shutdown();

    /// 每帧绘制（由 Editor 在 ImGui::NewFrame 之后调用）
    void Draw(float deltaTime);

    /// 注册编辑器布局（通过 DebugUIManager 面板系统）
    void Register();

    /// 注册面板
    /// @param panel 面板指针（生命周期由调用方管理）
    void RegisterPanel(IEditorPanel *panel);

    /// 注销面板
    void UnregisterPanel(const char *windowName);

    // ── Dockspace ID（供面板 GetTargetDockId 引用） ──
    ImGuiID GetDockspaceId() const { return m_dockspaceId; }

    // ── 视口信息（仍由 Layout 管理，因为涉及 ImGui::Image 的 ImageButton 交互） ──
    void SetViewportSize(uint32_t w, uint32_t h);
    uint32_t GetViewportWidth() const { return m_viewportWidth; }
    uint32_t GetViewportHeight() const { return m_viewportHeight; }
    bool IsViewportHovered() const { return m_viewportHovered; }
    D3D12_GPU_DESCRIPTOR_HANDLE GetViewportSRV() const { return m_viewportSRV; }
    void SetViewportSRV(D3D12_GPU_DESCRIPTOR_HANDLE srv) { m_viewportSRV = srv; }

    /// 获取已注册的面板列表（供 Editor 遍历调用生命周期方法）
    const std::vector<IEditorPanel*> &GetPanels() const { return m_panels; }

private:
    void DrawMenuBar();
    void DrawDockSpace();
    void InitializeDockLayout(ImGuiID dockspaceId);

    DX12Engine::Boot::GameContext *m_context;

    // ── Dockspace ──
    ImGuiID m_dockspaceId = 0;
    bool m_dockLayoutInitialized = false;

    // ── 注册的面板 ──
    std::vector<IEditorPanel*> m_panels;

    // ── 视口 ──
    D3D12_GPU_DESCRIPTOR_HANDLE m_viewportSRV = {};
    uint32_t m_viewportWidth = 0;
    uint32_t m_viewportHeight = 0;
    bool m_viewportHovered = false;

    // ── 布局状态 ──
    bool m_initialized = false;
    bool m_showMenuBar = true;     // 菜单栏由 Layout 管理
    // 注：面板显隐由各面板自行管理，Layout 不再持有 m_showViewport 等标志
};
```

### Layout 的 Dock ID 定义（供各面板引用）

```cpp
// EditorLayout::InitializeDockLayout 中定义的 dock 拆分：

// 水平拆分为三列：左(20%) | 中(58%) | 右(22%)
ImGuiID dockMain = ImGui::DockBuilderSplitNode(dockspaceId, ImGuiDir_Left, 0.20f, &dockLeft, &dockMain);
ImGuiID dockRight = ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Right, 0.22f, nullptr, &dockMain);

// 左列垂直拆分：上(Outliner 60%) 下(Asset Manager 40%)
ImGuiID dockLeftBottom = ImGui::DockBuilderSplitNode(dockLeft, ImGuiDir_Down, 0.40f, nullptr, &dockLeft);

// 中间列垂直拆分：上(Viewport 70%) 下(Console 30%)
ImGuiID dockCenterBottom = ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Down, 0.30f, nullptr, &dockMain);

// 右侧（Properties，不拆分）
```

各面板的 `GetTargetDockId()` 返回对应的 ID 常量。EditorLayout 在 `InitializeDockLayout` 中遍历已注册面板，调用 `DockBuilderDockWindow(name, dockId)`。

---

## 四、ConsolePanel 示例

```cpp
// Editor/EditorLib/Panels/ConsolePanel.h

#pragma once

#include "Core/IEditorPanel.h"
#include "EditorConsoleSink.h"
#include <deque>
#include <memory>
#include <string>

/// @brief 控制台面板
///
/// 管理自己的 spdlog sink，支持日志级别过滤和关键字搜索。
/// 独立于 EditorLayout，自行决定显隐和筛选状态。
class ConsolePanel : public IEditorPanel {
public:
    ConsolePanel() = default;
    ~ConsolePanel() override = default;

    // ── IEditorPanel ──
    const char* GetWindowName() const override { return "Console###Console"; }
    const char* GetWindowLabelKey() const override { return "console"; }
    ImGuiID GetTargetDockId() const override;
    void Draw(float deltaTime) override;

    bool IsVisible() const override { return m_visible; }
    void SetVisible(bool visible) override { m_visible = visible; }

    bool Initialize() override;  // 创建 sink 并注册到 spdlog
    void Shutdown() override;    // 从 spdlog 移除 sink

    // ── 控制台特有接口 ──

    /// 获取日志条目（供 EditorLayout 等外部消费）
    std::vector<DX12Engine::Logger::ConsoleLogEntry> ConsumeEntries();

    /// 清空日志
    void Clear();

    /// 设置最大缓冲条目数
    void SetMaxEntries(size_t max);

private:
    void DrawFilterBar();        // 关键字搜索 + 级别过滤 + 类型过滤
    void DrawLogList();          // 虚拟滚动日志列表

    std::shared_ptr<DX12Engine::Logger::editor_console_sink_mt> m_sink;

    // 筛选状态
    char m_filterBuffer[128] = {};
    int m_minLevel = 0;        // 0=Trace .. 5=Critical
    bool m_showDebug = true;
    bool m_showInfo = true;
    bool m_showWarn = true;
    bool m_showError = true;

    // 显隐
    bool m_visible = true;

    // 缓冲
    std::deque<DX12Engine::Logger::ConsoleLogEntry> m_entries;
    size_t m_maxEntries = 2000;
};
```

```cpp
// ConsolePanel::Draw(float deltaTime) — 实现模板

void ConsolePanel::Draw(float deltaTime) {
    if (!m_visible) return;

    // 先消费最新日志
    auto newEntries = m_sink->ConsumeEntries();
    for (auto &e : newEntries) {
        // 筛选逻辑
        if (!m_showError && e.level >= spdlog::level::err) continue;
        // ...
        m_entries.push_back(std::move(e));
    }
    // 裁剪超限条目
    while (m_entries.size() > m_maxEntries)
        m_entries.pop_front();

    ImGui::Begin(GetWindowName(), &m_visible);

    DrawFilterBar();      // 搜索框 + 级别复选框
    ImGui::Separator();
    DrawLogList();        // 带颜色的日志虚拟滚动列表

    ImGui::End();
}
```

---

## 五、Editor 持有关系的变化

### 改造前（当前）
```
Editor
  ├── unique_ptr<EditorLayout>
  │     ├── EditorFileManager  m_assetBrowser    // Layout 持有
  │     ├── EditorAssetManager m_assetManager    // Layout 持有
  │     └── shared_ptr<console_sink>             // Layout 持有
  ├── PreviewManager          (值)               // Editor 持有
  ├── PreviewPBRRenderer      (值)               // Editor 持有
  ├── ThumbnailArray          (值)               // Editor 持有
  └── ...
```

### 改造后
```
Editor
  ├── unique_ptr<EditorLayout>                  // 只做布局分派
  ├── AssetBrowserPanel       m_assetBrowser    // 面板由 Editor 直接持有
  ├── ConsolePanel            m_consolePanel    // 面板由 Editor 直接持有
  ├── PreviewManager          (值)
  ├── PreviewPBRRenderer      (值)
  ├── ThumbnailArray          (值)
  └── ...

  Editor::Initialize() 中：
    m_layout->RegisterPanel(&m_assetBrowser);
    m_layout->RegisterPanel(&m_consolePanel);
    m_assetBrowser.SetPreviewContext(&m_previewManager, ...);  // 直接设置
```

---

## 六、Panel Draw 规范

所有 `IEditorPanel::Draw(float deltaTime)` 的实现必须遵守以下规范：

```
Draw(float deltaTime) 实现模板：
├── if (!m_visible) return;              // 早期返回
├── 消费外部数据（如有）                    // 如 Console 消费 sink 新条目
├── ImGui::Begin(GetWindowName(),        // 窗口名与 GetWindowName() 一致
├──             &m_visible, flags)
│   ├── 工具栏 / 筛选栏（如有）            // ImGui::InputText, Combo 等
│   ├── ImGui::Separator()               // 内容与控件的分隔
│   └── 主体内容                          // 虚拟滚动 / 图标网格 / 树形目录等
└── ImGui::End()
```

约束：
1. **窗口名一致**：`ImGui::Begin` 的第一个参数必须等于 `GetWindowName()` 的返回值，含 `###ID` 后缀
2. **显隐不依赖 Layout**：面板自行维护 `m_visible`，不得依赖 EditorLayout 管理显隐
3. **语言包**：窗口标题应使用 `EditorStrings::Get(GetWindowLabelKey(), "Fallback")`，保证多语言支持
4. **无渲染命令**：Panel 的 Draw 中禁止录制 GPU 命令（渲染命令在 FrameDriver 的渲染回调中进行）
5. **非阻塞**：Draw 中不得执行阻塞操作（文件 I/O、GPU 同步等），此类操作应通过 BackgroundExecutor 异步执行

---

## 七、面板注册与初始化时序

```
Editor::Initialize() 中：
(1) 创建所有面板对象（Editor 的值成员或 unique_ptr）
(2) 初始化面板（panel.Initialize()）
    - ConsolePanel::Initialize() → 创建 sink 并注册到 spdlog
    - ...
(3) EditorLayout::Initialize()
    - 初始化 ImGui Dockspace
    - 遍历已注册面板，调用 DockBuilderDockWindow
(4) 注册面板（m_layout->RegisterPanel(&panel)）
    - (3)(4) 的顺序：先 Initialize Layout（确保 dock 拆分已定义），再注册面板
(5) 注入面板间的依赖（如 m_assetBrowser.SetPreviewContext(...)）
(6) 开始主循环
```

---

## 八、新增面板的 checklist

当新增一个编辑器面板时：

1. **创建类继承 `IEditorPanel`**
   - 实现 `GetWindowName()` / `GetWindowLabelKey()` / `GetTargetDockId()`
   - 实现 `Draw(float)` / `IsVisible()` / `SetVisible()`
2. **在 `Editor::Initialize()` 中**
   - 创建面板对象
   - 调用 `panel.Initialize()`
   - `m_layout->RegisterPanel(&panel)`
   - 注入必要的依赖（context、预览管理器等）
3. **语言包**
   - 在 `editor_strings_zh-CN.json` / `editor_strings_en-US.json` 中添加对应 key
4. **Dock 布局**
   - 如需新的 dock 区域，在 `EditorLayout::InitializeDockLayout()` 中新增拆分子节点
   - 面板的 `GetTargetDockId()` 返回新节点的 ID

---

## 四、组件属性卡（Component Editor）布局规范

所有通过 `ComponentEditorRegistry::Register<T>()` 注册的属性卡编辑方法，须遵守以下布局约定：

### 4.1 Key-on-Left 布局

每条属性以 Key（字段名）在左、Value（控件）在右排列：

```
Field Name        [ 控件内容                   ]
Another Field     [ 控件内容                   ]
```

```cpp
// Key 在左
ImGui::Text(EditorStrings::Get("key", "Fallback"));
// Value 在右侧 120px 处开始
ImGui::SameLine(120);
ImGui::PushItemWidth(160);
ImGui::SliderFloat("##SomeField", &comp->someField, 0.0f, 1.0f, "%.2f");
ImGui::PopItemWidth();
```

### 4.2 规则

| 规则 | 说明 |
|:-----|:------|
| **Key** | 用 `ImGui::Text()` + `EditorStrings::Get(key, fallback)` 显示多语言字段名 |
| **对齐** | `SameLine(120)` 将所有控件对齐到同一列 |
| **控件标签** | 用 `##` 前缀（如 `##Range`），避免显示冗余标签，同时保证 ImGui ID 唯一 |
| **控件宽度** | 用 `PushItemWidth(160) / PopItemWidth()` 包裹每个控件，保持对齐 |
| **颜色取色器** | 用 `ColorEdit4` 而非 `ColorEdit3`，A 通道作为强度，flags 不传互斥的 `DisplayMask_` 值 |
| **强度** | 集成在颜色 A 通道中，不设独立强度滑条 |
| **范例** | `LightEditor.cpp`、`CameraEditor.cpp`、`TransformEditor.cpp` |

### 4.3 语言包

新增属性卡时同步更新 `editor_strings_*.json`，添加对应 key 和所有语言的翻译。参见 `.atomcode.md` 规则 18。

---

## 九、规划中的面板：环境（Environment）

> 2026-12-02 记录：**规划中、未实施**。目的是给"场景环境数据"一个统一的编辑入口，
> 而不是散落在属性卡/全局配置里。

| 项 | 规划内容 |
|:--|:--|
| **职责** | 编辑 `sceneEnvironment`（环境地图级数据）：`ambient`（环境光颜色/强度）、`skybox`（texture / geometry / color / **intensity**）、以及**HDR 参数**（`enabled / exposure / ev / tonemap / saturation / contrast / autoExposure / autoKey …`，见 `HdrPipeline.md` §11） |
| **数据归属** | 这些参数属于**场景/环境**，不属渲染器全局配置；面板只是它们的编辑界面（四端一致性：环境 Desc + 序列化 + 加载 + 面板写回） |
| **Dock 位置** | 规划放在**右侧**（与 Outliner 同域，`DockId::Right`），或作为视口侧栏的 Tab；具体见 `EditorLayout::InitializeDockLayout()` |
| **与属性卡的分工** | 属性卡（`ComponentEditorSystem.md`）编辑**实体组件**（Light/Camera/Transform）；环境面板编辑**场景级环境**（不属于任何实体的数据） |
| **实时预览** | 改 `skybox.intensity` / `exposure` 应即时生效（配置已在每帧读取，无需重启）；`enabled` 类开关若涉及 PSO/RT 重建，需标注"重启生效" |
| **实现 checklist** | 按本文 §八：继承 `IEditorPanel` → `Editor::Initialize` 里 `RegisterPanel` → 标题用 `EditorStrings::Get("panel.environment", "Environment")` → Dock ID 已定义 → 语言包四语言齐全（规则 18/21） |

**前置依赖**：先把 HDR 参数从 `renderer.json` 迁到 `sceneEnvironment`（`HdrPipeline.md` §11），
否则面板会出现"编辑了环境、实际生效的却是全局配置"的错位。
---

## 十、已实施面板：渲染设置（RenderSettings，2026-12-02）

> 目的：把此前只能手改 `renderer.json` 的渲染参数搬到编辑器，**改完即时生效**（不需重启）。

| 项 | 内容 |
|:--|:--|
| 文件 | `Editor/EditorLib/Panels/RenderSettingsPanel.h/.cpp` |
| Dock | `DockWindowId::RenderSettings` → `DockZone::Right`（默认收起，避免挤占属性面板） |
| 分区 | ①曝光与色调映射（HDR 已锁死，只暴露参数） ②自动曝光 ③Bloom ④TAA（恒开启） ⑤SSR |
| 控件设计（2026-12-02） | 所有**数值项统一用 `SliderFloat` + 显式上下限 + `AlwaysClamp`**：既方便拖拽，也从控件层面挡住越界/非法值（键盘输入超界会被夹回） |
| 不在此面板 | **相机裁剪面（near/far）不放这里**：相机在语义上是游戏实体，其 ECS 属性卡（`Properties/Editors/CameraEditor.cpp`，已是带上下限的滑块）才是正确入口——渲染面板只管"全局渲染参数"，不干预场景编辑器相机 |
| 生效方式 | 面板 `Draw()` 末尾调用 `SyncManagers()`：每帧把 DeviceContext 的当前值推给 `AutoExposureManager` / `BloomManager` / `TaaManager` 的 `Params`，SSR 锥抖动推给 `SsrManager::SetConeScale` |
| 参数归属 | **开关类**（AE/Bloom enabled）由 `DeviceContext` 持有、被渲染系统每帧读取；**数值类**经管理器 `Params` 热更新；`renderer.json` 仍是启动初值（改文件需重启，改面板即时） |
| 硬编码项 | SSR 厚度（`SSR.hlsl` 的 `kMinThickness`/`kRelThickness`）与 `ssrMipScale` 是编译期常量，面板只做说明不提供控件 |
| 语言 key | `render_settings` + `rs_*`（`editor_strings_zh-CN.json` / `editor_strings_en-US.json`，各 34 条；仓库现有语言即这两种） |
| 规则遵循 | 控件 ID 全部硬编码 `##xxx`（规则 22）；显示文本走 `EditorStrings::Get`（规则 18）；继承 `IEditorPanel`、由 `EditorLayout` 按 `DockZone` 泛化 Dock（规则 21） |

**调参顺序建议**：先用「曝光/EV」把画面定到目标亮度 → 需要自适应再开自动曝光并调 `key` / 死区 / 步进 → Bloom 阈值与天空强度配合 → 最后动 TAA 的 blend/sharpen（二者此消彼长）。
