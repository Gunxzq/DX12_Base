#pragma once

#include "Editors/IEditor.h"
#include "Document/EditorTab.h" // T1：Tab 是视口的概念，数据源 = 会话表的只读投影
#include "ThirdParty/imgui/imgui.h" // ImTextureID / ImVec2（Tab 栏渲染签名）
#include <functional>
#include <vector>

namespace EditorDocs {
struct EditorSession;
}

// ========================================================================
// EditorContentRouter — 会话 → 编辑器的解析入口（2026-12-04）
//
// 为什么用一个模块级解析器，而不是给每个容器注入回调：
//   大纲（OutlinerPanel）与属性卡（EditorLayout）都要问"当前会话由哪个编辑器呈现"，
//   若各自注入一份回调，接线点会随容器数量增长。这里统一成一个入口，由 Editor 在初始化时
//   注册一次；容器只调用 `ResolveEditor(session)`，拿不到就画自己的默认内容。
//
// 注意：解析器里那段 `SessionKind → IEditor*` 的映射是**唯一**按类型分支的地方
//   （原先散在两个容器里共 6 处）。新增文件类型 = 在 Editor 里加一条映射 + 一个 IEditor 实现。
// ========================================================================

namespace EditorUI {

/// 会话 → 编辑器解析器
using EditorResolver = std::function<IEditor *(const EditorDocs::EditorSession *)>;

/// 由 Editor 在初始化时注入一次（传入空则退化为"无编辑器"）
void SetEditorResolver(EditorResolver resolver);

/// 容器调用：取当前会话的编辑器；无会话/未注册返回 nullptr（容器走默认内容）
IEditor *ResolveEditor(const EditorDocs::EditorSession *session);

// ========================================================================
// T1（2026-12-04）：Tab 数据源
//
//   Tab 是**视口**的坐标：三个视口共用同一份数据源（会话表），`GetTabs()` 给出它的只读投影。
//   本阶段（T1）视口只读枚举，零行为变化；创建/关闭仍归会话宿主。
//   T2 把"活跃 Tab"与切换流程上移到视口层，T3 才把切换方向反转成"视口驱动内容"。
// ========================================================================
using TabSource = std::function<std::vector<EditorTab>()>;

/// 由 Editor 在初始化时注入一次（数据源 = 会话表）
void SetTabSource(TabSource source);

/// 视口调用：枚举当前所有 Tab（按 sessionId 稳定排序）；未注册返回空列表
std::vector<EditorTab> GetTabs();

// ========================================================================
// T3（2026-12-04）：**切换发起权归视口层**
//
//   方向反转前：Tab 点击在 `SceneEditor::DrawTabBar` 里被记成 `m_pendingSwitchSession`，
//   再由 `SceneEditor` 自己排队落地 —— 视口只是被动的显示目标。
//   反转后：视口把"要激活哪个会话"交给本路由，由它按 `session.kind` 分发到对应内容
//   （场景 → `SceneEditor::ActivateSceneSession`；其它 → 会话宿主 `Activate`）。
//   于是"切 Tab"这件事由视口发起，`SceneManager` 的换引用只是流程的结果。
// ========================================================================
using SessionActivator = std::function<void(uint64_t sessionId)>;

/// 由 Editor 注入一次（分发器：按会话类型选内容）
void SetSessionActivator(SessionActivator activator);

/// 视口/容器调用：请求激活某个会话（0 或未注册时忽略）
void ActivateSession(uint64_t sessionId);

// ========================================================================
// T4（2026-12-04）：Tab 栏渲染归属视口层
//
//   反转前：`Editor` 把 `m_sceneEditor.DrawTabBar` **注入给 `EditorLayout`**，
//           由容器在 DrawViewport 里回调场景编辑器 —— 视口的 Tab 栏由编辑器代画。
//   反转后：容器与视口只需要"画 Tab 栏"这个**视口层能力**，实现方（当前仍是场景编辑器）
//           通过本路由注册。容器不再持有任何编辑器回调成员。
//
//   注：绘制**实现**也已搬到 `Viewports/ViewportTabBar`（T4 完整收口）：
//       视口画标签/关闭/图像/加载指示，只把"脏不脏、怎么关、是否在加载"回问编辑器。
// ========================================================================
using TabBarRenderer = std::function<void(ImTextureID srv, ImVec2 *outMin, ImVec2 *outMax)>;

/// 由编辑器注入一次（当前实现 = `Viewports/ViewportTabBar::Draw`）
void SetTabBarRenderer(TabBarRenderer renderer);

/// 视口调用：绘制 Tab 栏（未注册时什么都不画，由视口走自己的兜底）
void DrawTabBar(ImTextureID srv, ImVec2 *outMin, ImVec2 *outMax);

} // namespace EditorUI
