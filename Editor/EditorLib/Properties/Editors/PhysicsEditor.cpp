#include "Config/EditorStrings.h"
#include "ECS/Core/Components/Physics.h"
#include "ECS/Core/Registry.h"
#include "Properties/ComponentEditorRegistry.h"
#include "ThirdParty/imgui/imgui.h"

namespace DX12Engine::ECS {

// ========================================================================
// 物理组件属性卡（2026-12-03）
//
// 目的：让开发者在编辑器里**直接调碰撞体/刚体参数**并即时生效。
//   生效链路：改字段 → `dirty = true` → PhysicsWorld::SyncFromECS 检测到脏 →
//   销毁并按当前字段重建该实体刚体（见 Engine/Physics/PhysicsWorld.cpp）。
// 约定：控件 ID 一律硬编码 `##`（规则 22），显示文本走 EditorStrings（规则 18）。
// ========================================================================

void RegisterColliderEditor() {
    ComponentEditorRegistry::Register<ColliderComponent>(
        EditorStrings::Get("component_collider", "Collider"), "Physics",
        [](ECS::Registry *registry, ECS::Entity entity) {
            auto *col = registry->TryGetComponent<ColliderComponent>(entity);
            if (!col)
                return;

            bool changed = false;

            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4, 2));
            const bool open =
                ImGui::CollapsingHeader(EditorStrings::Get("component_collider", "Collider"), ImGuiTreeNodeFlags_DefaultOpen);
            ImGui::PopStyleVar();
            if (!open)
                return;

            ImGui::Indent(16.0f);

            // ── 形状 ──
            ImGui::Text("%s", EditorStrings::Get("component_collider_shape", "Shape"));
            ImGui::SameLine(130);
            int shape = (col->shape == ColliderShape::Sphere) ? 1 : 0;
            ImGui::PushItemWidth(140);
            if (ImGui::Combo("##ColliderShape", &shape, "Box\0Sphere\0", 2)) {
                col->shape = (shape == 1) ? ColliderShape::Sphere : ColliderShape::Box;
                changed = true;
            }
            ImGui::PopItemWidth();

            // ── 尺寸（Box：半尺寸；Sphere：半径）──
            if (col->shape == ColliderShape::Box) {
                float he[3] = {col->halfExtents.x, col->halfExtents.y, col->halfExtents.z};
                ImGui::Text("%s", EditorStrings::Get("component_collider_half_extents", "Half Extents"));
                ImGui::SameLine(130);
                ImGui::PushItemWidth(220);
                if (ImGui::DragFloat3("##ColliderHalfExtents", he, 0.01f, 0.001f, 1000.0f, "%.3f")) {
                    col->halfExtents = {he[0], he[1], he[2]};
                    changed = true;
                }
                ImGui::PopItemWidth();
            } else {
                ImGui::Text("%s", EditorStrings::Get("component_collider_radius", "Radius"));
                ImGui::SameLine(130);
                ImGui::PushItemWidth(140);
                if (ImGui::DragFloat("##ColliderRadius", &col->radius, 0.01f, 0.001f, 1000.0f, "%.3f")) {
                    changed = true;
                }
                ImGui::PopItemWidth();
            }

            // ── 局部偏移（相对 Transform）──
            float off[3] = {col->localOffset.x, col->localOffset.y, col->localOffset.z};
            ImGui::Text("%s", EditorStrings::Get("component_collider_offset", "Local Offset"));
            ImGui::SameLine(130);
            ImGui::PushItemWidth(220);
            if (ImGui::DragFloat3("##ColliderOffset", off, 0.01f, -1000.0f, 1000.0f, "%.3f")) {
                col->localOffset = {off[0], off[1], off[2]};
                changed = true;
            }
            ImGui::PopItemWidth();

            // ── 对象层（0 = 静态层，1 = 可动层）──
            int layer = static_cast<int>(col->layer);
            ImGui::Text("%s", EditorStrings::Get("component_collider_layer", "Layer"));
            ImGui::SameLine(130);
            ImGui::PushItemWidth(140);
            if (ImGui::InputInt("##ColliderLayer", &layer, 1, 1)) {
                col->layer = static_cast<uint32_t>(layer < 0 ? 0 : layer);
                changed = true;
            }
            ImGui::PopItemWidth();

            // ── 触发体（预留，暂未参与接触响应）──
            ImGui::Text("%s", EditorStrings::Get("component_collider_trigger", "Is Trigger"));
            ImGui::SameLine(130);
            if (ImGui::Checkbox("##ColliderTrigger", &col->isTrigger))
                changed = true;

            if (changed) {
                col->dirty = true; // PhysicsWorld 下一帧重建该实体刚体
                ImGui::TextDisabled("%s", EditorStrings::Get("component_collider_dirty_hint", "(rebuilds body)"));
            }

            ImGui::Unindent(16.0f);
        });
}

void RegisterRigidBodyEditor() {
    ComponentEditorRegistry::Register<RigidBodyComponent>(
        EditorStrings::Get("component_rigidbody", "Rigid Body"), "Physics",
        [](ECS::Registry *registry, ECS::Entity entity) {
            auto *rb = registry->TryGetComponent<RigidBodyComponent>(entity);
            if (!rb)
                return;

            bool changed = false;

            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4, 2));
            const bool open =
                ImGui::CollapsingHeader(EditorStrings::Get("component_rigidbody", "Rigid Body"), ImGuiTreeNodeFlags_DefaultOpen);
            ImGui::PopStyleVar();
            if (!open)
                return;

            ImGui::Indent(16.0f);

            // ── 运动类型 ──
            ImGui::Text("%s", EditorStrings::Get("component_rigidbody_motion", "Motion"));
            ImGui::SameLine(130);
            int motion = static_cast<int>(rb->motion);
            ImGui::PushItemWidth(140);
            if (ImGui::Combo("##RigidBodyMotion", &motion, "Static\0Kinematic\0Dynamic\0", 3)) {
                rb->motion = static_cast<BodyMotion>(motion);
                changed = true;
            }
            ImGui::PopItemWidth();

            // ── 质量（Static/Kinematic 无效，置灰提示）──
            const bool dynamic = (rb->motion == BodyMotion::Dynamic);
            if (!dynamic)
                ImGui::BeginDisabled();
            ImGui::Text("%s", EditorStrings::Get("component_rigidbody_mass", "Mass (kg)"));
            ImGui::SameLine(130);
            ImGui::PushItemWidth(140);
            if (ImGui::DragFloat("##RigidBodyMass", &rb->mass, 0.1f, 0.001f, 100000.0f, "%.2f"))
                changed = true;
            ImGui::PopItemWidth();
            if (!dynamic)
                ImGui::EndDisabled();

            // ── 摩擦 / 弹性 ──
            ImGui::Text("%s", EditorStrings::Get("component_rigidbody_friction", "Friction"));
            ImGui::SameLine(130);
            ImGui::PushItemWidth(140);
            if (ImGui::SliderFloat("##RigidBodyFriction", &rb->friction, 0.0f, 2.0f, "%.2f"))
                changed = true;
            ImGui::PopItemWidth();

            ImGui::Text("%s", EditorStrings::Get("component_rigidbody_restitution", "Restitution"));
            ImGui::SameLine(130);
            ImGui::PushItemWidth(140);
            if (ImGui::SliderFloat("##RigidBodyRestitution", &rb->restitution, 0.0f, 1.0f, "%.2f"))
                changed = true;
            ImGui::PopItemWidth();

            // ── 阻尼 ──
            ImGui::Text("%s", EditorStrings::Get("component_rigidbody_linear_damping", "Linear Damping"));
            ImGui::SameLine(130);
            ImGui::PushItemWidth(140);
            if (ImGui::SliderFloat("##RigidBodyLinearDamping", &rb->linearDamping, 0.0f, 1.0f, "%.3f"))
                changed = true;
            ImGui::PopItemWidth();

            ImGui::Text("%s", EditorStrings::Get("component_rigidbody_angular_damping", "Angular Damping"));
            ImGui::SameLine(130);
            ImGui::PushItemWidth(140);
            if (ImGui::SliderFloat("##RigidBodyAngularDamping", &rb->angularDamping, 0.0f, 1.0f, "%.3f"))
                changed = true;
            ImGui::PopItemWidth();

            // ── 开关 ──
            ImGui::Text("%s", EditorStrings::Get("component_rigidbody_gravity", "Use Gravity"));
            ImGui::SameLine(130);
            if (ImGui::Checkbox("##RigidBodyGravity", &rb->useGravity))
                changed = true;

            ImGui::Text("%s", EditorStrings::Get("component_rigidbody_sleeping", "Allow Sleeping"));
            ImGui::SameLine(130);
            if (ImGui::Checkbox("##RigidBodySleeping", &rb->allowSleeping))
                changed = true;

            // ── 对象层 ──
            int layer = static_cast<int>(rb->layer);
            ImGui::Text("%s", EditorStrings::Get("component_rigidbody_layer", "Layer"));
            ImGui::SameLine(130);
            ImGui::PushItemWidth(140);
            if (ImGui::InputInt("##RigidBodyLayer", &layer, 1, 1)) {
                rb->layer = static_cast<uint32_t>(layer < 0 ? 0 : layer);
                changed = true;
            }
            ImGui::PopItemWidth();

            if (changed) {
                rb->dirty = true; // PhysicsWorld 下一帧重建该实体刚体
                ImGui::TextDisabled("%s", EditorStrings::Get("component_rigidbody_dirty_hint", "(rebuilds body)"));
            }

            ImGui::Unindent(16.0f);
        });
}

} // namespace DX12Engine::ECS
