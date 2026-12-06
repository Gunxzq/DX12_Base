#include "Editor.h"
#include "Editors/SceneEditor/SceneEditor.h"
#include "Framework/SystemBuilder.h"
#include "Scheduler/FrameDriver.h"

#include "ECS/Core/Components/Animation.h"
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Resource/Manager/AnimationManager.h"
#include "Resource/Manager/SkeletonManager.h"
#include "Resource/Skeleton/SkeletonData.h"

#include <algorithm>
#include <vector>

using namespace DX12Engine;
using namespace DX12Engine::ECS;
using namespace DX12Engine::Scheduler;

// ========================================================================
// Editor::RegisterEditorAnimationSystem — AnimationAdvancer（2026-12-03，回归 ECS 驱动）
//
// 定案（用户）：复合资产一律"视为场景"走标准管线；动画也不再是预览器专属——
//   这里就是一个普通常驻 System：推进 SkinnedComponent.timePos → 采样骨骼矩阵 →
//   上传到 FrameResource 的 `Skinning` 环形缓冲 → 写回 boneBufferAddress，
//   供 SkinnedRenderItemBuilder / SkinnedRenderer 在 Opaque 阶段直接消费。
//
// 采样数学公共化：ComputeFinalTransformsWithClip（SkeletonData.h/.cpp），
//   动画面板用的也是同一份，避免两套合成逻辑漂移。
//
// 阶段选择：LateUpdate —— 在 PreCulling/PreRender（构建器）之前完成写入，
//   保证同一帧构建器读到的骨骼段地址与本帧采样一致（对齐"ECS 更新必须在指定同步点"）。
// ========================================================================
void Editor::RegisterEditorAnimationSystem() {
    REGISTER_SYSTEM(EditorAnimationAdvance, LateUpdate, Main)
        .Func([this](const MessageContext &) {
            if (!m_context || !m_context->AnimationMgr || !m_context->SkeletonMgr || !m_context->FrameResourceManager)
                return;
            auto *registry = m_context->SceneMgr ? m_context->SceneMgr->GetRegistry() : nullptr;
            if (!registry)
                return;

            const float dt = m_context->MainTimer ? m_context->MainTimer->GetDeltaTime() : 0.0f;
            if (dt <= 0.0f)
                return;

            auto view = registry->view<SkinnedComponent>();
            std::vector<DirectX::XMFLOAT4X4> boneScratch;
            for (auto entity : view) {
                auto &skinned = view.get<SkinnedComponent>(entity);
                if (!skinned.IsValid() || !skinned.clip.IsValid()) {
                    // 诊断（2026-12-03）：boneBufferAddress 是蒙皮绘制项的**硬前置**（构建器为 0 就丢弃该批），
                    //   这里跳过 = 该实体永远不会有绘制。只告警一次，避免刷屏。
                    static bool s_warnedNoClip = false;
                    if (!s_warnedNoClip && m_context->Logging) {
                        s_warnedNoClip = true;
                        m_context->Logging->Warn("[Animation] 跳过蒙皮实体：skinnedValid={} clipValid={} → 无骨缓冲，"
                                                 "SkinnedRenderItemBuilder 不会产出该实体的绘制项",
                                                 skinned.IsValid() ? 1 : 0, skinned.clip.IsValid() ? 1 : 0);
                    }
                    continue;
                }

                const auto *skeleton = m_context->SkeletonMgr->GetSkeleton(skinned.skeletonHandle);
                const auto *clip = m_context->AnimationMgr->GetClip(skinned.clip);
                if (!skeleton || !clip) {
                    static bool s_warnedNoRes = false;
                    if (!s_warnedNoRes && m_context->Logging) {
                        s_warnedNoRes = true;
                        m_context->Logging->Warn("[Animation] 跳过蒙皮实体：skeleton={} clip={}（资源未就绪）",
                                                 skeleton ? 1 : 0, clip ? 1 : 0);
                    }
                    continue;
                }

                // 1) 推进时间（loop 回绕 / 非 loop 钳制）
                const float duration = m_context->AnimationMgr->GetClipDuration(skinned.clip);
                if (skinned.playing && duration > 0.0f) {
                    skinned.timePos += dt * skinned.playSpeed;
                    if (skinned.loop) {
                        while (skinned.timePos >= duration)
                            skinned.timePos -= duration;
                        while (skinned.timePos < 0.0f)
                            skinned.timePos += duration;
                    } else {
                        skinned.timePos = (std::min)((std::max)(skinned.timePos, 0.0f), duration);
                    }
                }

                // 2) 采样（GPU-ready：已转置）
                DX12Engine::Resource::ComputeFinalTransformsWithClip(*skeleton, *clip, skinned.timePos, boneScratch);
                if (boneScratch.empty())
                    continue;

                // 3) 上传骨骼段（FrameResource 的 Skinning 环形缓冲，UPLOAD 堆，每帧独立段）
                const uint32_t bytes = static_cast<uint32_t>(boneScratch.size() * sizeof(DirectX::XMFLOAT4X4));
                const D3D12_GPU_VIRTUAL_ADDRESS addr = m_context->FrameResourceManager->Allocate(
                    "Skinning", boneScratch.data(), bytes, static_cast<uint32_t>(sizeof(DirectX::XMFLOAT4X4)));
                if (addr != 0)
                    skinned.boneBufferAddress = addr;
            }
        })
        .AlwaysRun()
        .Build();
}
