#include "Viewports/TextViewport.h"

#include "Config/EditorStrings.h"
#include "ThirdParty/imgui/imgui.h"

namespace EditorUI {

void TextViewport::Draw(const std::string &content, bool truncated) {
    if (truncated) {
        ImGui::TextColored(ImVec4(0.9f, 0.6f, 0.3f, 1.0f), "%s",
                           EditorStrings::Get("viewport.text.truncated", "Truncated (first 512KB)"));
        ImGui::Separator();
    }

    // 只读查看：整块内容放进可滚动子窗口。
    //   用 TextUnformatted（不走 printf 格式化，避免 '%' 之类被解释），
    //   大文本由 ImGui 内部行缓存处理，不会每帧重新排版整份内容。
    ImGui::BeginChild("##TextViewportContent", ImVec2(0, 0), true, ImGuiWindowFlags_HorizontalScrollbar);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.82f, 0.82f, 0.82f, 1.0f));
    ImGui::TextUnformatted(content.c_str());
    ImGui::PopStyleColor();
    ImGui::EndChild();
}

} // namespace EditorUI
