#include "Core/EditorStrings.h"
#include "ECS/Core/Components/Animation.h"
#include "ECS/Core/Registry.h"
#include "Properties/ComponentEditorRegistry.h"
#include "ThirdParty/imgui/imgui.h"

namespace DX12Engine::ECS {

/// 注册 SkinnedComponent 的编辑方法（2026-12-04）
///
/// 为什么需要这张卡：角色的预览实体是**普通 ECS 实体**（mesh + 材质槽 + skinned），
///   但属性卡此前对 Character 文档只显示"资产卡"（骨骼数/剪辑下拉/播放），实体自身的组件不可见、不可调。
///   这里把 Skinned 的真实运行态摊开：剪辑句柄、时间、速度、骨骼矩阵段地址 ——
///   "面板值变了但画面不动"时可以直接看出是哪一环没就绪。
///
/// 可编辑项只有播放控制（timePos / playSpeed / playing / loop）：
///   句柄与 boneBufferAddress 是渲染前置（boneBufferAddress 为 0 时 SkinnedRenderer 会跳过绘制），
///   由 AnimationAdvancer 每帧写入，手改没有意义。
void RegisterSkinnedEditor() {
    ComponentEditorRegistry::Register<SkinnedComponent>(
        EditorStrings::Get("component_skinned", "Skinned"), "Animation",
        [](ECS::Registry *registry, ECS::Entity entity) {
            auto *sk = registry->TryGetComponent<SkinnedComponent>(entity);
            if (!sk)
                return;

            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4, 2));
            const bool open = ImGui::CollapsingHeader(EditorStrings::Get("component_skinned", "Skinned"),
                                                      ImGuiTreeNodeFlags_DefaultOpen);
            ImGui::PopStyleVar();
            if (!open)
                return;

            ImGui::Indent(16.0f);

            // ── 只读：资源句柄（index/generation） ──
            ImGui::Text("%s", EditorStrings::Get("component_skinned_skeleton", "Skeleton"));
            ImGui::SameLine(140);
            if (sk->skeletonHandle.IsValid())
                ImGui::Text("index=%u gen=%u", static_cast<unsigned>(sk->skeletonHandle.index),
                            static_cast<unsigned>(sk->skeletonHandle.generation));
            else
                ImGui::TextDisabled("%s", EditorStrings::Get("component_skinned_invalid", "(invalid)"));

            ImGui::Text("%s", EditorStrings::Get("component_skinned_clip", "Clip"));
            ImGui::SameLine(140);
            if (sk->clip.IsValid())
                ImGui::Text("index=%u gen=%u", static_cast<unsigned>(sk->clip.index),
                            static_cast<unsigned>(sk->clip.generation));
            else
                ImGui::TextDisabled("%s", EditorStrings::Get("component_skinned_invalid", "(invalid)"));

            if (!sk->currentClip.empty()) {
                ImGui::Text("%s", EditorStrings::Get("component_skinned_clip_name", "Clip Name"));
                ImGui::SameLine(140);
                ImGui::TextUnformatted(sk->currentClip.c_str());
            }

            // 源路径（往返用留痕）：诊断"加载的是不是我以为的那个文件"
            if (!sk->skeletonPath.empty()) {
                ImGui::Text("%s", EditorStrings::Get("component_skinned_skeleton_path", "Skeleton Path"));
                ImGui::SameLine(140);
                ImGui::TextDisabled("%s", sk->skeletonPath.c_str());
            }
            if (!sk->clipPath.empty()) {
                ImGui::Text("%s", EditorStrings::Get("component_skinned_clip_path", "Clip Path"));
                ImGui::SameLine(140);
                ImGui::TextDisabled("%s", sk->clipPath.c_str());
            }

            ImGui::Separator();

            // ── 可编辑：播放控制 ──
            ImGui::Text("%s", EditorStrings::Get("component_skinned_time", "Time"));
            ImGui::SameLine(140);
            ImGui::PushItemWidth(160);
            ImGui::DragFloat("##SkinnedTime", &sk->timePos, 0.01f, 0.0f, 0.0f, "%.3f s");
            ImGui::PopItemWidth();
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", EditorStrings::Get("component_skinned_time_hint",
                                                           "手动拖动即可逐帧检查姿势；取消 Play 后拖动可定格"));
            }

            ImGui::Text("%s", EditorStrings::Get("component_skinned_speed", "Speed"));
            ImGui::SameLine(140);
            ImGui::PushItemWidth(160);
            ImGui::DragFloat("##SkinnedSpeed", &sk->playSpeed, 0.01f, -4.0f, 4.0f, "%.2f");
            ImGui::PopItemWidth();

            ImGui::Text("%s", EditorStrings::Get("component_skinned_playing", "Playing"));
            ImGui::SameLine(140);
            ImGui::Checkbox("##SkinnedPlaying", &sk->playing);

            ImGui::Text("%s", EditorStrings::Get("component_skinned_loop", "Loop"));
            ImGui::SameLine(140);
            ImGui::Checkbox("##SkinnedLoop", &sk->loop);

            ImGui::Separator();

            // ── 只读：骨骼矩阵段地址（硬前置：为 0 时 SkinnedRenderer 直接跳过绘制） ──
            ImGui::Text("%s", EditorStrings::Get("component_skinned_bone_buffer", "Bone Buffer"));
            ImGui::SameLine(140);
            if (sk->boneBufferAddress != 0)
                ImGui::Text("0x%llX", static_cast<unsigned long long>(sk->boneBufferAddress));
            else
                ImGui::TextColored(ImVec4(0.9f, 0.5f, 0.3f, 1.0f), "%s",
                                   EditorStrings::Get("component_skinned_bone_buffer_zero",
                                                      "0 — AnimationAdvancer 未写入，本帧不会绘制"));

            ImGui::Unindent(16.0f);
        },
        /* removable = */ false); // 移除 Skinned 等于放弃蒙皮绘制，不提供误删入口
}

} // namespace DX12Engine::ECS
