#include "Config/EditorStrings.h"
#include "ECS/Core/Components/Render.h"
#include "ECS/Core/Registry.h"
#include "Properties/ComponentEditorRegistry.h"
#include "ThirdParty/imgui/imgui.h"

namespace DX12Engine::ECS {

namespace {

/// ShaderType → 显示名（与 ShaderRoute.h 的枚举一一对应）
const char *ShaderTypeName(Renderer::ShaderType type) {
    using Renderer::ShaderType;
    switch (type) {
    case ShaderType::PBR:
        return "PBR";
    case ShaderType::PBR_ClearCoat:
        return "PBR/ClearCoat";
    case ShaderType::NPR:
        return "NPR";
    case ShaderType::Skinned:
        return "Skinned";
    case ShaderType::Transparent:
        return "Transparent";
    case ShaderType::Water:
        return "Water";
    case ShaderType::Billboard:
        return "Billboard";
    case ShaderType::Unknown:
    case ShaderType::Count:
    default:
        return "Unknown";
    }
}

} // namespace

/// 注册 RenderSlotComponent 的编辑方法（2026-12-04）
///
/// 材质槽是**渲染路由的唯一入口**（slot.shaderType 决定进哪个桶/哪个渲染器），
///   所以这张卡按"槽位"逐个展示：槽位 i ↔ 子网格 i（SceneTaskOrchestrator::ConstructEntity 的填充约定）。
/// 本轮只读：改 shaderType 必须同步 RenderSlotCache::MarkDirty() 让桶重新分发，
///   而本编辑器回调拿不到 GameContext（注册签名只有 registry/entity），
///   为避免"改了不生效、还看不出为什么"，先只展示，开放编辑留待注入上下文后再做。
void RegisterRenderSlotEditor() {
    ComponentEditorRegistry::Register<RenderSlotComponent>(
        EditorStrings::Get("component_renderslot", "Render Slots"), "Rendering",
        [](ECS::Registry *registry, ECS::Entity entity) {
            auto *slots = registry->TryGetComponent<RenderSlotComponent>(entity);
            if (!slots)
                return;

            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4, 2));
            const bool open = ImGui::CollapsingHeader(EditorStrings::Get("component_renderslot", "Render Slots"),
                                                      ImGuiTreeNodeFlags_DefaultOpen);
            ImGui::PopStyleVar();
            if (!open)
                return;

            ImGui::Indent(16.0f);

            ImGui::Text("%s: %zu", EditorStrings::Get("component_renderslot_count", "Slots"), slots->slots.size());
            if (slots->slots.empty()) {
                ImGui::TextDisabled("%s", EditorStrings::Get("component_renderslot_empty",
                                                             "No slots → entity will not be drawn"));
                ImGui::Unindent(16.0f);
                return;
            }

            for (size_t i = 0; i < slots->slots.size(); ++i) {
                const auto &slot = slots->slots[i];
                ImGui::PushID(static_cast<int>(i));

                // 槽位标题：序号 + 路由键（材质无效时标红，因为该槽注定不绘制）
                if (slot.material.IsValid())
                    ImGui::Text("%s %zu: %s", EditorStrings::Get("component_renderslot_slot", "Slot"), i,
                                ShaderTypeName(slot.shaderType));
                else
                    ImGui::TextColored(ImVec4(0.9f, 0.45f, 0.35f, 1.0f), "%s %zu: %s (material invalid)",
                                       EditorStrings::Get("component_renderslot_slot", "Slot"), i,
                                       ShaderTypeName(slot.shaderType));

                ImGui::Indent(16.0f);
                ImGui::Text("%s", EditorStrings::Get("component_renderslot_material", "Material"));
                ImGui::SameLine(140);
                if (slot.material.IsValid())
                    ImGui::Text("index=%u gen=%u", static_cast<unsigned>(slot.material.index),
                                static_cast<unsigned>(slot.material.generation));
                else
                    ImGui::TextDisabled("%s", EditorStrings::Get("component_renderslot_invalid", "(invalid)"));

                ImGui::Text("%s: %zu", EditorStrings::Get("component_renderslot_ranges", "SubMesh ranges"),
                            slot.subMeshRanges.size());
                for (size_t r = 0; r < slot.subMeshRanges.size(); ++r) {
                    const auto &range = slot.subMeshRanges[r];
                    ImGui::Text("  [%zu] start=%u count=%u", r, range.startIndex, range.indexCount);
                }
                ImGui::Unindent(16.0f);

                ImGui::PopID();
            }

            ImGui::Unindent(16.0f);
        },
        /* removable = */ false); // 移除槽位组件 = 整实体不再绘制，不提供误删入口
}

} // namespace DX12Engine::ECS
