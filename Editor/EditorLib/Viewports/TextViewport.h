#pragma once

#include <string>

// ========================================================================
// TextViewport — 文本视口（V2）
//
// 定位（见 Docs/architecture/editor/EditorAbstraction.md §四）：
//   视口 = **位置**，按内容介质分。本类是"文本介质"的内容绘制：
//   3D 视口负责 3D，文本视口负责只读文本 —— 二者都是"挂在中区位置上的内容"。
//
// 收敛动机（V2）：
//   原先把文本内容画在**属性卡**里（`EditorLayout::DrawProperties` 的 Text 分支），
//   属于"位置错位"：内容是中区的职责，属性卡只该展示元信息。
//   本类接管内容绘制后，属性卡只留文件名/路径/截断提示。
//
// 纯 ImGui，不碰 GPU / ECS；位置与尺寸由容器（`EditorLayout::DrawViewport`）决定。
// ========================================================================

namespace EditorUI {

class TextViewport {
public:
    /// 在当前光标位置绘制只读文本内容（自动填满可用区域、可滚动）
    /// @param content   文本内容（UTF-8）
    /// @param truncated 是否因超过装载上限被截断（显示提示条）
    static void Draw(const std::string &content, bool truncated);
};

} // namespace EditorUI
