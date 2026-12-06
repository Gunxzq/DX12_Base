#include "Editors/CharacterEditor/CharacterEditor.h"

// ============================================================================
// CharacterEditor 的实现（2026-12-05「谁请求谁处理」归位后）
//
// 本文件现在承担角色的三段完整链路：
//   ① `.character` 的 **parse/build handler**（注册进 `DocumentOpenService`）
//   ② **构造完成事件**的处理（自己注册 system，按负载 genType 过滤）
//   ③ **装配**（本类 `Construct`，消费者处实现）+ 默认方向光 + 回报归属
// 原先这些分散在 `EditorDocumentManager`（①②的旧版）与 `SceneEditor` 的 sink（②的旧版）里。
// ============================================================================

#include "Asset/IO/Loader/CharacterLoader.h" // Resource::ParseCharacterFile / CharacterParseResult
#include "Boot/GameContext.h"
#include "Document/DocumentOpenService.h"   // RegisterDocumentHandlers / SessionHandler / SessionKind
#include "Document/EditorDocumentManager.h" // 会话查询（FindMutable）/ 剪辑切换
#include "Document/EditorSession.h"
#include "Config/EditorStrings.h"
#include "Core/SharedDataStore/SharedDataStore.h" // 产物取用
#include "ECS/Core/Components/Light.h"          // 默认方向光（"该 World 的策略"）
#include "ECS/Core/Components/Name.h"           // NameComponent + NextPersistentId
#include "ECS/Core/Components/Transform.h"      // TransformComponent（灯朝向）
#include "ECS/Core/Registry.h"
#include "Event/EventRegistry.h"    // GeneratorTaskCompleteEvent 的事件类型枚举 / 名称表
#include "Event/EventTypes.h"       // GeneratorTaskCompleteEvent **结构体**（StaticTypeHash 在这里）
#include "Framework/SystemRegistry.h" // SystemRegistry::Register
#include "Renderer/PipelineLayer/RenderSlotCache.h"
#include "Resource/Manager/AnimationManager.h"
#include "Resource/Manager/SkeletonManager.h" // SkeletonData（骨骼层级/父索引）
// ── 装配实现（原 `Scene/CharacterAssembler.cpp`，2026-12-05 并入本编辑器）所需 include ──
#include "ECS/Core/Components/Animation.h"            // SkinnedComponent
#include "ECS/Core/Components/Render.h"               // MeshComponent / RenderSlotComponent
#include "Renderer/Core/LODSystem.h"                  // LODMesh / RegisterLODMesh
#include "Logger/Logger.h"                            // log->Debug/Warn/Info（装配实现直接用）
#include "Resource/Material/MaterialManager.h"        // GetMaterial（shader 名 → ShaderType）
#include "Resource/Material/MaterialResource.h"       // MaterialData（完整类型）
#include "Renderer/PipelineLayer/ShaderRoute.h"       // ShaderType / ParseShaderType
#include "Resource/Geometry/GeometryBase.h"           // SubMeshInfo
#include "Resource/Manager/GeometryResourceManager.h" // Retain / GetBounds / GetSubMeshInfo
#include "Asset/IO/Loader/AnimLoader.h"      // LoadAnimationFile：路径 → 剪辑值
#include "Asset/IO/Loader/SkeletonLoader.h"  // LoadSkeletonFile：路径 → 骨架值
#include "Resource/Struct/GeometryHandle.h"           // GeometryHandle（IsValid / index）
#include <string>
#include <utility>
#include <vector>
#include "Renderer/World/Construct/ConstructData.h"
#include "Renderer/World/Construct/Assembler/CharacterAssembler.h" // CORE 装配器（产物 → ECS）
#include "Renderer/World/Construct/TaskOrchestrator/CharacterTaskOrchestrator.h" // CharacterComposeOptions / Build / GENERATOR_TYPE_*
#include "Renderer/World/WorldController.h"              // 会话自己的 SceneManager → GetRegistry
#include "ThirdParty/imgui/imgui.h"
#include "Widgets/PropertyGrid.h" // 资产卡的 ECS 组件卡（角色编辑器可编辑全部组件）
#include <DirectXMath.h>
#include <fstream>

// `SystemRegistry` / `TaskPhase` / `ThreadType` / `MessageContext` 均在 `DX12Engine::Scheduler`
//   （`Framework/SystemTypes.h` / `SystemRegistry.h`）；与 SceneEditor.cpp 同一写法。
using namespace DX12Engine::Scheduler;

void CharacterEditor::Initialize(DX12Engine::Boot::GameContext *context) { m_context = context; }

// ========================================================================
// ① 文档 handler：`.character` 的两段式（parse → build）
// ========================================================================

void CharacterEditor::RegisterDocumentHandlers(EditorDocs::DocumentOpenService &service) {
    service.RegisterHandler(
        ".character", EditorDocs::SessionKind::CharacterPreview,
        [this](EditorDocs::EditorSession &session) { return ParseCharacterSession(session); },
        [this](EditorDocs::EditorSession &session) { return BuildCharacterSession(session); });
}

/// 阶段 1 —— 解析 .character：依赖清单 / 剪辑表 / 骨架剪辑句柄；不建 GPU 资源、不提交构建
bool CharacterEditor::ParseCharacterSession(EditorDocs::EditorSession &session) {
    if (!m_context)
        return false;

    DX12Engine::Resource::CharacterDescription parsed;
    std::string parseError;
    if (!DX12Engine::Resource::ParseCharacterFile(session.path, parsed, parseError)) {
        if (m_context->Logging)
            m_context->Logging->Warn("[CharacterEditor] .character 解析失败: {} ({})", session.path, parseError);
        return false;
    }

    session.kind = EditorDocs::SessionKind::CharacterPreview;
    session.asset.defaultClipName = parsed.defaultClip;

    // 依赖清单从描述派生（`CharacterDescription` 是 v4 平表：meshes / skeletons / materials / clips）
    const std::string meshPath = parsed.meshes.empty() ? std::string{} : parsed.meshes.front();
    if (parsed.IsSkinned() && parsed.skeletonIndex < parsed.skeletons.size())
        session.asset.skeletonPath = parsed.skeletons[parsed.skeletonIndex];
    for (const auto &mat : parsed.materials) {
        if (!mat.sourcePath.empty())
            session.asset.materialPaths.push_back(mat.sourcePath);
    }
    for (const auto &clip : parsed.clips) {
        session.asset.clipNames.push_back(clip.name);
        session.asset.clipPaths.push_back(clip.sourcePath);
    }
    if (!session.asset.clipPaths.empty()) {
        size_t idx = 0;
        if (!parsed.defaultClip.empty()) {
            for (size_t i = 0; i < session.asset.clipNames.size(); ++i) {
                if (session.asset.clipNames[i] == parsed.defaultClip) {
                    idx = i;
                    break;
                }
            }
        }
        session.asset.clipPath = session.asset.clipPaths[idx];
    }

    // 骨架 + 剪辑（同步：资产层解析成**值** → Manager 只注册；2026-12-06 起 LoadFromJSON 退役）
    if (!session.asset.skeletonPath.empty() && m_context->SkeletonMgr) {
        DX12Engine::Resource::SkeletonData skelData;
        std::string skelError;
        if (DX12Engine::Resource::LoadSkeletonFile(session.asset.skeletonPath, skelData, skelError)) {
            session.asset.skeleton = m_context->SkeletonMgr->RegisterSkeleton(skelData);
        } else if (m_context->Logging) {
            m_context->Logging->Warn("[CharacterEditor] 骨架解析失败 '{}': {}", session.asset.skeletonPath, skelError);
        }
    }
    if (session.asset.skeleton.IsValid() && !session.asset.clipPath.empty() && m_context->AnimationMgr) {
        if (const auto *skel = m_context->SkeletonMgr->GetSkeleton(session.asset.skeleton)) {
            DX12Engine::Resource::AnimationClip clipData;
            std::string clipError;
            if (DX12Engine::Resource::LoadAnimationFile(session.asset.clipPath, skel->BoneNames, clipData, clipError)) {
                session.asset.defaultClip = m_context->AnimationMgr->RegisterClip(clipData);
            } else if (m_context->Logging) {
                m_context->Logging->Warn("[CharacterEditor] 剪辑解析失败 '{}': {}", session.asset.clipPath, clipError);
            }
        }
    }

    // 解析产物落在会话上（C3 两段式）：build 阶段直接复用，**不再二次解析**
    session.asset.parsed = std::make_shared<DX12Engine::Resource::CharacterDescription>(parsed);

    if (m_context->Logging) {
        m_context->Logging->Info("[CharacterEditor][Parse] ok: deps={} mesh='{}' skeleton='{}' clip='{}' clipCount={} "
                                 "materialCount={}",
                                 parsed.meshes.size() + parsed.skeletons.size() + parsed.materials.size() +
                                     parsed.clips.size(), meshPath, session.asset.skeletonPath,
                                 session.asset.clipPath, session.asset.clipNames.size(),
                                 session.asset.materialPaths.size());
    }
    return true;
}

/// 阶段 2 —— 提交角色构建（per-request 编排器 + 登记表，FStreamableHandle 模式）
bool CharacterEditor::BuildCharacterSession(EditorDocs::EditorSession &session) {
    if (!m_context || !session.asset.parsed)
        return false;

    const uint64_t sessionId = session.id;
    const uint32_t epoch = ++session.buildEpoch; // 同一会话重开：旧 epoch 的产物会被丢弃
    session.asset.materialHandles.resize(session.asset.materialPaths.size());

    // 按请求创建任务对象：状态天然隔离，多个角色会话可并发构建
    auto task = std::make_shared<DX12Engine::Construct::CharacterTaskOrchestrator>();
    m_pendingBuilds[sessionId] = PendingBuild{task, epoch};

    // 编排器只吃「描述 + 归属会话」：名称/起始剪辑在解析阶段已并入描述
    const bool submitted = task->Load(*session.asset.parsed, m_context,
                                     DX12Engine::Resource::HeapTag::EditorViewport, sessionId,
                                       [this, sessionId, epoch](bool success) {
                                           if (success)
                                               return; // 产物会经事件到达（OnConstructComplete）
                                           if (auto *s = m_docMgr ? m_docMgr->FindMutable(sessionId) : nullptr)
                                               s->openState = EditorDocs::EditorSession::OpenState::Failed;
                                           m_pendingBuilds.erase(sessionId);
                                           if (m_context && m_context->Logging)
                                               m_context->Logging->Warn(
                                                   "[CharacterEditor] 角色构建未成功（session={} epoch={}）→ 已摘出登记表",
                                                   sessionId, epoch);
                                       });

    if (!submitted) {
        m_pendingBuilds.erase(sessionId);
        if (m_context->Logging)
            m_context->Logging->Warn("[CharacterEditor] 角色构建提交被拒（{}），会话保留但无实体", session.path);
        return false;
    }

    session.loading = true;
    session.openState = EditorDocs::EditorSession::OpenState::Opening; // 在途：重复打开会被忽略
    if (m_context->Logging)
        m_context->Logging->Info("[CharacterEditor] 角色构建已提交: {} (session={} epoch={} materials={} clip='{}')",
                                 session.path, sessionId, epoch, session.asset.materialPaths.size(),
                                 session.asset.defaultClipName);
    return true;
}

// ========================================================================
// ② 构造完成事件：本类自己的 system 订阅
// ========================================================================

void CharacterEditor::RegisterConstructSystem() {
    if (!m_context)
        return;

    SystemRegistry::Register(
        {.name = "EditorCharacterConstructSystem",
         .func = [this](const MessageContext &ctx) { OnConstructComplete(ctx.payload); },
         .phase = TaskPhase::EarlyUpdate,
         .threadType = ThreadType::Main,
         .interestedMessages = {DX12Engine::Event::GeneratorTaskCompleteEvent::StaticTypeHash}});
}

/// payload：高位 = 生成器类型，低位 = 票号。只有**角色**这一种负载由本类处理。
bool CharacterEditor::OnConstructComplete(uint64_t payload) {
    const uint32_t genType = static_cast<uint32_t>((payload >> 32) & 0xFFFFFFFF);
    const uint32_t ticket = static_cast<uint32_t>(payload & 0xFFFFFFFF);
    if (genType != DX12Engine::Construct::GENERATOR_TYPE_CHARACTER_CONSTRUCTOR)
        return false; // 不是角色的负载 → 静默交给别的消费方

    const std::string storeKey = DX12Engine::Construct::MakeConstructKey(genType, ticket);
    auto &store = DX12Engine::Core::SharedDataStore::GetInstance();
    auto data = store.GetTypedData<DX12Engine::Construct::CharacterConstructData>(storeKey);
    if (!data) {
        if (m_context && m_context->Logging)
            m_context->Logging->Error("[CharacterEditor] 角色产物未找到: key={}", storeKey);
        return false;
    }

    // 自校验（C1）：产物自带 genType，防止 key 撞车时静默取到别类生成器的数据
    if (data->id.genType != genType) {
        if (m_context && m_context->Logging)
            m_context->Logging->Error("[CharacterEditor] 产物类型不匹配（key={} 期望={} 实际={}）→ 丢弃", storeKey,
                                      genType, data->id.genType);
        store.RemoveTypedData(storeKey);
        return false;
    }

    // 登记表 + epoch 校验：不是本类发起的、或会话已关闭/已被新构建取代 → 丢弃
    auto it = m_pendingBuilds.find(data->id.ownerSessionId);
    if (it == m_pendingBuilds.end()) {
        if (m_context && m_context->Logging)
            m_context->Logging->Warn("[CharacterEditor] 产物无对应登记（session={}）→ 丢弃（已取消或非本类发起）",
                                     data->id.ownerSessionId);
        if (auto *s = m_docMgr ? m_docMgr->FindMutable(data->id.ownerSessionId) : nullptr)
            s->openState = EditorDocs::EditorSession::OpenState::Failed;
        store.RemoveTypedData(storeKey);
        return false;
    }
    EditorDocs::EditorSession *session = m_docMgr ? m_docMgr->FindMutable(data->id.ownerSessionId) : nullptr;
    if (!session || session->buildEpoch != it->second.epoch) {
        if (m_context && m_context->Logging)
            m_context->Logging->Warn("[CharacterEditor] 会话已关闭或被新构建取代（session={}）→ 丢弃迟到产物",
                                     data->id.ownerSessionId);
        m_pendingBuilds.erase(it);
        store.RemoveTypedData(storeKey);
        return false;
    }

    const bool ok = OnConstructReady(*data);

    const uint64_t sessionId = session->id;
    const std::string displayName = session->displayName;
    session->loading = false;
    session->openState =
        ok ? EditorDocs::EditorSession::OpenState::Ready : EditorDocs::EditorSession::OpenState::Failed;

    if (m_docMgr && !ok) {
        // 失败：登记 UI 提示 + **销毁失败会话的数据**（Tab 一并消失，视口留在原会话）。
        //   [状态注记] 2026-12-05 的"延迟激活 / 就绪后自动切 Tab"已回退：**成功路径不再激活任何会话**，
        //   实体建好后留在该会话自己的 World 里，用户点它的 Tab 才切换过去。
        m_docMgr->NotifySessionFailed(sessionId, displayName);
        m_docMgr->EraseSession(sessionId);
        session = nullptr; // 指针已悬空：下面不得再访问会话字段
    }

    m_pendingBuilds.erase(it);
    store.RemoveTypedData(storeKey);
    return ok;
}

// ========================================================================
// ③ 装配：本类的 Construct 实现 + 默认方向光 + 回报归属
// ========================================================================

bool CharacterEditor::OnConstructReady(const DX12Engine::Construct::CharacterConstructData &data) {
    if (!m_context)
        return false;

    // W1：必须落到**该会话自己的** SceneManager —— 构建是异步的，事件到达时用户可能已切走。
    //   解析失败即丢弃：**不回退全局**（全局指向"当前活跃会话"，回退就会把实体建进别人的 World）。
    DX12Engine::World::WorldController *mgr = m_resolveSceneMgr ? m_resolveSceneMgr(data.id.ownerSessionId) : nullptr;
    if (!mgr) {
        if (m_context->Logging)
            m_context->Logging->Error("[CharacterEditor] 解析不到会话的 SceneManager（session={}，角色='{}'）→ 丢弃",
                                      data.id.ownerSessionId, data.id.name);
        return false;
    }
    auto *registry = mgr->GetRegistry();
    if (!registry) {
        if (m_context->Logging)
            m_context->Logging->Error("[CharacterEditor] 会话 registry 为空（session={}）→ 丢弃", data.id.ownerSessionId);
        return false;
    }

    // 装配：本编辑器自己的实现（不借用场景装配 / 不碰场景环境）
    std::vector<DX12Engine::ECS::Entity> built = Construct(data, registry, m_context);

    // 默认方向光（灯是"该 World 的策略"，不是会话属性）—— 角色与预览共用同一助手
    EnsureDefaultDirectionalLight(registry, data.id.ownerSessionId, built);

    if (m_context->RenderSlotCache)
        m_context->RenderSlotCache->MarkDirty();
    if (m_context->Logging)
        m_context->Logging->Info("[CharacterEditor] 角色装配完成: ownerSession={} entities={} genType={}",
                                 data.id.ownerSessionId, built.size(), data.id.genType);

    if (m_onEntitiesBuilt)
        m_onEntitiesBuilt(data.id.ownerSessionId, built);

    return !built.empty();
}

// ========================================================================
// 默认方向光助手（角色 / 预览共用）
//   光源的唯一数据源是 ECS：Editor.cpp 每帧 view<LightComponent, TransformComponent>() 收集后写进
//   LightManager（ResetLightData → SetDirectionalLight）。所以必须**建实体**；
//   直接调 SetDirectionalLight 会被下一帧 ResetLightData 清掉，且属性卡看不到、无法编辑。
//   三条硬约束：
//     ① 必须建在**该会话自己的** Registry 里 —— 采集是全局 view<LightComponent, TransformComponent>()，
//        跨会话隔离靠"每会话一个 World"，不再靠实体级 sceneId 标签；
//     ② 必须并入 built —— 否则关会话只卸载主体，灯会留在世界里越积越多；
//     ③ castShadow = 0 —— Preview 上下文 shadowsEnabled=false，开了也产不出阴影。
//   世界已有方向光时不再建（方向光在 LightManager 是单槽位**覆盖写**，后建会顶掉原有的）。
// ========================================================================
void CharacterEditor::EnsureDefaultDirectionalLight(DX12Engine::ECS::Registry *registry, uint64_t ownerSessionId,
                                                    std::vector<DX12Engine::ECS::Entity> &built) {
    if (!registry)
        return;

    bool hasLight = false;
    for (auto e : built) {
        if (registry->TryGetComponent<DX12Engine::ECS::LightComponent>(e)) {
            hasLight = true;
            break;
        }
    }

    bool sceneHasDirectional = false;
    {
        auto lightView = registry->view<DX12Engine::ECS::LightComponent, DX12Engine::ECS::TransformComponent>();
        for (auto e : lightView) {
            // 每会话一个 World：本 Registry 里的灯都属于该会话，无需再按场景标签过滤
            if (lightView.get<DX12Engine::ECS::LightComponent>(e).type < 0.5f) { // 0 = Directional
                sceneHasDirectional = true;
                break;
            }
        }
    }

    if (!hasLight && !sceneHasDirectional) {
        const DX12Engine::ECS::Entity lightEntity = registry->CreateEntity();

        // 方向光朝向 = rotation 旋转 forward(0,0,1)（与 Editor.cpp 的采集口径一致）：
        //   俯角 45°、偏航 -30° → 方向 ≈ (-0.35, -0.71, 0.61)，从左上前方打下来
        DX12Engine::ECS::TransformComponent lightTransform;
        DirectX::XMStoreFloat4(&lightTransform.rotation,
                               DirectX::XMQuaternionRotationRollPitchYaw(
                                   DirectX::XMConvertToRadians(45.0f), DirectX::XMConvertToRadians(-30.0f), 0.0f));
        registry->AddComponent<DX12Engine::ECS::TransformComponent>(lightEntity, lightTransform);

        DX12Engine::ECS::LightComponent lightComp;
        lightComp.type = 0.0f;                           // Directional
        lightComp.strength = {1.0f, 0.97f, 0.92f, 3.0f}; // rgb = 微暖色，w = 强度（采集时 rgb×w）
        lightComp.castShadow = 0.0f;                     // Preview 上下文无阴影 pass
        registry->AddComponent<DX12Engine::ECS::LightComponent>(lightEntity, lightComp);

        DX12Engine::ECS::NameComponent lightName;
        lightName.persistentId = DX12Engine::ECS::NextPersistentId();
        lightName.name = "DefaultDirectionalLight";
        registry->AddComponent<DX12Engine::ECS::NameComponent>(lightEntity, lightName);

        built.push_back(lightEntity);
        if (m_context && m_context->Logging)
            m_context->Logging->Info("[CharacterEditor][Light] 默认方向光已创建: ownerSession={} entity={}",
                                     ownerSessionId, static_cast<uint64_t>(lightEntity));
    } else if (sceneHasDirectional && m_context && m_context->Logging) {
        m_context->Logging->Info("[CharacterEditor][Light] 世界已有方向光，跳过默认灯: ownerSession={}",
                                 ownerSessionId);
    }
}

// ========================================================================
// [2026-12-05 已拆除] 预览入口 `OnPreviewConstructReady`（genType=2）：
//   随 `AssetPreviewTaskOrchestrator` 一并删除 —— 预览涉及原子资产描述与专用装配器，待重新规划。
// ========================================================================

// ========================================================================
// IEditor · 左区（大纲）：骨骼层级
//   代码自 `OutlinerPanel::DrawBoneTree` + 匿名命名空间的 `DrawBoneNodeRecursive` 迁入（#5）；
//   选中状态 `m_selectedBoneIndex` 也随之下移到这里（原先在 OutlinerPanel）。
// ========================================================================

namespace {

// 骨骼层级递归：父索引来自 SkeletonData.BoneHierarchy
void DrawBoneNodeRecursive(const DX12Engine::Resource::SkeletonData &skel,
                           const std::vector<std::vector<uint32_t>> &children, uint32_t idx, int &selectedIndex) {
    ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_DefaultOpen;
    if (children[idx].empty())
        flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
    if (static_cast<int>(idx) == selectedIndex)
        flags |= ImGuiTreeNodeFlags_Selected;
    const bool open = ImGui::TreeNodeEx(reinterpret_cast<void *>(static_cast<intptr_t>(idx + 1)), flags, "%s",
                                        skel.BoneNames[idx].c_str());
    if (ImGui::IsItemClicked())
        selectedIndex = static_cast<int>(idx);
    if (open && !children[idx].empty()) {
        for (uint32_t c : children[idx])
            DrawBoneNodeRecursive(skel, children, c, selectedIndex);
        ImGui::TreePop();
    }
}

} // namespace

void CharacterEditor::FillOutline(OutlineModel &model) {
    const EditorDocs::EditorSession *doc = model.session;
    if (!doc || !m_context || !m_context->SkeletonMgr)
        return;

    // 标题（原容器里"容器化 P2"那段一并迁入）
    ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.4f, 1.0f), "%s",
                       EditorStrings::Get("outliner.skeleton_hierarchy", "Skeleton Hierarchy"));
    ImGui::TextDisabled("%s", doc->displayName.c_str());
    ImGui::Separator();

    const auto *skel = m_context->SkeletonMgr->GetSkeleton(doc->asset.skeleton);
    if (!skel || skel->BoneCount() == 0) {
        ImGui::TextDisabled("%s", EditorStrings::Get("outliner.skeleton_not_ready", "Skeleton not ready"));
        model.handled = true; // 已接管：容器不再画实体树
        return;
    }

    const uint32_t boneCount = skel->BoneCount();
    std::vector<std::vector<uint32_t>> children(boneCount);
    uint32_t root = 0;
    for (uint32_t i = 0; i < boneCount; ++i) {
        const int parent = skel->BoneHierarchy[i];
        if (parent >= 0 && static_cast<uint32_t>(parent) < boneCount)
            children[static_cast<size_t>(parent)].push_back(i);
        else
            root = i;
    }
    DrawBoneNodeRecursive(*skel, children, root, m_selectedBoneIndex);
    model.handled = true;
}

// ========================================================================
// IEditor · 右区（属性卡）：资产卡
//   代码自 `EditorLayout::DrawProperties` 的 CharacterPreview 分支迁入（#5）。
//   与原先的差别：选中骨骼改用本类自己的 `m_selectedBoneIndex`（不再经容器回调）。
// ========================================================================

void CharacterEditor::FillProperties(PropertiesModel &model) {
    const EditorDocs::EditorSession *doc = model.session;
    if (!doc || !m_context)
        return;

    ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.4f, 1.0f), "%s", doc->displayName.c_str());
    ImGui::TextDisabled("%s", doc->path.c_str());
    ImGui::Separator();

    const DX12Engine::Resource::SkeletonData *skel = nullptr;
    if (m_context->SkeletonMgr && doc->asset.skeleton.IsValid())
        skel = m_context->SkeletonMgr->GetSkeleton(doc->asset.skeleton);
    if (skel)
        ImGui::Text("Bones: %u", skel->BoneCount());
    else
        ImGui::TextDisabled("%s", EditorStrings::Get("properties.asset.skeleton_pending", "Skeleton not ready"));
    ImGui::Text("Material slots: %zu", doc->asset.materialPaths.size());

    // 预览实体的播放状态（直接读写 ECS，改动即时生效）
    DX12Engine::ECS::SkinnedComponent *skinned = nullptr;
    if (m_context->SceneMgr && doc->asset.previewEntity != 0) {
        if (auto *registry = m_context->SceneMgr->GetRegistry())
            skinned = registry->TryGetComponent<DX12Engine::ECS::SkinnedComponent>(
                static_cast<DX12Engine::ECS::Entity>(doc->asset.previewEntity));
    }

    ImGui::Separator();
    // 剪辑下拉：切换走 DocumentManager::SelectClip（加载 .anim 并写回预览实体）
    int current = 0;
    for (size_t i = 0; i < doc->asset.clipPaths.size(); ++i) {
        if (doc->asset.clipPaths[i] == doc->asset.clipPath) {
            current = static_cast<int>(i);
            break;
        }
    }
    std::vector<const char *> clipLabels;
    clipLabels.reserve(doc->asset.clipNames.size());
    for (const auto &n : doc->asset.clipNames)
        clipLabels.push_back(n.c_str());
    ImGui::Text("%s", EditorStrings::Get("properties.asset.clip", "Clip"));
    ImGui::SameLine(130);
    ImGui::PushItemWidth(-80.0f);
    if (!clipLabels.empty() &&
        ImGui::Combo("##AssetClip", &current, clipLabels.data(), static_cast<int>(clipLabels.size()))) {
        if (m_docMgr)
            m_docMgr->SelectClip(doc->id, static_cast<size_t>(current));
    }
    ImGui::PopItemWidth();

    if (skinned) {
        ImGui::Text("%s", EditorStrings::Get("properties.asset.play", "Play"));
        ImGui::SameLine(130);
        ImGui::Checkbox("##AssetPlaying", &skinned->playing);
        ImGui::Text("%s", EditorStrings::Get("properties.asset.speed", "Speed"));
        ImGui::SameLine(130);
        ImGui::PushItemWidth(-80.0f);
        ImGui::SliderFloat("##AssetSpeed", &skinned->playSpeed, 0.0f, 4.0f, "%.2f");
        ImGui::PopItemWidth();
        ImGui::Checkbox(EditorStrings::Get("properties.asset.loop", "Loop"), &skinned->loop);
        ImGui::Text("Time: %.3f s", skinned->timePos);
    } else {
        ImGui::TextDisabled("%s", EditorStrings::Get("properties.asset.entity_pending",
                                                     "Preview entity not ready (mesh/materials loading)"));
    }

    // 选中骨骼（层级来自本类的 FillOutline）
    if (skel && m_selectedBoneIndex >= 0 && static_cast<uint32_t>(m_selectedBoneIndex) < skel->BoneCount()) {
        ImGui::Separator();
        ImGui::Text("%s: %s", EditorStrings::Get("properties.asset.bone", "Bone"),
                    skel->BoneNames[static_cast<size_t>(m_selectedBoneIndex)].c_str());
        ImGui::Text("Parent index: %d", skel->BoneHierarchy[static_cast<size_t>(m_selectedBoneIndex)]);
    }

    // ── ECS 组件卡（用户定案：基于预览实体真实持有的组件）──
    //   角色的预览实体是普通 ECS 实体；资产卡讲"这个资产是什么"，这里讲"它在 ECS 里长什么样"。
    //   角色编辑器可编辑全部组件 → filter 传 nullptr。
    if (m_context->SceneMgr) {
        auto *entityRegistry = m_context->SceneMgr->GetRegistry();
        const auto previewEntity = static_cast<DX12Engine::ECS::Entity>(doc->asset.previewEntity);
        if (entityRegistry && doc->asset.previewEntity != 0 && entityRegistry->IsValid(previewEntity)) {
            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.7f, 0.8f, 0.9f, 1.0f), "%s",
                               EditorStrings::Get("properties.asset_ecs_components", "ECS Components"));
            EditorUI::PropertyGrid::DrawComponents(entityRegistry, previewEntity, nullptr);
        }
    }

    model.handled = true;
}

// ========================================================================
// 装配实现（原 `Scene/CharacterAssembler.cpp`，2026-12-05 并入本编辑器）
//   装配是**消费者**的行为，实现直接定义在消费者处 —— 不再有独立的 xxxxAssembler。
//   只装配角色需要的组件（与场景实体同构）：Name / Transform / Mesh / RenderSlot / Skinned；
//   不碰静态烘焙、灯/相机/物理/关系/公告牌，也不写全局渲染状态（雾/天气/HDR 归场景）。
// ========================================================================
// ========================================================================
// 装配实现（2026-12-06：装配下沉到 CORE，本编辑器只保留自身特化）
//   CORE `Construct::AssembleCharacter` 负责（无状态自由函数，产物 → ECS）：
//     Name / Transform / Mesh / RenderSlot / Skinned / 父子与挂点关系
//   编辑器保留：装配后的后处理（默认方向光、渲染槽位缓存失效、上层通知）。
// ========================================================================
std::vector<DX12Engine::ECS::Entity> CharacterEditor::Construct(const DX12Engine::Construct::CharacterConstructData &data,
                                                               DX12Engine::ECS::Registry *registry,
                                                               DX12Engine::Boot::GameContext *context) {
    if (!registry || !context) {
        if (context && context->Logging)
            context->Logging->Error("[CharacterEditor][Assemble] registry/context 为空，装配直接放弃（角色='{}'）",
                                    data.id.name);
        return {};
    }

    // PostPartFn 特化钩子：CORE 每写完一个部件回调一次。角色会话当前无需额外组件
    //   （会话隔离靠"每会话一个 World"，不靠实体级标签），保留挂载点供后续加选中态/编辑器标签。
    auto built = DX12Engine::Construct::AssembleCharacter(
        *registry, data, context,
        [](DX12Engine::ECS::Entity, const DX12Engine::Construct::CharacterPartConstructData &) {});

    if (context->RenderSlotCache)
        context->RenderSlotCache->MarkDirty(); // 新增实体 → 槽位缓存失效

    return built;
}

