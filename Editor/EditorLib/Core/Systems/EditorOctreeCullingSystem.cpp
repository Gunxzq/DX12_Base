#include "ECS/Core/Components/Block.h" // BlockComponent（forceVisible——OctreeCulling 剔除传参）
#include "ECS/Core/Components/Name.h"
#include "ECS/Core/Components/Render.h"    // MeshComponent（八叉树粗筛遍历）
#include "ECS/Core/Components/Transform.h" // TransformComponent（世界矩阵/包围球半径变换）
#include "ECS/SceneTagComponent.h"         // SceneTagComponent（Editor 端自定义组件，全局命名空间）
#include "Editor.h"
#include "EditorSceneManager.h"
#include "Renderer/CullingLayer/CullingLayer.h" // 剔除层门面（迁移后 Editor 调用点入口）
#include "Renderer/Effects/Hzb/HzbManager.h"    // HZB 元数据（Slice/MipCount）→ 主视锥遮挡剔除
#include "Renderer/Scene/CameraManager.h"
#include "Renderer/Scene/LightManager/LightManager.h" // 方向光视锥注入（key=1，S7_ShadowCulling.md §3.5）
#include "Renderer/Scene/Struct/Frustum.h"
#include "Renderer/ViewLayer/ViewRegistry.h" // 多视口层（M2 接线：视口登记；见 PerViewResources.md §〇）
#include "Scheduler/FrameDriver.h"
#include <algorithm> // std::min/std::max（缩放因子/包围盒范围统计）
#include <cmath>     // std::isfinite/std::abs（EntBounds 诊断 2026-08-10）
#include <unordered_set>

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;
using namespace DX12Engine::Scheduler;
using namespace DX12Engine::ECS;

// ========================================================================
// Editor::RegisterEditorOctreeCullingSystem — 八叉树粗筛 + 视锥查询（EditorOctreeCullingSystem.cpp）
//
// 拆分来源：Editor.cpp 的 EditorOctreeCulling（2026-08-19 重构——Editor.cpp 2880 行拆分为多个文件）。
// 注册阶段：PreCulling（LateUpdate 中 SetCamera 之后、PreRender Builder 构建之前）。
// ========================================================================
void Editor::RegisterEditorOctreeCullingSystem() {
    m_octreeCandidates.Clear();
    // 2026-08-18 无桶迁移：旧 chunk 并行粗筛 system（EditorCullChunk/EditorCullMerge）已删除
    // （引用已删成员 m_octreeChunkCoarse/m_cullChunkCount/kCullChunks）——本 system 串行
    // QueryAllFrustums 粗筛后无下游依赖（dependencies 引用者已删），直接注册不保留 id
    SystemRegistry::Register(
        {.name = "EditorOctreeCulling",
         .func =
             [this](const MessageContext &) {
                 // 2026-08-10 迁移：OctreeSystem → 剔除层门面 SpatialIndex()
                 // 2026-11-01：`GameContext::CullingSystem` 已删（旧 System 形态已清理为
                 // CullingUtil.h 工具函数，完整形态即 CullingLayer）——守卫只判 SpatialIndex。
                 if (!CullingLayer::CullingLayer::GetInstance().SpatialIndex().IsInitialized())
                     return;

                 auto *registry = m_context->SceneMgr ? m_context->SceneMgr->GetRegistry() : nullptr;
                 if (!registry)
                     return;

                 auto &octree = CullingLayer::CullingLayer::GetInstance().SpatialIndex();

                 // 1. 收集所有带有包围盒的实体到八叉树（仅脏时重建，静态场景零每帧开销）
                 //    参照 RenderSlotCache::MarkDirty 模式：实体 CRUD/场景切换时 MarkDirty
                 if (octree.IsDirty()) {
                     // [Diag] Octree 构建触发（2026-08-09 错乱诊断）：确认 IsDirty 置位是否执行——
                     // dynamic extend 日志 0 次疑点：若此处从不打印 → Octree 从未重建 → 粗筛候选异常
                     m_context->Logging->Info("[OctreeSystem][Diag] IsDirty triggered: rebuilding octree");
                     // 双轨制（2026-08-10，S1_SpatialCulling.md §7.5）：场景加载 = 静态轨
                     // （内容确定）→ 收集全部 Entry → 一次 Build（阶段 1 预计算 worldCenter/worldSize
                     // 覆盖全场景，阶段 2 批量 InsertEntry O(N) 零扩容）。替代逐实体 AddEntity——
                     // 动态扩容逐实体触发（worldSize 3000 < City 场景范围 + 中心化基准不一致）→
                     // O(N²) 全量重哈希卡死（2026-08-09 阻塞根因）。
                     octree.Clear();
                     std::vector<DX12Engine::Renderer::CulledSet::Entry> buildEntries;
                     std::vector<float> buildCullDistances;
                     std::vector<bool> buildForceVisible;
                     // 阶段 1a：块实体（BlockComponent，持 clusterBounds + memberEntities）入格，
                     // 块内成员不再逐个入格——粗筛条目 15489 实例实体 → ≤5 块实体 + 散实体
                     // （CullingBlueprint.md 阶段 1a/1b：块级粗筛落地）
                     std::unordered_set<ECS::Entity> blockMembers;
                     auto blockView = registry->view<BlockComponent>();
                     for (auto blockEntity : blockView) {
                         auto &bc = blockView.get<BlockComponent>(blockEntity);
                         for (auto member : bc.memberEntities)
                             blockMembers.insert(member);
                         uint64_t blockSceneId = 0;
                         auto *blockTag = registry->TryGetComponent<SceneTagComponent>(blockEntity);
                         if (blockTag)
                             blockSceneId = blockTag->sceneId;
                         // 块实体入格用 clusterBounds 大包围盒（L1 块级粗筛），cullDistance=0 不拒远
                         // （块内成员各自距离剔除由 Builder 精筛层处理）；forceVisible 照传
                         // 双轨制（2026-08-10）：静态轨收集 Entry → Build 批量入格（预计算覆盖，零扩容）
                         {
                             DX12Engine::Renderer::CulledSet::Entry e;
                             e.entity = blockEntity;
                             e.worldBounds = bc.clusterBounds;
                             e.sceneId = blockSceneId;
                             buildEntries.push_back(e);
                             buildCullDistances.push_back(0.0f);
                             buildForceVisible.push_back(bc.forceVisible);
                         }
                     }
                     auto view = registry->view<MeshComponent, TransformComponent>();
                     for (auto entity : view) {
                         // 块内成员由块实体统一入格（阶段 1a），不再逐个入格
                         if (blockMembers.count(entity))
                             continue;
                         auto &mesh = view.get<MeshComponent>(entity);
                         auto &transform = view.get<TransformComponent>(entity);

                         // 将 localBounds 变换到世界空间
                         // 使用 std::visit 从包围盒 variant 中提取中心点和半径
                         DirectX::XMFLOAT3 center = {0, 0, 0};
                         float radius = 0.0f;
                         std::visit(
                             [&](const auto &bounds) {
                                 using T = std::decay_t<decltype(bounds)>;
                                 if constexpr (std::is_same_v<T, Math::BoundingAABB>) {
                                     center = bounds.GetCenter();
                                     radius = bounds.GetRadius();
                                 } else if constexpr (std::is_same_v<T, Math::BoundingSphere>) {
                                     center = bounds.center;
                                     radius = bounds.radius;
                                 } else {
                                     // 其他类型降级到 AABB
                                     Math::BoundingAABB aabb;
                                     if constexpr (std::is_same_v<T, Math::BoundingOBB>) {
                                         aabb = bounds.ToAABB();
                                     } else {
                                         aabb = bounds.ToAABB();
                                     }
                                     center = aabb.GetCenter();
                                     radius = aabb.GetRadius();
                                 }
                             },
                             mesh.localBounds);
                         DirectX::XMMATRIX worldMat = transform.GetMatrix();
                         DirectX::XMVECTOR c = DirectX::XMLoadFloat3(&center);
                         c = DirectX::XMVector3TransformCoord(c, worldMat);
                         DirectX::XMStoreFloat3(&center, c);
                         float worldRadius = radius;
                         // 缩放也会影响半径，取最大缩放因子
                         DirectX::XMVECTOR scaleVec = DirectX::XMVector3Length(DirectX::XMVectorSet(
                             DirectX::XMVectorGetX(worldMat.r[0]), DirectX::XMVectorGetY(worldMat.r[0]),
                             DirectX::XMVectorGetZ(worldMat.r[0]), 0.0f));
                         float sx = DirectX::XMVectorGetX(scaleVec);
                         scaleVec = DirectX::XMVector3Length(DirectX::XMVectorSet(
                             DirectX::XMVectorGetX(worldMat.r[1]), DirectX::XMVectorGetY(worldMat.r[1]),
                             DirectX::XMVectorGetZ(worldMat.r[1]), 0.0f));
                         float sy = DirectX::XMVectorGetX(scaleVec);
                         scaleVec = DirectX::XMVector3Length(DirectX::XMVectorSet(
                             DirectX::XMVectorGetX(worldMat.r[2]), DirectX::XMVectorGetY(worldMat.r[2]),
                             DirectX::XMVectorGetZ(worldMat.r[2]), 0.0f));
                         float sz = DirectX::XMVectorGetX(scaleVec);
                         float maxScale = std::max({sx, sy, sz});
                         worldRadius *= maxScale;

                         Math::BoundingAABB worldBounds;
                         worldBounds.min = {center.x - worldRadius, center.y - worldRadius, center.z - worldRadius};
                         worldBounds.max = {center.x + worldRadius, center.y + worldRadius, center.z + worldRadius};

                         // 获取 sceneId（Editor 端）
                         uint64_t sceneId = 0;
                         auto *tag = registry->TryGetComponent<SceneTagComponent>(entity);
                         if (tag)
                             sceneId = tag->sceneId;

                         // 粗筛层 CullFar 提前剔除：cullDistance（MPD @CullFar）随实体入空间索引，
                         // QueryFrustum 收集候选时按相机距离拒远（对齐大型引擎先距离后视锥）
                         auto *blockComp = registry->TryGetComponent<BlockComponent>(entity);
                         {
                             DX12Engine::Renderer::CulledSet::Entry e;
                             e.entity = entity;
                             e.worldBounds = worldBounds;
                             e.sceneId = sceneId;
                             buildEntries.push_back(e);
                             buildCullDistances.push_back(transform.cullDistance);
                             buildForceVisible.push_back(blockComp && blockComp->forceVisible);
                         }
                     }
                     // [Diag] 场景实体 bounds 统计（2026-08-10 阻塞排查）：Build 前遍历 buildEntries
                     // 统计世界包围盒范围 + 非有限/异常实体——定位 worldSize 推断污染源
                     // （若某实体 bounds 含 NaN/Inf/巨大值 → OctreeSystem::Build 阶段 1 推断异常
                     // → InsertEntry 天文循环卡死根因）。节流 60 次。
                     {
                         static uint32_t s_entStatsFrame = 0;
                         if ((++s_entStatsFrame % 60) == 1) {
                             float bMinX = 1e30f, bMaxX = -1e30f, bMinY = 1e30f, bMaxY = -1e30f, bMinZ = 1e30f,
                                   bMaxZ = -1e30f;
                             uint32_t nonFinite = 0;
                             uint64_t maxAbsEntity = 0;
                             float maxAbs = 0.0f;
                             for (const auto &be : buildEntries) {
                                 const auto &wb = be.worldBounds;
                                 if (!std::isfinite(wb.min.x) || !std::isfinite(wb.max.x) || !std::isfinite(wb.min.y) ||
                                     !std::isfinite(wb.max.y) || !std::isfinite(wb.min.z) || !std::isfinite(wb.max.z)) {
                                     ++nonFinite;
                                     continue;
                                 }
                                 bMinX = (std::min)(bMinX, wb.min.x);
                                 bMaxX = (std::max)(bMaxX, wb.max.x);
                                 bMinY = (std::min)(bMinY, wb.min.y);
                                 bMaxY = (std::max)(bMaxY, wb.max.y);
                                 bMinZ = (std::min)(bMinZ, wb.min.z);
                                 bMaxZ = (std::max)(bMaxZ, wb.max.z);
                                 const float ea =
                                     (std::max)({std::abs(wb.min.x), std::abs(wb.max.x), std::abs(wb.min.y),
                                                 std::abs(wb.max.y), std::abs(wb.min.z), std::abs(wb.max.z)});
                                 if (ea > maxAbs) {
                                     maxAbs = ea;
                                     maxAbsEntity = static_cast<uint64_t>(be.entity);
                                 }
                             }
                             m_context->Logging->Info(
                                 "[OctreeSystem][Diag] EntBounds: entries={} nonFinite={} bounds=({:.1f},{:.1f},{:.1f})"
                                 "~({:.1f},{:.1f},{:.1f}) maxAbs={:.1f} entity={}",
                                 static_cast<int>(buildEntries.size()), nonFinite, bMinX, bMinY, bMinZ, bMaxX, bMaxY,
                                 bMaxZ, maxAbs, maxAbsEntity);
                         }
                     }
                     // 静态轨批量构建（两阶段：预计算覆盖 + 批量入格，O(N) 零扩容）→ Build 后补录剔除元数据
                     octree.Build(buildEntries);
                     for (size_t i = 0; i < buildEntries.size(); ++i)
                         octree.SetEntityCullData(buildEntries[i], buildCullDistances[i], buildForceVisible[i]);
                     octree.ClearDirty(); // 重建完成，清除脏标记
                     // [Diag] 阶段边界（2026-08-10 阻塞定位）：Build 完成 → 下一阶段（QueryFrustum）。
                     // 若此日志出现后无 QueryStart → 卡死在 SetEntityCullData/ClearDirty 段。
                     m_context->Logging->Info("[OctreeSystem][Diag] BuildDone: entries={}",
                                              static_cast<int>(buildEntries.size()));
                 }

                 // 2. 视锥查询 → 候选集（八叉树粗筛，Builder 分发用：§4.1d Builder 内部再精筛）
                 //    标准化缓存（大型引擎：UE primitive visibility 缓存同思路）：
                 //    相机/视锥静止（ViewProj 未变）→ 静态场景剔除结果不变 → 复用上次 coarse，跳过每帧查询
                 {
                     // [Diag] 阶段边界（2026-08-10 阻塞定位，卡死排查已完成——2026-08-10 清理：
                     // 每帧 QueryStart 日志刷屏已移除，保留注释说明）
                     // 若 BuildDone 后无查询 → 卡死在 BuildDone 与查询之间；
                     // 若查询后无 CullDone → 卡死在查询/剔除计算。
                     // 2026-08-14 多视锥粗筛（S7_ShadowCulling.md §3.5）：每帧注入
                     // 主视锥（key=0）+ 光源视锥（key=1，方向光 LightViewProj → Frustum）——
                     // 剔除层缓存视锥，并行块/串行查询遍历全部视锥 → 大一统候选集（主 ∪ 光源）。
                     // 视锥每帧可能变（光源方向/相机移动）→ SetFrustum 覆盖更新（§3.5.4）。
                     static DirectX::XMMATRIX s_lastViewProj = DirectX::XMMatrixIdentity();
                     static DirectX::XMFLOAT4X4 s_lastLightViewProj{}; // 光源视锥矩阵（XMFLOAT4X4，与 lightVp 同型）
                     static bool s_hasLast = false;
                     // 2026-12-03：是否曾成功注册过光源视锥（用于抑制阴影闪烁，与主相机的 s_hasLast 相互独立）
                     static bool s_hasLastLight = false;
                     bool cameraMoved = true;
                     auto &cullingLayer = CullingLayer::CullingLayer::GetInstance();
                     DirectX::XMFLOAT4X4 lightVp{};
                     {
                         // 方向光视锥注入（key=1；矩阵全零 = 无有效光源视锥 → 清除）
                         auto &lightMgr = DX12Engine::Renderer::LightManager::GetInstance();
                         const auto &dirVp = lightMgr.GetDirShadowLightViewProj();
                         const bool lightValid = !(dirVp._11 == 0.0f && dirVp._22 == 0.0f && dirVp._33 == 0.0f);
                         if (lightValid) {
                             DX12Engine::Renderer::Frustum lightFrustum;
                             DX12Engine::Renderer::FrustumUtils::BuildFromMatrix(lightFrustum,
                                                                                 DirectX::XMLoadFloat4x4(&dirVp));
                             cullingLayer.SpatialIndex().SetFrustum(1, lightFrustum);
                             // 2026-12-02 M2 多视口层（本处登记；每视口缓冲地址由 builder 写入 ViewRegistry，剔除层按视口取用）：
                             //   key=1 即 viewIndex=1（viewBit = 1<<1），与 SpatialHashGrid 的分配同源。
                             {
                                 DX12Engine::ViewLayer::ViewDesc shadowView{};
                                 shadowView.role = DX12Engine::ViewLayer::ViewRole::Shadow;
                                 shadowView.key = 1;
                                 shadowView.hzbChainId = 0xFFFFFFFFu; // 阴影无视口 HZB（cullTask=1 走精简路径）
                                 shadowView.hzbSlice = 0xFFFFFFFFu;
                                 shadowView.lightIndex = 0;
                                 DX12Engine::ViewLayer::ViewRegistry::GetInstance().RegisterView(shadowView);
                                 // 阶段 A：kShadowViewEnabled=false → 阴影视口不活跃 → 调度循环只跑 view0，
                                 // 阴影 pass 因 WasFrameWritten(1)=false 自动不绘制（不读未写入缓冲）。
                                 DX12Engine::ViewLayer::ViewRegistry::GetInstance().SetActive(
                                     1, DX12Engine::ViewLayer::kShadowViewEnabled);
                             }
                             lightVp = dirVp;
                             s_hasLastLight = true;
                         } else if (s_hasLastLight) {
                             // 2026-12-03 修复（City 阴影闪烁）：瞬时不有效（阴影矩阵/资源重建中）时
                             //   **保留上一帧已注册的光源视锥**，不 Clear/Unregister ——
                             //   否则本帧 WasFrameWritten(1) 为假 → 阴影 pass 不画 → 明暗逐帧跳变（闪烁）。
                             static bool s_transientWarned = false;
                             if (!s_transientWarned && m_context->Logging) {
                                 s_transientWarned = true;
                                 m_context->Logging->Warn(
                                     "[OctreeCulling] 光源视锥矩阵暂不有效 → 沿用上一帧视锥（避免阴影闪烁）");
                             }
                         } else {
                             cullingLayer.ClearFrustum(1);
                             // 与登记配对：**从未**有过有效光源视锥时才注销阴影视口
                             DX12Engine::ViewLayer::ViewRegistry::GetInstance().UnregisterView(1);
                         }
                     }
                     if (m_context->CameraMgr) {
                         const auto &mainCam = m_context->CameraMgr->GetMainCamera();
                         // 主视锥注入（key=0）：必须排在后面 QueryAllFrustums 之前。
                         // 2026-11-01 恢复：此前该调用被注释，主视口视锥从未注册，粗筛与 GPU 剔除
                         // 都拿不到主视口视锥。用主相机的衍生视图（预测相机）做剔除保守化。
                         // 2026-11-02 恢复 HZB 遮挡剔除接线：此前视锥的 hzbIndex 恒为 0xFFFFFFFF
                         // （无 HZB 语义），阶段一 CS 因此永远跳过 HZBOcclusionTest。
                         // Slice = 视口索引（当前 HZB 为 1 Slice = 主视口 → 0）；
                         // HZB 未初始化时仍传 0xFFFFFFFF → 安全降级为「只做视锥剔除」。
                         // 时序：RenderPhase::Dispatch（本 dispatch）早于 HZB_Build，因此消费的是
                         // 【上一帧】Opaque 深度构建的 HZB；首帧/重建时 HZB 被清为远值 1.0，不会误剔。
                         auto &hzbMgr = DX12Engine::Renderer::HzbManager::GetInstance();
                         const bool hzbReady = hzbMgr.IsInitialized() && hzbMgr.GetMipCount() > 0;
                         cullingLayer.SetFrustum(
                             0, m_context->CameraMgr->GetPredictedCamera(m_context->MainTimer->GetDeltaTime()),
                             hzbReady ? 0u : 0xFFFFFFFFu, hzbReady ? hzbMgr.GetMipCount() : 0u);

                         // 2026-12-02 M2 多视口层（本处登记；每视口缓冲地址由 builder 写入 ViewRegistry，剔除层按视口取用）：
                         //   key=0 → viewIndex=0、viewBit=1；HZB 元数据与上方 SetFrustum 同源，
                         //   供 HzbManager 侧"上层填表"（sliceCount/depthSourceId）与消费端查询使用。
                         {
                             DX12Engine::ViewLayer::ViewDesc mainView{};
                             mainView.role = DX12Engine::ViewLayer::ViewRole::Main;
                             mainView.key = 0;
                             mainView.hzbChainId = 0xFFFFFFFFu; // 链由 HzbManager 内部管理；此处仅登记可用性
                             mainView.hzbSlice = hzbReady ? 0u : 0xFFFFFFFFu;
                             mainView.depthSourceId = 0; // 主深度源
                             DX12Engine::ViewLayer::ViewRegistry::GetInstance().RegisterView(mainView);
                         }

                         if (s_hasLast) {
                             DirectX::XMFLOAT4X4 a{}, b{};
                             DirectX::XMStoreFloat4x4(&a, s_lastViewProj);
                             DirectX::XMStoreFloat4x4(&b, mainCam.ViewProjMatrix);
                             float diff = 0.0f;
                             for (int i = 0; i < 16; ++i)
                                 diff += (std::abs)(a.m[i / 4][i % 4] - b.m[i / 4][i % 4]);
                             cameraMoved = diff > 1e-3f;
                             // 光源视锥变化也触发重建（§3.5.4：光源方向/正交盒变化 → 候选集变）
                             if (!cameraMoved) {
                                 DirectX::XMFLOAT4X4 la = s_lastLightViewProj;
                                 DirectX::XMFLOAT4X4 lb = lightVp;
                                 float ldiff = 0.0f;
                                 for (int i = 0; i < 16; ++i)
                                     ldiff += (std::abs)(la.m[i / 4][i % 4] - lb.m[i / 4][i % 4]);
                                 cameraMoved = ldiff > 1e-3f;
                             }
                         }
                         // 相机/光源移动 → 置标志（串行 QueryAllFrustums 粗筛；静止跳过查询复用 coarse）
                         m_cameraMoved = cameraMoved;
                         if (cameraMoved) {
                             m_octreeCoarse.Clear();
                             // 2026-08-18 无桶迁移：旧 chunk 并行粗筛（m_octreeChunkCoarse/m_cullChunkCount/
                             // kCullChunks）成员已删——恢复串行 QueryAllFrustums（粗筛候选集消费者唯一 =
                             // Editor 自持 m_octreeCoarse，CullingLayer.h 注释 2026-08-17）
                             cullingLayer.SpatialIndex().QueryAllFrustums(m_octreeCoarse, mainCam.Position);
                             s_lastViewProj = mainCam.ViewProjMatrix;
                             s_lastLightViewProj = lightVp;
                             s_hasLast = true;
                             // [CullDiag] 相机/光源移动 → coarse 清空重建（节流打印，验证重建链每帧触发）
                             static uint32_t s_diagFrame = 0;
                             if ((++s_diagFrame % 120) == 1 && m_context->Logging) {
                                 m_context->Logging->Info("[CullDiag] camera moved: coarse cleared, entries={}",
                                                          static_cast<int>(m_octreeCoarse.Size()));
                             }
                         }
                     } else {
                         // 无相机管理器：遍历全部缓存视锥查询（含光源视锥；主视锥缺失时仅光源）
                         m_octreeCoarse.Clear();
                         cullingLayer.SpatialIndex().QueryAllFrustums(m_octreeCoarse,
                                                                      DirectX::XMFLOAT3{0.0f, 0.0f, 0.0f});
                     }
                 }

                 // 3. 精确剔除 + 场景过滤 → 可见集（Raycaster/拾取用）
                 uint64_t activeSceneId = 0;
                 // TODO: 从 EditorSceneManager 获取当前活跃 sceneId
                 //  cullingSys.Cull(m_octreeCoarse, activeSceneId, m_octreeCandidates);
             },
         .phase = TaskPhase::PreCulling,
         .threadType = ThreadType::Worker,
         .alwaysRun = true});
}
