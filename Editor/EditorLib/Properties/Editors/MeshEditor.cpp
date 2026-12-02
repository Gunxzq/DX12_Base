#include "Boot/GameContext.h"
#include "Core/EditorStrings.h"
#include "ECS/Core/Components/Render.h"
#include "ECS/Core/Registry.h"
#include "Properties/ComponentEditorRegistry.h"
#include "Renderer/Core/LODSystem.h"
#include "Renderer/PipelineLayer/RenderSlotCache.h"
#include "Resource/AssetManager/AssetManager.h"
#include "Scene/EditorSceneManager.h"
#include "ThirdParty/imgui/imgui.h"

namespace DX12Engine::ECS {

/// 注册 MeshComponent 的编辑方法
///
/// 注入方式（方案 A）：注册时显式传入 EditorSceneManager（双写 m_entityDescs 缓存）
/// 与 GameContext（LODSystem，用于运行时替换 lodMeshHandle）。
/// 材质 key = 路径，路径→句柄缓存来自 AssetManager::GetCache()。
void RegisterMeshEditor(EditorSceneManager *sceneMgr, DX12Engine::Boot::GameContext *context) {
    ComponentEditorRegistry::Register<MeshComponent>(
        EditorStrings::Get("component_mesh", "Mesh"), "Mesh",
        [sceneMgr, context](ECS::Registry *registry, ECS::Entity entity) {
            auto *mc = registry->TryGetComponent<MeshComponent>(entity);
            if (!mc)
                return;
            // §4.1b/c/d：渲染槽位（材质 + 子网格区间）已从 MeshComponent.materialSlots 迁至 RenderSlotComponent
            auto *slotComp = registry->TryGetComponent<RenderSlotComponent>(entity);

            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4, 2));
            bool open =
                ImGui::CollapsingHeader(EditorStrings::Get("component_mesh", "Mesh"), ImGuiTreeNodeFlags_DefaultOpen);
            ImGui::PopStyleVar();
            if (!open)
                return;

            ImGui::Indent(16.0f);

            // ── 双写缓存句柄（EntityDesc 编辑，供导出序列化） ──
            Resource::EntityDesc *desc = nullptr;
            if (sceneMgr)
                desc = sceneMgr->GetMutableEntityDesc(static_cast<uint64_t>(entity));
            auto &assetCache = Resource::AssetManager::GetInstance().GetCache();

            // ── 网格 key（只读显示，来自缓存 EntityDesc） ──
            std::string geometryKey;
            if (desc && desc->mesh)
                geometryKey = desc->mesh->geometry;

            ImGui::Text("%s", EditorStrings::Get("component_mesh_geometry", "Geometry"));
            ImGui::SameLine(120);
            ImGui::TextDisabled("%s", geometryKey.empty() ? "(none)" : geometryKey.c_str());

            // ── SubMesh 数量（只读） ──
            ImGui::Text("%s", EditorStrings::Get("component_mesh_submeshes", "SubMeshes"));
            ImGui::SameLine(120);
            ImGui::TextDisabled("%zu", slotComp ? slotComp->slots.size() : 0);

            // ── 材质槽列表（可替换：输入材质路径，从 AssetManager 缓存解析句柄） ──
            ImGui::Text("%s", EditorStrings::Get("component_mesh_materials", "Materials"));
            if (slotComp && !slotComp->slots.empty()) {
                for (size_t i = 0; i < slotComp->slots.size(); ++i) {
                    ImGui::PushID(static_cast<int>(i));

                    // 当前槽位材质 key（从缓存 EntityDesc 读，组件只持有句柄）
                    std::string curKey;
                    if (desc && desc->mesh && i < desc->mesh->materials.size())
                        curKey = desc->mesh->materials[i];

                    char buf[512];
                    strncpy_s(buf, curKey.c_str(), sizeof(buf) - 1);
                    buf[sizeof(buf) - 1] = '\0';

                    ImGui::Text("[%zu]", i);
                    ImGui::SameLine(120);
                    ImGui::PushItemWidth(260);
                    if (ImGui::InputText("##MeshMatSlot", buf, sizeof(buf), ImGuiInputTextFlags_EnterReturnsTrue)) {
                        // 路径 → 句柄：查 AssetManager 缓存
                        auto it = assetCache.find(buf);
                        if (it != assetCache.end() && it->second.materialHandle.IsValid()) {
                            slotComp->slots[i].material = it->second.materialHandle;
                            // §4.1b/c/d：实体 CRUD（材质槽修改）→ 缓存表 MarkDirty
                            if (context && context->RenderSlotCache)
                                context->RenderSlotCache->MarkDirty();
                            // 双写缓存 EntityDesc（导出不丢）
                            if (desc && desc->mesh) {
                                if (i >= desc->mesh->materials.size())
                                    desc->mesh->materials.resize(i + 1);
                                desc->mesh->materials[i] = buf;
                            }
                            if (sceneMgr)
                                sceneMgr->MarkDirty();
                        } else {
                            ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "%s",
                                               EditorStrings::Get("component_mesh_mat_not_found",
                                                                  "Material not loaded (enter asset path)"));
                        }
                    }
                    ImGui::PopItemWidth();
                    ImGui::PopID();
                }
            } else {
                ImGui::TextDisabled("%s", EditorStrings::Get("component_mesh_no_slots", "(no material slots)"));
            }

            // ── receivesShadow 开关（组件 + 双写缓存） ──
            bool castShadow = mc->receivesShadow;
            ImGui::Text("%s", EditorStrings::Get("component_mesh_receives_shadow", "Receive Shadow"));
            ImGui::SameLine(120);
            if (ImGui::Checkbox("##MeshReceivesShadow", &castShadow)) {
                mc->receivesShadow = castShadow;
                if (desc && desc->mesh)
                    desc->mesh->receivesShadow = castShadow;
                if (sceneMgr)
                    sceneMgr->MarkDirty();
            }

            // ── 运行时替换网格（输入网格路径 → AssetManager 缓存 → LODSystem 注册） ──
            ImGui::Text("%s", EditorStrings::Get("component_mesh_replace_geometry", "Replace Geometry"));
            ImGui::SameLine(120);
            static char geoBuf[512] = {};
            ImGui::PushItemWidth(260);
            if (ImGui::InputText("##MeshReplaceGeo", geoBuf, sizeof(geoBuf), ImGuiInputTextFlags_EnterReturnsTrue)) {
                auto it = assetCache.find(geoBuf);
                if (it != assetCache.end() && it->second.geometryHandle.IsValid() && context && context->LODSystem) {
                    Resource::LODMesh lodMesh;
                    lodMesh.lodChain = {it->second.geometryHandle};
                    mc->lodMeshHandle = context->LODSystem->RegisterLODMesh(lodMesh);
                    if (desc && desc->mesh)
                        desc->mesh->geometry = geoBuf;
                    if (sceneMgr)
                        sceneMgr->MarkDirty();
                } else {
                    ImGui::TextColored(
                        ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "%s",
                        EditorStrings::Get("component_mesh_geo_not_found", "Mesh not loaded (enter asset path)"));
                }
            }
            ImGui::PopItemWidth();

            ImGui::Unindent(16.0f);
        });
}

} // namespace DX12Engine::ECS
