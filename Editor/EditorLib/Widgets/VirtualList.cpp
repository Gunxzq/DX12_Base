#include "Widgets/VirtualList.h"

#include "ThirdParty/imgui/imgui.h"

namespace EditorUI {

void VirtualList::Draw(int rowCount, const std::function<void(int)> &drawRow, float rowHeight) {
    if (rowCount <= 0 || !drawRow)
        return;

    if (rowHeight <= 0.0f)
        rowHeight = ImGui::GetTextLineHeightWithSpacing();

    ImGuiListClipper clipper;
    clipper.Begin(rowCount, rowHeight);
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
            drawRow(i);
    }
}

} // namespace EditorUI
