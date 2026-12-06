#include "Editors/TextEditor/TextEditor.h"

#include "Document/EditorSession.h"
#include "Config/EditorStrings.h"
#include "ThirdParty/imgui/imgui.h"

// 注意：本类只负责"画内容"，Begin/End 由容器（OutlinerPanel / EditorLayout）持有；
//   所以迁进来的代码里**不能**保留原来的 `ImGui::End(); return;`。

void TextEditor::FillOutline(OutlineModel &model) {
    const EditorDocs::EditorSession *s = model.session;
    if (!s)
        return;

    ImGui::TextColored(ImVec4(0.6f, 0.8f, 0.6f, 1.0f), "%s",
                       EditorStrings::Get("outliner.text_document", "Text Document (read-only)"));
    ImGui::TextDisabled("%s", s->displayName.c_str());
    ImGui::Separator();

    size_t lines = 1;
    for (char c : s->text.textContent)
        if (c == '\n')
            ++lines;
    ImGui::Text("%s: %zu", EditorStrings::Get("outliner.text_lines", "Lines"), lines);
    ImGui::Text("%s: %zu", EditorStrings::Get("outliner.text_chars", "Chars"), s->text.textContent.size());
    ImGui::TextWrapped("%s", s->path.c_str());
    if (s->text.textTruncated)
        ImGui::TextColored(ImVec4(0.9f, 0.6f, 0.3f, 1.0f), "%s",
                           EditorStrings::Get("outliner.text_truncated", "Truncated (first 512KB)"));

    model.handled = true;
}

void TextEditor::FillProperties(PropertiesModel &model) {
    const EditorDocs::EditorSession *s = model.session;
    if (!s)
        return;

    ImGui::TextColored(ImVec4(0.6f, 0.8f, 0.6f, 1.0f), "%s", s->displayName.c_str());
    ImGui::TextDisabled("%s", s->path.c_str());
    if (s->text.textTruncated)
        ImGui::TextColored(ImVec4(0.9f, 0.6f, 0.3f, 1.0f), "%s",
                           EditorStrings::Get("properties.text.truncated", "Truncated (first 512KB)"));
    ImGui::Separator();
    // V2 定案：内容由中区 TextViewport 呈现，属性卡只展示元信息
    ImGui::TextDisabled("%s", EditorStrings::Get("properties.text.in_viewport", "Content is shown in the Viewport"));

    model.handled = true;
}
