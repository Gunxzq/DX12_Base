#pragma once

#include <functional>

namespace EditorUI {

// ========================================================================
// VirtualList — 通用虚拟列表（O1 抽取）
//
// 抽取动机（Docs/architecture/editor/EditorAbstraction.md §三）：
//   "虚拟列表"原本写死在 `OutlinerPanel` 里，与"大纲显示什么内容"混在一个类。
//   要支撑不同编辑器（场景实体树 / 骨骼层级 / 文本结构 …），必须把**渲染哪些行**
//   与**行里画什么**分开：
//     - 本组件 = 渲染哪些行（ImGuiListClipper 滚动裁剪、固定行高）
//     - 调用方 = 行内容（大纲/骨骼树/其它编辑器各自提供）
//
// 职责边界：**不知道行的语义**，不持有任何状态，不做选中/展开判断——
//   那些都是调用方（编辑器特化的大纲）的事。
// ========================================================================
class VirtualList {
public:
    /// 绘制虚拟列表
    /// @param rowCount 总行数（<= 0 时直接返回，不调用 drawRow）
    /// @param drawRow  画第 rowIndex 行；**只对可见行调用**（由 clipper 决定）
    /// @param rowHeight 固定行高（<= 0 用 ImGui::GetTextLineHeightWithSpacing()）
    ///
    /// 为什么必须支持显式行高：clipper 依赖首个 item 测量行高，若测量异常
    /// （或窗口高度计算偏差）会持续 `displayEnd=1` 只渲染 1 行（历史日志实证）；
    /// 给出固定行高后 clipper 直接按行高计算可见范围，确定性正确。
    static void Draw(int rowCount, const std::function<void(int rowIndex)> &drawRow, float rowHeight = 0.0f);
};

} // namespace EditorUI
