#include "Editor.h"
#include "Editors/SceneEditor/SceneEditor.h"
#include "Framework/SystemBuilder.h"
#include "Renderer/World/Runtime/Physics/PhysicsWorld.h"
#include "Renderer/World/Runtime/CullingLayer/CullingLayer.h" // 空间索引置脏（块空间盒扩张时）

#include "ECS/Core/Components/Block.h"     // BlockComponent（clusterBounds / ContainsPoint）
#include "ECS/Core/Components/Render.h"    // MeshComponent（成员世界包围盒，出界时扩张块盒）
#include "ECS/Core/Components/Transform.h" // TransformComponent
#include "Math/BoundingVolume.h"           // BoundingAABB

#include <type_traits>
#include <vector>

using namespace DX12Engine;
using namespace DX12Engine::ECS;
using namespace DX12Engine::Scheduler;

namespace {

/// 成员实体的**世界包围盒**（出界扩张块空间盒用）：优先用网格 localBounds 经世界矩阵变换，
/// 无网格时退化为 position±1m。统一外扩 10%——块盒只增不减，宁可多保留一点可见性。
Math::BoundingAABB ComputeMemberWorldBounds(Registry &registry, Entity entity, const TransformComponent &tf) {
    Math::BoundingAABB world;
    bool have = false;
    if (auto *mesh = registry.TryGetComponent<MeshComponent>(entity)) {
        Math::BoundingAABB local;
        std::visit(
            [&](const auto &b) {
                using T = std::decay_t<decltype(b)>;
                if constexpr (std::is_same_v<T, Math::BoundingAABB>) {
                    local = b;
                } else if constexpr (std::is_same_v<T, Math::BoundingSphere>) {
                    local.min = {b.center.x - b.radius, b.center.y - b.radius, b.center.z - b.radius};
                    local.max = {b.center.x + b.radius, b.center.y + b.radius, b.center.z + b.radius};
                } else {
                    local = b.ToAABB();
                }
            },
            mesh->localBounds);
        local.Transform(tf.GetMatrix());
        world = local;
        have = true;
    }
    if (!have) {
        world.min = {tf.position.x - 1.0f, tf.position.y - 1.0f, tf.position.z - 1.0f};
        world.max = {tf.position.x + 1.0f, tf.position.y + 1.0f, tf.position.z + 1.0f};
    }

    const DirectX::XMFLOAT3 ext = world.GetExtents();
    const DirectX::XMFLOAT3 pad = {ext.x * 0.1f + 0.001f, ext.y * 0.1f + 0.001f, ext.z * 0.1f + 0.001f};
    world.min = {world.min.x - pad.x, world.min.y - pad.y, world.min.z - pad.z};
    world.max = {world.max.x + pad.x, world.max.y + pad.y, world.max.z + pad.z};
    return world;
}

} // namespace

// ========================================================================
// Editor::RegisterEditorPhysicsSystem — 物理步进（2026-12-03）
//
// ① 为什么放在 `TaskPhase::Update`（而不是 Immediate 回调）：
//    帧序是 `ExecuteImmediate → FrameSync → 渲染阶段 → Update → SceneDataUpload →
//    PreRender（构建器）→ FrameSync 任务段`。物理在 Update 写 ECS，与其它动态系统同龄、
//    且天然在构建器之前；挂在 Immediate 会早一个阶段，实例/剔除数据与 Transform 出现
//    奇偶年龄差（RenderDoc：1 帧有 1 帧无）。
//
// ② 块（BlockComponent.clusterBounds）与运动的正确关系（2026-12-03 用户定案）：
//    块空间盒已改为 **cell 空间盒**（x/z 由 cell 边界决定，见 SceneEditor Phase C），
//    因此成员**在格内运动不会使块盒失效**——绝大多数帧这里什么都不做（零重建）。
//    只有"成员越出块空间盒"才是一次**出入事件**：用成员实际世界包围盒扩张块盒（保守、只增），
//    并置脏空间索引（低频事件驱动，与运动频率无关）。
//    ✗ 不要每帧 MarkDirty：`SpatialHashGrid::Build` 会按全体实体包围盒重推 worldCenter/worldSize，
//      逐帧重建会让格子量化基准漂移 → 粗筛候选集逐帧翻转。
//    ✗ 不要给物理实体统一 forceVisible 绕过粗筛（用户否决：物理化内容占多数时粗筛形同虚设）。
// ========================================================================
void Editor::RegisterEditorPhysicsSystem() {
    REGISTER_SYSTEM(EditorPhysicsStep, Update, Main)
        .Func([this](const MessageContext &) {
            if (!m_context || !m_context->SceneMgr)
                return;
            auto *registry = m_context->SceneMgr->GetRegistry();
            if (!registry)
                return;

            auto &physicsWorld = Physics::PhysicsWorld::Get();
            physicsWorld.Initialize();

            physicsWorld.SyncFromECS(*registry);
            // 固定步推进（步长/上限在 PhysicsWorld 内部）
            physicsWorld.Step(m_context->MainTimer ? m_context->MainTimer->GetDeltaTime() : 0.0f);

            std::vector<Entity> movedEntities;
            movedEntities.reserve(64);
            physicsWorld.SyncToECS(*registry, &movedEntities);

            // ── 成员出入感知（只对本帧被移动的实体做 O(1) 判定）──
            if (movedEntities.empty())
                return;

            bool anyBlockExpanded = false;
            for (auto entity : movedEntities) {
                const uint64_t blockHandle = m_sceneEditor.GetBlockOfMember(static_cast<uint64_t>(entity));
                if (blockHandle == 0)
                    continue; // 散实体（无块）：构建器逐实例剔除即可，无需处理

                auto *blockComp = registry->TryGetComponent<BlockComponent>(static_cast<Entity>(blockHandle));
                auto *tf = registry->TryGetComponent<TransformComponent>(entity);
                if (!blockComp || !tf)
                    continue;

                if (blockComp->ContainsPoint(tf->position))
                    continue; // 仍在块空间盒内 → 内部运动，块不需要任何更新

                // 越界：成员"出界"事件 → 保守扩张块空间盒（只增不减）
                const Math::BoundingAABB worldBounds = ComputeMemberWorldBounds(*registry, entity, *tf);
                blockComp->clusterBounds.ExpandToInclude(worldBounds.min);
                blockComp->clusterBounds.ExpandToInclude(worldBounds.max);
                anyBlockExpanded = true;
            }

            if (anyBlockExpanded) {
                // 低频（只在出界事件帧）：块实体包围盒变了 → 粗筛/剔除的空间索引需重建。
                // 块展开缓存的成员资格没变，但块盒参与渲染侧判定，一并置脏最稳妥。
                CullingLayer::CullingLayer::GetInstance().SpatialIndex().MarkDirty();
                if (m_context->RenderSlotCache)
                    m_context->RenderSlotCache->MarkDirty();
            }
        })
        .AlwaysRun()
        .Build();
}
