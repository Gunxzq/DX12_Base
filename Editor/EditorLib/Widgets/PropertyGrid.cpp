#include "Widgets/PropertyGrid.h"

#include "Config/EditorStrings.h"
#include "ECS/Core/Registry.h"
#include "Logger/Logger.h"
#include "Properties/ComponentEditorRegistry.h"
#include "ThirdParty/imgui/imgui.h"

namespace EditorUI {

void PropertyGrid::DrawComponents(DX12Engine::ECS::Registry *registry, DX12Engine::ECS::Entity entity,
                                  const CanEditFn &canEdit) {
    if (!registry || entity == DX12Engine::ECS::INVALID_ENTITY)
        return;

    for (const auto &[typeIndex, info] : ComponentEditorRegistry::GetAll()) {
        if (!info.hasFn || !info.hasFn(registry, entity))
            continue;
        // 可编辑性过滤：由"当前会话所属编辑器"声明（不传 = 全开）
        if (canEdit && !canEdit(typeIndex))
            continue;

        ImGui::PushID(static_cast<int>(typeIndex.hash_code()));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4, 2));

        // 调用注册的编辑回调（由回调内部通过 TryGetComponent 检查组件存在性）
        info.drawFn(registry, entity);

        // 移除按钮：在折叠标题同行右侧显示小型 "X" 按钮
        if (info.removeFn) {
            ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - ImGui::GetFontSize() * 2.5f);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.6f, 0.05f, 0.05f, 0.6f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.8f, 0.1f, 0.1f, 0.8f));
            if (ImGui::SmallButton(" X ")) {
                info.removeFn(registry, entity);
                DX12Engine::Logger::Logger::GetInstance()->Info("[PropertyGrid] Removed component '{}' from entity",
                                                    info.typeName);
            }
            ImGui::PopStyleColor(2);
        }

        ImGui::PopStyleVar();
        ImGui::PopID();
    }
}

void PropertyGrid::DrawAddComponent(DX12Engine::ECS::Registry *registry, DX12Engine::ECS::Entity entity,
                                    const CanEditFn &canEdit) {
    if (!registry || entity == DX12Engine::ECS::INVALID_ENTITY)
        return;

    if (ImGui::Button(EditorStrings::Get("properties_add_component", "+ Add Component"), ImVec2(-1, 0))) {
        ImGui::OpenPopup("AddComponentPopup");
    }
    if (ImGui::BeginPopup("AddComponentPopup")) {
        for (const auto &[typeIndex, info] : ComponentEditorRegistry::GetAll()) {
            if (info.hasFn && info.hasFn(registry, entity))
                continue; // 已存在，跳过
            if (canEdit && !canEdit(typeIndex))
                continue; // 当前编辑器不允许编辑该类组件
            if (ImGui::MenuItem(info.typeName.c_str())) {
                if (info.addFn) {
                    info.addFn(registry, entity);
                    DX12Engine::Logger::Logger::GetInstance()->Info("[PropertyGrid] Added component '{}' to entity",
                                                        info.typeName);
                }
            }
        }
        ImGui::EndPopup();
    }
}

} // namespace EditorUI
