#include "SceneEditor.h"
#include "Asset/IO/Loader/SceneDescription.h"
#include "Asset/IO/Loader/SceneLoader.h"
#include "Boot/GameContext.h"
#include "Core/EditorDocumentManager.h" // 文档模型（会话宿主：活跃会话 / 场景会话枚举）
#include "Core/DocumentOpenService.h"   // 统一打开入口：RegisterHandler（.scene/.json）
#include "Core/SharedDataStore/SharedDataStore.h"
#include "ECS/Core/Components/Animation.h" // SkinnedComponent（导出回写 skinned 块，2026-12-03）
#include "ECS/Core/Components/Block.h"     // BlockComponent（Phase C 区块化：集群父子关系/包围盒/强制可见）
#include "ECS/Core/Components/Camera.h"
#include "ECS/Core/Components/Light.h"
#include "ECS/Core/Components/Misc.h" // StaticComponent（静态实体烘焙）
#include "ECS/Core/Components/Name.h"
#include "ECS/Core/Components/Physics.h" // RigidBody/Collider（导出回写 physics/collider 块）
#include "ECS/Core/Components/ReflectionProbe.h"
#include "ECS/Core/Components/Relationship.h"
#include "ECS/Core/Components/Render.h"
#include "ECS/Core/Components/Tags.h"
#include "ECS/Core/Components/Transform.h"
#include "ECS/Core/Components/Water.h"
#include "ECS/Core/Registry.h"
#include "EditorStrings.h"
#include "Editors/EditorContentRouter.h" // [T3] 切换发起权归视口层：EditorUI::ActivateSession
#include "Event/EventTypes.h"
#include "Event/MessageDispatcher.h"
#include "Framework/SystemRegistry.h"
#include "Scene/CharacterTaskOrchestrator.h"    // GENERATOR_TYPE_CHARACTER_CONSTRUCTOR（C2 角色）
// 2026-08-10 清理：InstanceCullingBuffer.h/OctreeSystem.h 旧系统已删除（MarkDirty 联动改走门面）
#include "Renderer/Core/LODSystem.h"
#include "Renderer/Core/VisibleRaycaster.h" // 切换场景时重指缓存的 Registry*
#include "Renderer/CullingLayer/CullingLayer.h" // 剔除层门面（SpatialIndex().MarkDirty()——L1-b 实体 CRUD/场景切换 → 空间索引重建）
#include "Renderer/Effects/AutoExposure/AutoExposureManager.h" // 快照补全：切换 Tab 时灌自动曝光参数
#include "Renderer/Effects/Bloom/BloomManager.h"               // 快照补全：切换 Tab 时灌泛光参数
#include "Renderer/Environment/EnvironmentLayer.h"             // 大气环境层（统一入口：Fog/Weather/Water）
#include "Renderer/Environment/Fog/FogManager.h"               // 雾：完整类型（GetParams 回写用）
#include "Renderer/Environment/Water/WaterManager.h"
#include "Renderer/Environment/Weather/WeatherManager.h" // 导出场景时回写天气/雨参数（sceneEnvironment.weather）
#include "Renderer/Material/MaterialManager.h"
#include "Renderer/PipelineLayer/RenderSlotCache.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Scene/CameraManager.h"
#include "Renderer/Scene/LightManager/LightManager.h"
#include "Renderer/Scene/SkyboxManager.h"
#include "Resource/Manager/GeometryResourceManager.h"
#include "Resource/Texture/TextureManager.h"
#include "Resource/Utils/HashUtils.h"
#include "Scene/SceneTaskOrchestrator.h"
// ── 装配实现（原 `Scene/SceneAssembler.cpp`，2026-12-05 并入本编辑器）所需 include ──
#include "Asset/IO/Loader/CharacterLoader.h"     // ParseCharacterFile / CharacterParseResult（.character 展开）
#include "Common/d3dUtil.h"                      // DirectXMath 辅助
#include "Logger/Logger.h"                       // log->Debug/Warn/Info
#include "Math/BoundingVolume.h"                 // BoundingAABB / BoundingSphere（collider.fit、公告牌尺寸推导）
#include "Renderer/Material/MaterialResource.h"  // MaterialData（材质 name → shader 路由）
#include "Renderer/PipelineLayer/ShaderRoute.h"  // ShaderType / ParseShaderType
#include "Renderer/Utils/GeometryGenerator.h"    // 几何工具（宁多勿缺）
#include "Resource/AssetManager/AssetManager.h"  // AssetManager::Load / AssetResult（复合资产内部加载）
#include "Resource/Geometry/GeometryBase.h"      // SubMeshInfo
#include "Resource/Manager/AnimationManager.h"   // 剪辑加载（LoadFromJSON）
#include "Resource/Manager/SkeletonManager.h"    // 骨架加载（LoadFromJSON / GetSkeleton）
#include "Resource/Struct/GeometryHandle.h"      // GeometryHandle 完整定义（IsValid / index）
#include "ECS/World.h"                           // 会话 World（装配期按场景 World 取 Registry）
#include "ThirdParty/imgui/imgui.h"
#include <algorithm>
#include <cmath> // std::exp2（HDR 回写时从 GetHdrExposure 反推基础曝光）
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <type_traits> // std::is_same_v/decay_t（Phase C clusterBounds 用成员实际包围盒，std::visit）

using namespace DX12Engine;
using namespace DX12Engine::ECS;

using namespace DX12Engine::Event;
using namespace DX12Engine::Scheduler;

// ========================================================================
// 场景级环境参数快照 ↔ 运行时管理器（2026-12-03 B1 快照补全）
//
//   背景：FogManager / WeatherManager / DeviceContext(HDR) 都是**全局单例**，
//   代表"当前活跃 Tab"的现场；SceneSnapshot 补 fog/weather/hdr 后：
//     · 切换 Tab 前 → CaptureSceneEnv：把现场存回**旧 Tab**（否则 A 的雾/天气/HDR 会串到 B）
//     · 切换 Tab 后 → ApplySceneEnv：把**新 Tab** 的值灌回现场
//   这样"现场 = 活跃 Tab"这条不变式成立，导出（读现场）也就不会再写错场景。
// ========================================================================
namespace {

using DX12Engine::Resource::FogDesc;
using DX12Engine::Resource::HdrDesc;
using DX12Engine::Resource::WeatherDesc;

uint32_t TonemapOpFromString(const std::string &name) {
    if (name == "Reinhard")
        return 1;
    if (name == "Clamp")
        return 2;
    return 0; // ACES
}

std::string TonemapStringFromOp(uint32_t op) { return op == 1 ? "Reinhard" : (op == 2 ? "Clamp" : "ACES"); }

void ApplySceneEnv(DX12Engine::Renderer::D3D12DeviceContext *dc, const FogDesc &fd, const WeatherDesc &wd,
                   const HdrDesc &hd) {
    // ── 雾 ──
    auto &fogMgr = DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Fog();
    DX12Engine::Renderer::FogManager::Params fp = fogMgr.GetParams();
    if (fd.color.size() >= 3)
        fp.color = {fd.color[0], fd.color[1], fd.color[2]};
    fp.enabled = fd.enabled;
    fp.density = fd.density;
    fp.startDistance = fd.startDistance;
    fp.endDistance = fd.endDistance;
    fp.heightBase = fd.heightBase;
    fp.heightFalloff = fd.heightFalloff;
    fp.heightDensityScale = fd.heightDensityScale;
    fp.sunScatter = fd.sunScatter;
    fp.anisotropy = fd.anisotropy;
    fp.maxViewDistance = fd.maxViewDistance;
    fogMgr.SetParams(fp);

    // ── 天气（雨 + 湿润度）──
    auto &weather = DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Weather();
    DX12Engine::Renderer::WeatherManager::RainParams rp = weather.GetRainParams();
    rp.enabled = wd.rain.enabled;
    rp.intensity = wd.rain.intensity;
    rp.fallSpeed = wd.rain.fallSpeed;
    rp.boxHeight = wd.rain.boxHeight;
    rp.boxHalfWidth = wd.rain.boxHalfWidth;
    rp.windAngle = wd.rain.windAngle;
    rp.streakLength = wd.rain.streakLength;
    rp.streakWidth = wd.rain.streakWidth;
    rp.opacity = wd.rain.opacity;
    rp.fadeNDC = wd.rain.fadeNDC;
    weather.SetRainParams(rp);
    weather.SetWetness(wd.wetness);

    // ── HDR / 曝光 / 泛光 ──
    if (!dc)
        return;
    dc->SetHdrExposure(hd.exposure);
    dc->SetHdrEv(hd.ev);
    dc->SetHdrSaturation(hd.saturation);
    dc->SetHdrContrast(hd.contrast);
    dc->SetHdrSrgbEncode(hd.srgbEncode);
    dc->SetHdrDebugOverRange(hd.debugOverRange);
    dc->SetHdrTonemapOperator(TonemapOpFromString(hd.tonemap));

    dc->SetHdrAutoExposureEnabled(hd.autoExposure.enabled);
    dc->SetHdrAutoKey(hd.autoExposure.key);
    dc->SetHdrAutoMinScale(hd.autoExposure.minScale);
    dc->SetHdrAutoMaxScale(hd.autoExposure.maxScale);
    dc->SetHdrAutoSpeedBrighten(hd.autoExposure.speedBrighten);
    dc->SetHdrAutoSpeedDarken(hd.autoExposure.speedDarken);
    dc->SetHdrAutoDeadbandEV(hd.autoExposure.deadbandEV);
    dc->SetHdrAutoMaxStepEV(hd.autoExposure.maxStepEV);
    {
        DX12Engine::Renderer::AutoExposureManager::Params ae;
        ae.key = hd.autoExposure.key;
        ae.minScale = hd.autoExposure.minScale;
        ae.maxScale = hd.autoExposure.maxScale;
        ae.speedBrighten = hd.autoExposure.speedBrighten;
        ae.speedDarken = hd.autoExposure.speedDarken;
        ae.deadbandEV = hd.autoExposure.deadbandEV;
        ae.maxStepEV = hd.autoExposure.maxStepEV;
        DX12Engine::Renderer::AutoExposureManager::GetInstance().SetParams(ae);
    }

    dc->SetHdrBloomEnabled(hd.bloom.enabled);
    dc->SetHdrBloomThreshold(hd.bloom.threshold);
    dc->SetHdrBloomSoftKnee(hd.bloom.softKnee);
    dc->SetHdrBloomIntensity(hd.bloom.intensity);
    dc->SetHdrBloomUpsampleWeight(hd.bloom.upsampleWeight);
    {
        DX12Engine::Renderer::BloomManager::Params bp;
        bp.threshold = hd.bloom.threshold;
        bp.softKnee = hd.bloom.softKnee;
        bp.intensity = hd.bloom.intensity;
        bp.upsampleWeight = hd.bloom.upsampleWeight;
        DX12Engine::Renderer::BloomManager::GetInstance().SetParams(bp);
    }
}

void CaptureSceneEnv(DX12Engine::Renderer::D3D12DeviceContext *dc, FogDesc &fd, WeatherDesc &wd, HdrDesc &hd) {
    // ── 雾 ──
    const auto &fp = DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Fog().GetParams();
    fd.color = {fp.color.x, fp.color.y, fp.color.z};
    fd.enabled = fp.enabled;
    fd.density = fp.density;
    fd.startDistance = fp.startDistance;
    fd.endDistance = fp.endDistance;
    fd.heightBase = fp.heightBase;
    fd.heightFalloff = fp.heightFalloff;
    fd.heightDensityScale = fp.heightDensityScale;
    fd.sunScatter = fp.sunScatter;
    fd.anisotropy = fp.anisotropy;
    fd.maxViewDistance = fp.maxViewDistance;

    // ── 天气 ──
    const auto &weather = DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Weather();
    const auto &rp = weather.GetRainParams();
    wd.rain.enabled = rp.enabled;
    wd.rain.intensity = rp.intensity;
    wd.rain.fallSpeed = rp.fallSpeed;
    wd.rain.boxHeight = rp.boxHeight;
    wd.rain.boxHalfWidth = rp.boxHalfWidth;
    wd.rain.windAngle = rp.windAngle;
    wd.rain.streakLength = rp.streakLength;
    wd.rain.streakWidth = rp.streakWidth;
    wd.rain.opacity = rp.opacity;
    wd.rain.fadeNDC = rp.fadeNDC;
    wd.wetness = weather.GetWetness();

    // ── HDR ──
    if (!dc)
        return;
    const float ev = dc->GetHdrEv();
    hd.exposure = dc->GetHdrExposure() / std::exp2(ev); // GetHdrExposure 已乘 EV
    hd.ev = ev;
    hd.tonemap = TonemapStringFromOp(dc->GetHdrTonemapOperator());
    hd.saturation = dc->GetHdrSaturation();
    hd.contrast = dc->GetHdrContrast();
    hd.srgbEncode = dc->IsHdrSrgbEncode();
    hd.debugOverRange = dc->IsHdrDebugOverRange();
    hd.autoExposure.enabled = dc->IsHdrAutoExposureEnabled();
    hd.autoExposure.key = dc->GetHdrAutoKey();
    hd.autoExposure.minScale = dc->GetHdrAutoMinScale();
    hd.autoExposure.maxScale = dc->GetHdrAutoMaxScale();
    hd.autoExposure.speedBrighten = dc->GetHdrAutoSpeedBrighten();
    hd.autoExposure.speedDarken = dc->GetHdrAutoSpeedDarken();
    hd.autoExposure.deadbandEV = dc->GetHdrAutoDeadbandEV();
    hd.autoExposure.maxStepEV = dc->GetHdrAutoMaxStepEV();
    hd.bloom.enabled = dc->IsHdrBloomEnabled();
    hd.bloom.threshold = dc->GetHdrBloomThreshold();
    hd.bloom.softKnee = dc->GetHdrBloomSoftKnee();
    hd.bloom.intensity = dc->GetHdrBloomIntensity();
    hd.bloom.upsampleWeight = dc->GetHdrBloomUpsampleWeight();
}

} // namespace

// ========================================================================
// 初始化/销毁
// ========================================================================

void SceneEditor::Initialize(DX12Engine::Scene::SceneManager *sceneMgr, DX12Engine::Boot::GameContext *context) {
    if (m_initialized)
        return;

    m_sceneMgr = sceneMgr;
    m_context = context;

    // 初始化缓存根目录
    if (context && context->ProjectConfig) {
        m_cacheRoot = DX12Engine::Core::Vfs::ResolveFromRoot("Content/Cache/Editor");
        std::error_code ec;
        std::filesystem::create_directories(m_cacheRoot, ec);
    }

    m_initialized = true;
    m_context->Logging->Info("[SceneEditor] Initialized (cache root: {})", m_cacheRoot.empty() ? "none" : m_cacheRoot);
}

void SceneEditor::Shutdown() {
    if (!m_initialized)
        return;

    m_entityDescs.clear();
    m_sceneMgr = nullptr;
    m_context = nullptr;
    m_initialized = false;
}

// ========================================================================
// 场景构造系统注册
// ========================================================================

// ========================================================================
// W1：切换场景管理器引用（切换场景 = 换引用）
//   entity handle 在不同 Registry 间会重复 → 所有"以 entity 为键"的全局派生缓存必须清空，
//   否则切换后会取到上一个世界的陈旧行/句柄（2026-12-03 那次回归的直接来源之一）。
// ========================================================================

void SceneEditor::SetSceneManager(DX12Engine::Scene::SceneManager *sceneMgr) {
    if (m_sceneMgr == sceneMgr)
        return;
    m_sceneMgr = sceneMgr;
    ResetEcsDerivedCaches();
    if (m_context && m_context->RenderSlotCache)
        m_context->RenderSlotCache->MarkDirty();
}

void SceneEditor::RegisterSceneConstructSystem() {
    if (!m_initialized || !m_sceneMgr)
        return;

    // S2b：事件处理下沉为成员方法（原先整段内联于此，难读且无法单独调试）
    SystemRegistry::Register({.name = "EditorSceneConstructSystem",
                              .func = [this](const MessageContext &ctx) { OnConstructEvent(ctx); },
                              .phase = TaskPhase::EarlyUpdate,
                              .threadType = ThreadType::Main,
                              .interestedMessages = {Event::GeneratorTaskCompleteEvent::StaticTypeHash}});
}

// ========================================================================
// 构造完成事件处理器（S2b 下沉）
//   genType：0 场景（SceneTaskOrchestrator，本系统）/ 1 角色（CharacterTaskOrchestrator，CharacterEditor 的 system）
//            2 资产预览 —— 链路已整体拆除（2026-12-05），待重新规划
//   ⚠️ 过渡：三种 genType 目前都由本处理器兜住；S2c 会把 1/2 交给各自的编辑器。
// ========================================================================

void SceneEditor::OnConstructEvent(const MessageContext &ctx) {
    // payload: 高位 = 生成器类型, 低位 = 全局票号（C1：票号来自 RuntimeIdGenerator）
    uint32_t generatorType = static_cast<uint32_t>((ctx.payload >> 32) & 0xFFFFFFFF);
    uint32_t sceneId = static_cast<uint32_t>(ctx.payload & 0xFFFFFFFF);

    // 本系统只处理**场景构建**（genType=0）—— 其它负载由各自的消费方处理：
    //   genType=1 角色     → `EditorCharacterConstructSystem`（CharacterEditor 自己注册）
    //   genType=2 资产预览 → 链路已整体拆除（2026-12-05，待重新规划后再接入）
    if (generatorType != DX12Engine::Scene::GENERATOR_TYPE_SCENE_CONSTRUCTOR)
        return;

    // key 由统一编码生成（C1；genType=0 时与历史格式逐字节一致）
    std::string storeKey = DX12Engine::Scene::MakeConstructKey(generatorType, sceneId);
    m_context->Logging->Info("[EditorSceneConstructSystem] Triggered (id={}, key={})", sceneId, storeKey);

    auto &store = Core::SharedDataStore::GetInstance();
    auto sceneData = store.GetTypedData<DX12Engine::Scene::SceneConstructData>(storeKey);
    if (!sceneData) {
        m_context->Logging->Error("[EditorSceneConstructSystem] Scene data not found: {}", storeKey);
        return;
    }

    // 自校验（C1）：产物自带 genType，防止 key 撞车时静默取到别类生成器的数据
    if (sceneData->genType != generatorType) {
        m_context->Logging->Error("[EditorSceneConstructSystem] 产物类型不匹配（key={} 期望 genType={} 实际={}）→ 丢弃",
                                  storeKey, generatorType, sceneData->genType);
        return;
    }

    m_context->Logging->Info("[EditorSceneConstructSystem] Found data: entities={}, geoMap={}, matMap={}",
                             sceneData->entities.size(), sceneData->geoMap.size(), sceneData->matMap.size());

    // 场景构建 = ReplaceWorld（genType=0 由场景编排器固定写成 ReplaceWorld；
    //   原先此处还有 InjectIntoSession → sink 的分支，随预览链路拆除一并删除）。
    // 构造所有实体（场景构建：要求匹配场景 Tab）
    OnSceneConstructReady(*sceneData);

    // 场景实体已加入 Registry → 八叉树重建标记（L1-b：脏才重建，
    // 此前异步加载完成后未触发 MarkDirty，导致新场景实体从未进入八叉树）
    // 2026-08-10 迁移：OctreeSystem → 门面 SpatialIndex()（旧系统文件已删除）
    if (m_context)
        CullingLayer::CullingLayer::GetInstance().SpatialIndex().MarkDirty();

    store.RemoveTypedData(storeKey);
}

// ========================================================================
// 场景生命周期管理
// ========================================================================

bool SceneEditor::SwitchScene(const std::string &newSceneName, const std::filesystem::path &sceneFilePath) {
    if (!m_initialized || !m_sceneMgr)
        return false;

    // 递增场景切换序列号（用于检测过期异步回调）
    m_sceneSwitchId++;

    // 场景切换 → 实体集合变化 → 空间索引重建标记（L1-b：脏才重建）
    // 2026-08-10 迁移：OctreeSystem → 门面 SpatialIndex()（旧系统文件已删除）
    if (m_context)
        CullingLayer::CullingLayer::GetInstance().SpatialIndex().MarkDirty();

    // 1. 保存当前场景的编辑器状态到快照
    SaveCurrentSnapshotToDisk();

    // 2. 更新 Tab 追踪
    if (sceneFilePath.empty()) {
        // 空路径 → 默认场景加载，不创建 Tab（兼容分支：无场景文件时的兜底）
        m_context->Logging->Warn("[SwitchScene] Empty path, clearing active scene session");
        m_activeSessionId = 0;
    } else {
        // 检查是否已在 Tab 列表中（T2：Tab 列表 = 会话表派生）
        const auto existingScenes = SceneSessions();
        size_t existingIdx = SIZE_MAX;
        for (size_t i = 0; i < existingScenes.size(); i++) {
            if (std::filesystem::path(existingScenes[i]->path) == sceneFilePath) {
                existingIdx = i;
                break;
            }
        }

        if (existingIdx != SIZE_MAX) {
            // 已存在 → 不重复加载，不切换 Tab（由用户点击 Tab 触发切换）
            m_context->Logging->Info("[SwitchScene] EXISTS tab='{}' (idx={}, sceneId={}), skip (user click to switch)",
                                     existingScenes[existingIdx]->displayName, existingIdx,
                                     existingScenes[existingIdx]->sceneId);
            return false; // 返回 false，调用方应跳过加载
        }

        // 不存在 → 新建 Tab（仅累加，不自动切换，由用户点击 Tab 触发）
        // P2a（2026-12-04）：为新 Tab 建**会话**（自带 World + SceneManager）。
        //   场景本身也是会话；此处只建会话与它的世界，**不改变当前活跃绑定**（绑定见 P2b）。
        //   T2（2026-12-04）：会话即 Tab —— 不再另存 `SceneTab` 条目与快照。
        const uint64_t newSceneId = m_nextSceneId++;
        // T3：记下新会话 id —— 首个 Tab 自动激活时按 id 记账（不再记下标）
        uint64_t newSessionId = 0;
        if (m_docMgr)
            newSessionId = m_docMgr->CreateSceneSession(sceneFilePath.string(), newSceneId);

        // 标记异步加载中
        m_isLoading = true;

        // [T4 统一语义] 打开文件 = 会话出现 = **自动激活**（与资产会话的 `OpenImmediate → Activate(id)` 一致）。
        //   此前这里是"只有首个 Tab 自动激活，后续仅累加、由用户点击切换"——
        //   于是"打开第二个场景不会切 Tab"，而角色会话却会自动切，行为按资产类型分叉。
        //   [2026-12-05 状态注记] 本条曾被"延迟激活（LIFO + 就绪自动切）"取代，但**该尝试当日即回退**
        //     （实测 Tab 切换不可用/不稳定）。现行口径 = **打开不激活**：会话/Tab 只出现，
        //     切换完全由用户点击触发（Tab 栏 → ActivateSession → 本类 ActivateSceneSession）。
        //     失败路径保留 2026-12-05 的改良：弹窗提示（`Editor::DrawOpenFailedPopup`）
        //     + `EraseSession` 销毁失败会话（Tab 一并消失，视口留在原会话）。
        //     回退原因与代价见 Docs/architecture/editor/FileOpenAndSessionRouting.md 的同日注记。
        const auto scenes = SceneSessions();
        size_t newIdx = scenes.empty() ? 0 : scenes.size() - 1; // 新会话 sceneId 最大 → 排最后
        SceneSnapshot &snap = SceneSnapshotAt(newIdx);
        // [状态注记] 2026-12-05 的"延迟激活 + 完成自动切 Tab"已**回退** —— 现行口径 = **打开不激活**：
        //   新 Tab 只出现，切换由用户点击触发（Tab 栏 → ActivateSession → ActivateSceneSession）。
        //   因此这里既不 Activate，也不写 `m_activeSessionId`（它代表场景侧记账的活跃 Tab）。
        m_context->Logging->Info("[SwitchScene] Tab '{}' created (not activated; click to switch) (idx={}, sessionId={})",
                                 newSceneName, newIdx, newSessionId);

        // 尝试从磁盘缓存加载快照，若无则使用默认空快照
        std::string cachePath = (std::filesystem::path(m_cacheRoot) /
                                 std::filesystem::path(sceneFilePath).filename().replace_extension(".snapshot.json"))
                                    .string();
        if (!snap.LoadFrom(cachePath)) {
            snap = SceneSnapshot{};
            m_context->Logging->Info("[SwitchScene] No cache for '{}', using default empty snapshot", newSceneName);
        } else {
            m_context->Logging->Info("[SwitchScene] Loaded cache for '{}': camera({:.1f},{:.1f},{:.1f})", newSceneName,
                                     snap.cameraPosition.x, snap.cameraPosition.y, snap.cameraPosition.z);
        }

        m_context->Logging->Info("[SwitchScene] NEW tab='{}' (idx={}, sceneId={})", newSceneName, newIdx, newSceneId);
    }

    // 3. 更新活跃场景追踪
    // [T2b] 路径与脏标记随会话而来（CreateSceneSession 已写入 session.path，dirty 默认 false），
    //   不再写 `m_activeScenePath` / `m_sceneFilePath` / `m_dirty` 三份副本。
    return true; // 返回 true，调用方应继续加载场景
}

// ========================================================================
// 场景文件管理
// ========================================================================

void SceneEditor::NewScene(const std::string &name) {
    if (!m_initialized)
        return;

    // 2026-12-03 回退：每场景独立 World 已撤下，恢复原始语义（清空当前场景实体 = 新建空场景）。
    //   注意：单 World 基线下，这会清掉"当前活跃场景"的实体——与改动前行为一致。
    m_context->Logging->Info("[SceneEditor] Creating new scene: {}", name);
    // [T2b] 路径由活跃场景会话决定（无会话即为空），无需清副本。
    m_entityDescs.clear();

    // 清除所有现有实体
    if (m_sceneMgr)
        m_sceneMgr->RemoveAllEntities();

    // 重置相机到默认位置（新场景无缓存）
    ResetCameraToDefault();
}

void SceneEditor::SaveScene() {
    if (!m_initialized)
        return;

    if (GetSceneFilePath().empty()) {
        m_context->Logging->Warn("[SceneEditor] No scene file path set, cannot save");
        return;
    }
    SaveSceneAs(GetSceneFilePath());
}

void SceneEditor::SaveSceneAs(const std::filesystem::path &filePath) {
    if (!m_initialized)
        return;

    m_context->Logging->Info("[SceneEditor] Saving scene to: {}", filePath.string());

    // 导出当前场景为 SceneDescription
    auto desc = ExportToDescription();

    // 序列化为 JSON 并写入文件
    if (!Resource::SceneLoader::SaveToFile(desc, filePath)) {
        m_context->Logging->Error("[SceneEditor] Failed to save scene to: {}", filePath.string());
        return;
    }

    m_context->Logging->Info("[SceneEditor] Scene saved successfully ({})", filePath.string());
    // [T2b] 另存为：把新路径与"已保存"写回**会话**（原先是写编辑器副本）
    if (auto *session = ActiveSceneSession()) {
        session->path = filePath.string();
        session->dirty = false;
    }
}

// ========================================================================
// 脏标记管理
// ========================================================================

void SceneEditor::MarkDirty() {
    bool wasClean = !IsDirty();
    if (auto *session = ActiveSceneSession())
        session->dirty = true;
    // 同步更新当前活跃 Tab 的脏标记（用于 Tab 标题的 "*" 和关闭确认弹窗）
    if (ActiveSceneIndex() < SceneSessions().size()) {
        SceneSessions()[ActiveSceneIndex()]->dirty = true;
    }
    // 实体内容变化 → 空间索引重建标记（L1-b：脏才重建，静态场景零每帧开销）
    // 2026-08-10 迁移：OctreeSystem → 门面 SpatialIndex()（旧系统文件已删除）
    if (m_context)
        CullingLayer::CullingLayer::GetInstance().SpatialIndex().MarkDirty();
    if (wasClean && m_context) {
        m_context->Logging->Info("[MarkDirty] Scene marked dirty (activeTab={}, tabs={})", ActiveSceneIndex(),
                                 SceneSessions().size());
    }
}

// ========================================================================
// 场景内容 hash（用于未保存修改检测）
// ========================================================================

uint64_t SceneEditor::ComputeSceneHash() const {
    // 导出当前场景，用 SaveToJSON 保持与文件输出一致的序列化顺序
    auto desc = ExportToDescription();
    auto j = Resource::SceneLoader::SaveToJSON(desc);
    // 排除 $schema 和 hash 字段（与 SaveToFile 的 hash 计算规则一致）
    j.erase("$schema");
    j.erase("hash");
    std::string jsonStr = j.dump();
    return HashUtils::CalculateMemoryHash(jsonStr.data(), jsonStr.size());
}

// ========================================================================
// EntityDesc 编辑
// ========================================================================

Resource::EntityDesc *SceneEditor::GetMutableEntityDesc(uint64_t entity) {
    auto it = m_entityDescs.find(entity);
    if (it != m_entityDescs.end())
        return &it->second;
    return nullptr;
}

void SceneEditor::UpdateEntityDesc(uint64_t entity, const Resource::EntityDesc &newDesc) {
    if (!m_initialized || !m_sceneMgr)
        return;

    // 更新 EntityDesc 缓存
    m_entityDescs[entity] = newDesc;

    // 同步更新 ECS 组件
    auto *registry = m_sceneMgr->GetRegistry();
    if (!registry)
        return;

    auto e = static_cast<ECS::Entity>(entity);

    // 更新 Transform
    if (newDesc.transform.has_value()) {
        if (auto *transform = registry->TryGetComponent<TransformComponent>(e)) {
            const auto &t = newDesc.transform.value();
            if (t.position.size() >= 3)
                transform->position = XMFLOAT3(t.position[0], t.position[1], t.position[2]);
            if (t.rotation.size() >= 4)
                transform->rotation = XMFLOAT4(t.rotation[0], t.rotation[1], t.rotation[2], t.rotation[3]);
            if (t.scale.size() >= 3)
                transform->scale = XMFLOAT3(t.scale[0], t.scale[1], t.scale[2]);
        }
    }

    // 更新 Mesh
    if (newDesc.mesh.has_value()) {
        // TODO: 更新 MeshComponent 的 geometry/material handle
    }

    // 更新 Light
    if (newDesc.light.has_value()) {
        // TODO: 更新 LightComponent
    }

    MarkDirty(); // [T2b] 脏标记写在活跃场景会话上（EditorSession::dirty）
}

// ========================================================================
// 选中实体状态（Tab 切换时快照读写）
// ========================================================================

void SceneEditor::SetGetSelectionCallback(std::function<uint64_t()> callback) {
    m_getSelectionCallback = std::move(callback);
}

void SceneEditor::SetRestoreSelectionCallback(std::function<void(uint64_t)> callback) {
    m_restoreSelectionCallback = std::move(callback);
}

uint64_t SceneEditor::GetSnapshotSelectedEntity(size_t tabIndex) const {
    if (tabIndex >= SceneSessions().size())
        return 0;
    return SceneSnapshotAt(tabIndex).selectedEntity;
}

void SceneEditor::SetPendingSceneDescription(const DX12Engine::Resource::SceneDescription &desc) {
    m_pendingSceneDesc = desc;
}

Resource::SceneDescription SceneEditor::ExportToDescription() const {
    Resource::SceneDescription desc;
    desc.version = 1;
    desc.metadata.name = GetSceneFilePath().stem().string();
    if (desc.metadata.name.empty())
        desc.metadata.name = "Untitled";

    // 从当前活跃 Tab 的快照中读取原始资产元数据
    const SceneSnapshot *snap = nullptr;
    const size_t activeIndex = ActiveSceneIndex();
    if (activeIndex < SceneSessions().size())
        snap = &SceneSnapshotAt(activeIndex);

    // 还原 baseURL（优先从快照，回退到默认）
    desc.baseURL = snap ? snap->baseURL : "Content";

    // 还原块划分配置（快照缓存——加载时推导/JSON 显式配置；保存固化，下次加载零重算）
    if (snap && snap->blockConfig)
        desc.blockConfig = snap->blockConfig;

    // 还原空间索引世界范围（快照缓存——加载时推导/JSON 显式配置；保存固化，下次加载零重算）
    if (snap && snap->worldConfig)
        desc.worldConfig = snap->worldConfig;

    if (!m_sceneMgr)
        return desc;

    auto *registry = m_sceneMgr->GetRegistry();
    if (!registry)
        return desc;

    // 1. 环境数据（从 SceneManager 实时读取，写入 sceneEnvironment 分组）
    desc.sceneEnvironment.ambient = m_sceneMgr->GetEnvironment();
    desc.sceneEnvironment.skybox = m_sceneMgr->GetSkybox();
    if (desc.sceneEnvironment.skybox.has_value() && desc.sceneEnvironment.skybox->texture.empty())
        desc.sceneEnvironment.skybox.reset();

    // 雾（2026-12-03）：从 FogManager（雾参数的唯一来源）回写场景文件，
    //   保证"场景里调参 → 保存 → 再加载"闭环；保存后可直接在 JSON 里改 density/maxViewDistance 等。
    {
        const auto &fp = DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Fog().GetParams();
        auto &fd = desc.sceneEnvironment.fog;
        fd.enabled = fp.enabled;
        fd.color = {fp.color.x, fp.color.y, fp.color.z};
        fd.density = fp.density;
        fd.startDistance = fp.startDistance;
        fd.endDistance = fp.endDistance;
        fd.heightBase = fp.heightBase;
        fd.heightFalloff = fp.heightFalloff;
        fd.heightDensityScale = fp.heightDensityScale;
        fd.sunScatter = fp.sunScatter;
        fd.anisotropy = fp.anisotropy;
        fd.maxViewDistance = fp.maxViewDistance;
        // 贴地水雾 / 第二层高度雾（2026-12-03 P2-1）
        fd.mistEnabled = fp.mistEnabled;
        fd.mistHeight = fp.mistHeight;
        fd.mistDensity = fp.mistDensity;
        fd.mistNoiseScale = fp.mistNoiseScale;
        fd.mistLayerEnabled = fp.mistLayerEnabled;
        fd.mistLayerDensity = fp.mistLayerDensity;
        fd.mistLayerFalloff = fp.mistLayerFalloff;
        fd.mistLayerColorMix = fp.mistLayerColorMix;
    }

    // 天气（2026-12-03）：从 WeatherManager（雨参数的唯一来源）回写 sceneEnvironment.weather.rain，
    //   保证"场景里调雨 → 保存 → 再加载"闭环。
    {
        const auto &rp = DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Weather().GetRainParams();
        auto &rd = desc.sceneEnvironment.weather.rain;
        rd.enabled = rp.enabled;
        rd.intensity = rp.intensity;
        rd.fallSpeed = rp.fallSpeed;
        rd.boxHeight = rp.boxHeight;
        rd.boxHalfWidth = rp.boxHalfWidth;
        rd.windAngle = rp.windAngle;
        rd.streakLength = rp.streakLength;
        rd.streakWidth = rp.streakWidth;
        rd.opacity = rp.opacity;
        rd.fadeNDC = rp.fadeNDC;
        // 地表湿润度（与雨独立）
        desc.sceneEnvironment.weather.wetness =
            DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Weather().GetWetness();

        // 进阶天气参数（2026-12-03 P2-1）：闪电 / 镜头雨效 / 积水阈值 —— 与加载端一一对应
        auto &weather = DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Weather();
        const auto &lp = weather.GetLightningParams();
        auto &ld = desc.sceneEnvironment.weather.lightning;
        ld.enabled = lp.enabled;
        ld.minInterval = lp.minInterval;
        ld.maxInterval = lp.maxInterval;
        ld.flashDuration = lp.flashDuration;
        ld.intensityMul = lp.intensityMul;
        ld.coolTint = lp.coolTint;

        const auto &lens = weather.GetLensParams();
        auto &lensD = desc.sceneEnvironment.weather.lens;
        lensD.enabled = lens.enabled;
        lensD.count = static_cast<int>(lens.count);
        lensD.size = lens.size;
        lensD.opacity = lens.opacity;
        lensD.vignette = lens.vignette;

        desc.sceneEnvironment.weather.puddleThreshold = weather.GetPuddleThreshold();
    }

    // HDR / 曝光 / 泛光（2026-12-03）：从 DeviceContext 回写 `sceneEnvironment.hdr`，闭合"改 → 存 → 载"。
    //   TAA/SSR 属引擎全局（renderer.json），这里不写。
    if (m_context && m_context->DeviceContext) {
        auto *dc = m_context->DeviceContext;
        auto &h = desc.sceneEnvironment.hdr;

        const float ev = dc->GetHdrEv();
        // GetHdrExposure() 返回的是 mHdrExposure × 2^EV，回写必须除回去（与面板显示口径一致）
        h.exposure = dc->GetHdrExposure() / std::exp2(ev);
        h.ev = ev;
        const uint32_t op = dc->GetHdrTonemapOperator();
        h.tonemap = (op == 1) ? "Reinhard" : (op == 2 ? "Clamp" : "ACES");
        h.saturation = dc->GetHdrSaturation();
        h.contrast = dc->GetHdrContrast();
        h.srgbEncode = dc->IsHdrSrgbEncode();
        h.debugOverRange = dc->IsHdrDebugOverRange();

        h.autoExposure.enabled = dc->IsHdrAutoExposureEnabled();
        h.autoExposure.key = dc->GetHdrAutoKey();
        h.autoExposure.minScale = dc->GetHdrAutoMinScale();
        h.autoExposure.maxScale = dc->GetHdrAutoMaxScale();
        h.autoExposure.speedBrighten = dc->GetHdrAutoSpeedBrighten();
        h.autoExposure.speedDarken = dc->GetHdrAutoSpeedDarken();
        h.autoExposure.deadbandEV = dc->GetHdrAutoDeadbandEV();
        h.autoExposure.maxStepEV = dc->GetHdrAutoMaxStepEV();

        h.bloom.enabled = dc->IsHdrBloomEnabled();
        h.bloom.threshold = dc->GetHdrBloomThreshold();
        h.bloom.softKnee = dc->GetHdrBloomSoftKnee();
        h.bloom.intensity = dc->GetHdrBloomIntensity();
        h.bloom.upsampleWeight = dc->GetHdrBloomUpsampleWeight();
    }

    // 2. 还原原始依赖和材质定义（从活跃 Tab 快照中读取，保留 key → 相对路径映射）
    if (snap) {
        desc.dependencies = snap->dependencies;
        desc.materials = snap->materials;
    }

    // 3. 从 ECS Registry 实时遍历**本会话**的所有实体（不依赖快照缓存列表）
    //    确保模板创建、编辑等操作后新增的实体也能被导出保存
    //    每会话一个 World → Registry 里的实体都属于当前会话，不再按 sceneId 过滤（标签已退役）
    auto sceneView = registry->view<NameComponent>();
    std::vector<uint64_t> ecsEntities;
    for (auto ent : sceneView)
        ecsEntities.push_back(static_cast<uint64_t>(ent));

    // 5. 递归导出实体（含子实体）
    // 构建 persistentId → entity handle 映射，用于子实体匹配
    std::unordered_map<uint64_t, ECS::Entity> pidToEntity;
    // 同时收集所有被注册为子实体的 persistentId（仅限当前活跃场景）
    std::unordered_set<uint64_t> childPids;
    std::unordered_set<uint64_t> ecsEntitySet(ecsEntities.begin(), ecsEntities.end());
    for (auto rawHandle : ecsEntities) {
        auto e = static_cast<ECS::Entity>(rawHandle);
        auto *nc = registry->TryGetComponent<NameComponent>(e);
        if (nc && nc->persistentId != 0) {
            pidToEntity[nc->persistentId] = e;
        }
    }
    for (const auto &[h, cachedDesc] : m_entityDescs) {
        // 只处理属于当前场景的实体（避免跨 Tab 污染 childPids）
        if (ecsEntitySet.find(h) == ecsEntitySet.end())
            continue;
        for (const auto &child : cachedDesc.children) {
            if (!child.persistentId.empty()) {
                childPids.insert(std::stoull(child.persistentId, nullptr, 16));
            }
        }
    }

    std::function<Resource::EntityDesc(ECS::Entity)> exportEntity = [&](ECS::Entity entity) -> Resource::EntityDesc {
        Resource::EntityDesc eDesc;

        // NameComponent
        auto *nameComp = registry->TryGetComponent<NameComponent>(entity);
        if (nameComp) {
            eDesc.name = nameComp->name;
            if (nameComp->persistentId != 0) {
                // 导出 persistentId 为十六进制字符串
                // 运行时由 NextPersistentId() 分配，在同一 session 内唯一
                // 关系引用（targetId）通过此 ID 匹配，无需跨会话确定性
                char buf[17];
                snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(nameComp->persistentId));
                eDesc.persistentId = buf;
            }
        }

        // 从 m_entityDescs 取缓存路径信息（如 geometry/material key）
        auto rawHandle = static_cast<uint64_t>(entity);
        auto cacheIt = m_entityDescs.find(rawHandle);
        bool hasCache = (cacheIt != m_entityDescs.end());

        // TransformComponent（实时读取）
        auto *transformComp = registry->TryGetComponent<TransformComponent>(entity);
        if (transformComp) {
            Resource::TransformDesc tDesc;
            tDesc.position = {transformComp->position.x, transformComp->position.y, transformComp->position.z};
            tDesc.rotation = {transformComp->rotation.x, transformComp->rotation.y, transformComp->rotation.z,
                              transformComp->rotation.w};
            tDesc.scale = {transformComp->scale.x, transformComp->scale.y, transformComp->scale.z};
            // 四端补全（规则 #23）：此前遗漏 cullDistance 导出 → save 后 scene.json 丢失
            // cullDistance（全部实体 0/7624）→ 粗筛层距离剔除失效 → coarse 回升帧率差
            tDesc.cullDistance = transformComp->cullDistance;
            eDesc.transform = std::move(tDesc);
        }

        // MeshComponent（路径信息从缓存取）
        if (registry->HasComponent<MeshComponent>(entity)) {
            if (hasCache && cacheIt->second.mesh.has_value()) {
                eDesc.mesh = cacheIt->second.mesh;
            }
        }

        // LightComponent（直接读取 ECS）
        auto *lightComp = registry->TryGetComponent<LightComponent>(entity);
        if (lightComp) {
            Resource::LightDesc lDesc;
            if (lightComp->type < 0.5f)
                lDesc.type = "directional";
            else if (lightComp->type < 1.5f)
                lDesc.type = "point";
            else
                lDesc.type = "spot";
            lDesc.color = {lightComp->strength.x, lightComp->strength.y, lightComp->strength.z, 1.0f};
            lDesc.intensity = lightComp->strength.w;
            lDesc.range = lightComp->range;
            lDesc.falloffStart = lightComp->falloffStart;
            lDesc.falloffEnd = lightComp->falloffEnd;
            lDesc.spotPower = lightComp->spotPower;
            lDesc.castsShadow = lightComp->castShadow;
            if (lightComp->shadowBias != 0.005f)
                lDesc.shadowBias = lightComp->shadowBias;
            eDesc.light = std::move(lDesc);
        }

        // WaterComponent（波浪参数直接从组件字段读取——ECS 数据源，对齐 ConstructEntity 写入；
        // waveParamIndex 已废弃，不再经 WaterManager 反查）
        auto *waterComp = registry->TryGetComponent<WaterComponent>(entity);
        if (waterComp && waterComp->IsValid()) {
            Resource::WaterDesc wDesc;
            wDesc.amplitude = waterComp->amplitude;
            wDesc.frequency = waterComp->frequency;
            wDesc.speed = waterComp->speed;
            wDesc.direction = waterComp->direction;
            eDesc.water = std::move(wDesc);
        }

        // 物理组件（2026-12-03 首段，四端一致性）：ECS 有组件即回写 physics/collider 两块
        auto *rbComp = registry->TryGetComponent<RigidBodyComponent>(entity);
        auto *colComp = registry->TryGetComponent<ColliderComponent>(entity);
        if (rbComp) {
            Resource::PhysicsDesc pDesc;
            pDesc.motion = (rbComp->motion == ECS::BodyMotion::Static)
                               ? "static"
                               : (rbComp->motion == ECS::BodyMotion::Kinematic ? "kinematic" : "dynamic");
            pDesc.mass = rbComp->mass;
            pDesc.friction = rbComp->friction;
            pDesc.restitution = rbComp->restitution;
            pDesc.linearDamping = rbComp->linearDamping;
            pDesc.angularDamping = rbComp->angularDamping;
            pDesc.allowSleeping = rbComp->allowSleeping;
            pDesc.useGravity = rbComp->useGravity;
            pDesc.layer = static_cast<int>(rbComp->layer);
            eDesc.physics = std::move(pDesc);
        }
        if (colComp) {
            Resource::ColliderDesc cDesc;
            cDesc.shape = (colComp->shape == ECS::ColliderShape::Sphere) ? "sphere" : "box";
            cDesc.halfExtents = {colComp->halfExtents.x, colComp->halfExtents.y, colComp->halfExtents.z};
            cDesc.radius = colComp->radius;
            cDesc.localOffset = {colComp->localOffset.x, colComp->localOffset.y, colComp->localOffset.z};
            cDesc.layer = static_cast<int>(colComp->layer);
            cDesc.isTrigger = colComp->isTrigger;
            eDesc.collider = std::move(cDesc);
        }

        // 蒙皮（2026-12-03 四端一致性）：ECS 有 SkinnedComponent 即回写 skinned 块
        //   （路径来自组件的源路径留痕；.character 展开后的实体也按此往返，保持渲染等价）
        auto *skinnedComp = registry->TryGetComponent<SkinnedComponent>(entity);
        if (skinnedComp && !skinnedComp->skeletonPath.empty()) {
            Resource::SkinnedDesc sDesc;
            sDesc.skeleton = skinnedComp->skeletonPath;
            sDesc.animationClip = skinnedComp->clipPath;
            eDesc.skinned = std::move(sDesc);
        }

        // BillboardComponent（路径和参数从缓存取）
        if (registry->HasComponent<BillboardComponent>(entity)) {
            if (hasCache && cacheIt->second.billboard.has_value()) {
                eDesc.billboard = cacheIt->second.billboard;
            }
        }

        // TerrainComponent（路径从缓存取）
        if (registry->HasComponent<TerrainComponent>(entity)) {
            if (hasCache && cacheIt->second.terrain.has_value()) {
                eDesc.terrain = cacheIt->second.terrain;
            }
        }

        // ReflectionProbeComponent（直接读取）
        auto *probeComp = registry->TryGetComponent<ReflectionProbeComponent>(entity);
        if (probeComp) {
            Resource::ReflectionProbeDesc rDesc;
            rDesc.range = probeComp->captureRange;
            rDesc.resolution = probeComp->resolution;
            rDesc.updatePriority = probeComp->updatePriority;
            eDesc.reflectionProbe = std::move(rDesc);
        }

        // CameraComponent（直接读取）
        auto *cameraComp = registry->TryGetComponent<CameraComponent>(entity);
        if (cameraComp) {
            Resource::CameraDesc cDesc;
            cDesc.fov = cameraComp->fov;
            cDesc.orthoSize = cameraComp->orthoSize;
            cDesc.nearPlane = cameraComp->nearPlane;
            cDesc.farPlane = cameraComp->farPlane;
            cDesc.isMain = cameraComp->isMain;
            cDesc.projection =
                (cameraComp->projection == ECS::ProjectionType::Orthographic) ? "orthographic" : "perspective";
            eDesc.camera = std::move(cDesc);
        }

        // 标签组件
        eDesc.opaque = registry->HasComponent<OpaqueTag>(entity);
        eDesc.transparent = registry->HasComponent<TransparentTag>(entity);

        // Relationships（导出关系数据）
        auto *relComp = registry->TryGetComponent<RelationshipComponent>(entity);
        if (relComp && relComp->targetId != 0) {
            Resource::RelationshipDesc rDesc;
            switch (relComp->kind) {
            case RelationshipKind::Parent:
                rDesc.kind = "parent";
                break;
            case RelationshipKind::Socket:
                rDesc.kind = "socket";
                break;
            case RelationshipKind::Group:
                rDesc.kind = "group";
                break;
            case RelationshipKind::Follow:
                rDesc.kind = "follow";
                break;
            default:
                rDesc.kind = "parent";
                break;
            }
            rDesc.targetId = relComp->targetId;
            // socketName 从 SocketAttachmentComponent 读取
            auto *socketComp = registry->TryGetComponent<SocketAttachmentComponent>(entity);
            if (socketComp)
                rDesc.socketName = socketComp->socketName;
            eDesc.relationships.push_back(std::move(rDesc));
        }

        return eDesc;
    };

    // 递归遍历子实体
    std::function<void(ECS::Entity, Resource::EntityDesc &)> collectChildren = [&](ECS::Entity entity,
                                                                                   Resource::EntityDesc &parentDesc) {
        // ECS 中通过 TransformComponent 的层级关系查找子实体
        auto *parentTransform = registry->TryGetComponent<TransformComponent>(entity);
        if (!parentTransform)
            return;

        // 遍历所有活跃实体，查找 parentTransform 的 firstChild / sibling 链
        // 这里通过 m_entityDescs 缓存中的 children 信息重建层级
        auto rawHandle = static_cast<uint64_t>(entity);
        auto cacheIt = m_entityDescs.find(rawHandle);
        if (cacheIt != m_entityDescs.end()) {
            // 从缓存的 EntityDesc 中获取 children 的 persistent ID 列表
            // 然后在当前场景实体中查找匹配的实体
            for (const auto &childDesc : cacheIt->second.children) {
                // 通过 persistentId 匹配（比名称匹配可靠，可区分同名实体）
                uint64_t childPid =
                    childDesc.persistentId.empty() ? 0 : std::stoull(childDesc.persistentId, nullptr, 16);
                auto pidIt = pidToEntity.find(childPid);
                if (pidIt != pidToEntity.end()) {
                    auto childEntity = pidIt->second;
                    if (registry->IsValid(childEntity)) {
                        auto childExport = exportEntity(childEntity);
                        collectChildren(childEntity, childExport);
                        parentDesc.children.push_back(std::move(childExport));
                    }
                }
            }
        }
    };

    // 遍历根实体
    for (auto rawHandle : ecsEntities) {
        auto entity = static_cast<ECS::Entity>(rawHandle);
        if (!registry->IsValid(entity))
            continue;

        // 跳过已经有父实体的子实体（通过名称匹配已处理的父实体 children）
        // 这里简单跳过：如果 entity 在 m_entityDescs 中有父关系引用，跳过
        // 简化策略：全部先作为根实体导出，再在最后整理层级
        auto eDesc = exportEntity(entity);
        // 只导出根实体（没有父实体的），子实体会被 collectChildren 递归添加
        // 通过 persistentId 判断：如果该实体的 persistentId 出现在任何
        // 缓存实体的 children 列表中，说明它是子实体
        bool isChild = false;
        auto *nameComp = registry->TryGetComponent<NameComponent>(entity);
        if (nameComp && nameComp->persistentId != 0) {
            isChild = (childPids.find(nameComp->persistentId) != childPids.end());
        }

        if (!isChild) {
            collectChildren(entity, eDesc);
            desc.entities.push_back(std::move(eDesc));
        }
    }

    // 6. 静态实体烘焙（v2 方案，save 时全量重算上传数据写入 precomputed）
    //    仅首次加载消费；运行时依赖 StaticComponent 自身（worldDirty/缓存矩阵/持久缓冲）
    {
        Resource::PrecomputedStaticData pre;
        bool anyNonUniform = false;
        auto staticView = registry->view<StaticComponent, TransformComponent, NameComponent>();
        for (auto ent : staticView) {
            auto &tc = staticView.get<TransformComponent>(ent);
            auto &nc = staticView.get<NameComponent>(ent);

            // 非均匀缩放检测（scale 三分量相对误差，参考大型引擎：不逐实体跳过求逆，仅标记）
            float sx = tc.scale.x, sy = tc.scale.y, sz = tc.scale.z;
            float smax = (std::max)({(std::abs)(sx), (std::abs)(sy), (std::abs)(sz)});
            if (smax > 1e-6f && ((std::abs)(sx - sy) / smax > 1e-3f || (std::abs)(sy - sz) / smax > 1e-3f)) {
                anyNonUniform = true;
            }

            // world + worldInvTranspose（矩阵求逆在 save 时算好，运行时零开销）
            DirectX::XMMATRIX world = tc.GetMatrix();
            DirectX::XMMATRIX worldInvTranspose = DirectX::XMMatrixTranspose(DirectX::XMMatrixInverse(nullptr, world));

            Resource::PrecomputedInstance pi;
            char buf[17];
            snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(nc.persistentId));
            pi.persistentId = buf;

            DirectX::XMFLOAT4X4 w{}, wit{};
            DirectX::XMStoreFloat4x4(&w, world);
            DirectX::XMStoreFloat4x4(&wit, worldInvTranspose);
            pi.world.assign(reinterpret_cast<float *>(&w), reinterpret_cast<float *>(&w) + 16);
            pi.worldInvTranspose.assign(reinterpret_cast<float *>(&wit), reinterpret_cast<float *>(&wit) + 16);

            pre.instances.push_back(std::move(pi));
        }
        if (!pre.instances.empty()) {
            pre.nonUniformScale = anyNonUniform;
            desc.sceneEnvironment.precomputed = std::move(pre);
        }
    }

    return desc;
}

Resource::SceneDescription SceneEditor::GetDefaultSceneDescription() {
    Resource::SceneDescription desc;
    desc.version = 1;
    desc.metadata.name = "EditorDefault";
    desc.metadata.description = "Editor default scene (无背景数据；背景由编辑器采样填默认值)";
    desc.baseURL = "Content";
    desc.sceneEnvironment.ambient.ambientLight = {0.25f, 0.25f, 0.35f, 1.0f};

    return desc;
}

// ========================================================================
// 相机配置与默认位置
// ========================================================================

void SceneEditor::InitCameraConfig(DX12Engine::Boot::GameContext *context) {
    if (!context || !context->CameraMgr)
        return;

    uint32_t vpW = 1280;
    uint32_t vpH = 720;
    context->CameraMgr->Initialize(vpW, vpH);
    context->CameraMgr->SetGameContext(context);

    auto &mainCamera = context->CameraMgr->GetMainCamera();
    // 视距管理（2026-08-12 定案：双裁剪面分离，行业标准——渲染 < 剔除）：
    // 以下为**上限 + 推荐默认值**，具体场景（室内/开放世界）可按需调小：
    // 渲染远平面 2500（实际画图边界——深度精度/性能平衡，覆盖 City 对角 2726 内主场景）
    // 剔除远平面 4500（计算可见列表边界——> 渲染保证边界安全：超出渲染边的包围盒仍进剔除，
    // 相机前移不 pop-in；空间哈希遍历格仍可控）
    mainCamera.FarPlane = 2500.0f;
    mainCamera.CullFarPlane = 4500.0f;

    context->Logging->Info("[SceneEditor] Camera config initialized (FarPlane={})", mainCamera.FarPlane);
}

void SceneEditor::ResetCameraToDefault() {
    if (!m_context || !m_context->CameraMgr)
        return;

    auto &mainCamera = m_context->CameraMgr->GetMainCamera();
    mainCamera.Position = DirectX::XMFLOAT3(4.0f, 34.0f, -6.0f);
    mainCamera.Right = DirectX::XMFLOAT3(1.0f, 0.0f, 0.0f);
    mainCamera.Up = DirectX::XMFLOAT3(0.0f, 1.0f, 0.0f);
    mainCamera.Forward = DirectX::XMFLOAT3(0.0f, 0.0f, 1.0f);
    mainCamera.Rotation = DirectX::XMFLOAT3(0.0f, 0.0f, 0.0f);
    m_context->CameraMgr->UpdateMainCamera();

    m_context->Logging->Info("[SceneEditor] Camera reset to default position ({:.1f},{:.1f},{:.1f})",
                             mainCamera.Position.x, mainCamera.Position.y, mainCamera.Position.z);
}

// ========================================================================
// 场景构造完成处理
// ========================================================================

void SceneEditor::OnSceneConstructReady(const Scene::SceneConstructData &sceneData) {
    if (!m_sceneMgr)
        return;

    // ── [S2c 已迁出] 原"文档级构建（ownerDocumentId != 0）"分支归位到
    //    `CharacterEditor::OnConstructReady`（Editors/CharacterEditor/CharacterEditor.cpp）：
    //    角色 / 资产预览的实体落地不再由场景编辑器承担。本函数只处理**场景构建**（要求匹配场景 Tab）。

    // 2026-08-09 简化（用户决策）：Octree 范围【不需要动态预算】——块划分是人为的
    // （blockConfig 显式 cellSize 476.25 等），OctreeSystem::AddEntity 已有动态扩展
    // （首次/越界时自动把 worldCenter 移到实体分布中心 + worldSize 覆盖 + 重哈希，L59-130），
    // 无需在此遍历实体求范围再 Initialize（此前的动态预算 Initialize 冗余，会被 AddEntity 覆盖）。
    // 只需 MarkDirty：OctreeCullingSystem 在 IsDirty 时 Clear+AddEntity 建立空间索引一次
    // （此前缺此调用 → 空间索引从未建立 → 粗筛候选只来自 forceVisible 兜底 coarse=4 恒 4）。
    // 注意：RegisterSceneConstructSystem 的 GeneratorTaskComplete 回调（L195 MarkDirty）
    // 事件从未触发——本函数（真实场景完成路径）才是可靠重建点。

    // 捕获当前场景切换序列号，用于检测过期回调
    uint64_t captureSwitchId = m_sceneSwitchId;

    // 按文件路径匹配 Tab（而非活跃下标或 sceneName，避免过期回调写入错误 Tab）
    //   T2（2026-12-04）：Tab 列表 = 会话表派生（sceneId 升序）
    const auto scenes = SceneSessions();
    size_t tabIndex = SIZE_MAX;
    for (size_t i = 0; i < scenes.size(); i++) {
        if (!sceneData.sceneFilePath.empty() && std::filesystem::path(scenes[i]->path).lexically_normal() ==
                                                    std::filesystem::path(sceneData.sceneFilePath).lexically_normal()) {
            tabIndex = i;
            break;
        }
    }

    if (tabIndex == SIZE_MAX) {
        m_context->Logging->Warn("[SceneConstruct] No matching tab for scene='{}' (path='{}'), discarding {} entities",
                                 sceneData.sceneName, sceneData.sceneFilePath, sceneData.entities.size());
        return;
    }

    // 2026-12-03 回退说明：每场景独立 World 的改造在现场暴露了回归
    //   （多出默认场景 Tab / 切换后渲染不出内容 / 多次切换闪退），先恢复"单 World + sceneId 过滤"基线：
    //   构造结果写入**当前活跃** Registry，跨会话隔离由"每会话一个 World"承担（标签已退役）。
    // ── P2c（2026-12-04）：优先按**会话 id** 解析目标 Registry ──
    //   场景 Tab 从 P2a 起各有自己的 World；异步加载期间用户切 Tab 时不能再用"当前绑定的那个"，
    //   否则实体会建进别人的 World。解析不到（旧数据 / 无会话）时回退"当前绑定"。
    auto *registry = m_sceneMgr->GetRegistry();
    if (sceneData.ownerSessionId != 0 && m_docMgr) {
        if (const auto *targetSession = m_docMgr->Find(sceneData.ownerSessionId)) {
            if (targetSession->sceneMgr && targetSession->sceneMgr->GetRegistry())
                registry = targetSession->sceneMgr->GetRegistry();
        }
    }
    if (!registry) {
        m_context->Logging->Error("[SceneConstruct] Active registry is null for scene='{}', discarding",
                                  sceneData.sceneName);
        return;
    }

    // 2026-08-17：桶分层回调触发点已删除（SetOnSceneConstructReadyCallback 随桶分层移除——
    // 构建器 SetBucketBaseOffset 已清理，renderers 材质数组不再用于 base offset 计算）

    // 在构造新场景实体之前，先恢复当前活跃 Tab 的全局管理器状态
    // 目的是抵消 SceneTaskOrchestrator::OnDependenciesLoaded 中过早设置的
    // SkyboxManager/WaterManager 全局状态，避免环境光闪烁
    //
    // 注意：光源必须在此 ApplyTabState（含 LightManager::Clear）之前捕获，
    //       否则 LightManager 被清空后 snap.lightDescs 将捕获到空列表
    {
        // 预先捕获当前 LightManager 中的光源到快照
        auto &lm = DX12Engine::Renderer::LightManager::GetInstance();
        auto &snap_pre = SceneSnapshotAt(tabIndex);
        snap_pre.lightDescs.clear();
        auto captureLights = [&](DX12Engine::Renderer::LightType type) {
            uint32_t count = lm.GetLightCount(type);
            for (uint32_t i = 0; i < count; ++i) {
                auto *light = lm.GetLight(type, i);
                if (!light)
                    continue;
                DX12Engine::Resource::LightDesc ld;
                switch (type) {
                case DX12Engine::Renderer::LightType::Directional:
                    ld.type = "directional";
                    break;
                case DX12Engine::Renderer::LightType::Point:
                    ld.type = "point";
                    break;
                case DX12Engine::Renderer::LightType::Spot:
                    ld.type = "spot";
                    break;
                }
                ld.color = {light->Strength.x, light->Strength.y, light->Strength.z};
                ld.intensity = light->Strength.w;
                ld.range = light->Range;
                ld.falloffStart = light->FalloffStart;
                ld.falloffEnd = light->FalloffEnd;
                ld.spotPower = light->SpotPower;
                ld.castsShadow = light->CastShadow;
                ld.shadowBias = light->ShadowBias;
                snap_pre.lightDescs.push_back(std::move(ld));
            }
        };
        captureLights(DX12Engine::Renderer::LightType::Directional);
        captureLights(DX12Engine::Renderer::LightType::Point);
        captureLights(DX12Engine::Renderer::LightType::Spot);
    }
    ApplyTabState(ActiveSceneIndex());

    SceneSnapshot &snap = SceneSnapshotAt(tabIndex);

    // 缓存场景环境数据（天空盒、环境光）
    if (sceneData.skybox.has_value())
        snap.skybox = *sceneData.skybox;
    if (sceneData.environment.has_value())
        snap.environment = *sceneData.environment;

    // 场景级环境参数（2026-12-03 B1 快照补全）：加载时缓存，切换 Tab 时用于恢复
    snap.fog = sceneData.sceneEnvironment.fog;
    snap.weather = sceneData.sceneEnvironment.weather;
    snap.hdr = sceneData.sceneEnvironment.hdr;

    // 缓存天空盒 GPU 句柄（Tab 切换时重建天空盒用）
    if (sceneData.skyboxTextureHandle.IsValid())
        snap.skyboxTextureHandle = sceneData.skyboxTextureHandle;
    if (sceneData.skyboxGeometryHandle.IsValid())
        snap.skyboxGeometryHandle = sceneData.skyboxGeometryHandle;

    // 缓存 GPU 资源映射
    snap.geoMap = sceneData.geoMap;
    snap.matMap = sceneData.matMap;

    // 缓存原始场景资产元数据（用于编辑器 ExportToDescription 重新导出）
    //   2026-12-04：改由编辑器侧记账（发起构建时 AssetBrowser 推来的 desc），CORE 不再转存
    if (m_pendingSceneDesc) {
        snap.dependencies = m_pendingSceneDesc->dependencies;
        snap.materials = m_pendingSceneDesc->materials;
        snap.baseURL = m_pendingSceneDesc->baseURL;
        m_pendingSceneDesc.reset(); // 已被消费
    }
    // 缓存块划分配置（加载时推导/JSON 显式配置；ExportToDescription 保存时固化，下次加载零重算）
    snap.blockConfig = sceneData.blockConfig;
    // 缓存空间索引世界范围（加载时推导/JSON 显式配置；ExportToDescription 保存时固化，
    // Octree 初始化消费——见 S1_SpatialCulling.md §7.5）
    snap.worldConfig = sceneData.worldConfig;

    // 日志：快照填充前状态
    m_context->Logging->Info("[SceneConstruct] Populating snapshot for tab='{}' (idx={}, sceneId={}): "
                             "skybox={}, env={}, geoMap={}, matMap={}",
                             scenes[tabIndex]->displayName, tabIndex, scenes[tabIndex]->sceneId,
                             sceneData.skybox.has_value(), sceneData.environment.has_value(), sceneData.geoMap.size(),
                             sceneData.matMap.size());

    // 创建实体
    snap.entities.clear();
    snap.entityDescs.clear();
    uint32_t constructed = 0;

    for (const auto &eDesc : sceneData.entities) {
        // Step 1: 创建空实体
        //   **必须建在目标场景自己的 Registry 上**（2026-12-03 修复 ECS invalid entry 弹窗）：
        //   此前用 m_sceneMgr->CreateEntity() 建在"当前活跃"World，随后却往 registry（目标 World）
        //   上加组件 —— 已开一个场景再加载第二个场景时两者不是同一个 Registry，
        //   底层 ECS 直接判定实体不属于该表 → 弹窗。
        const ECS::Entity newEntity = registry->CreateEntity();
        const uint64_t handle = static_cast<uint64_t>(newEntity);
        auto entity = newEntity;

        // Step 2: 生成器创建组件（装配实现定义在本编辑器内）
        ConstructEntity(entity, eDesc, sceneData.geoMap, sceneData.matMap, sceneData.sceneEnvironment, registry,
                        m_context);

        // 缓存 EntityDesc（用于编辑器导出）
        m_entityDescs[handle] = eDesc;

        // 记录到当前 Tab 的快照
        snap.entities.push_back(handle);
        snap.entityDescs.push_back(eDesc);

        constructed++;
    }

    // 确保 NextPersistentId 超过所有已恢复 ID（避免新建实体与 JSON 恢复的 ID 碰撞）
    {
        uint64_t maxPid = 0;
        auto nameView = registry->view<NameComponent>();
        for (auto ent : nameView) {
            auto &nc = nameView.get<NameComponent>(ent);
            if (nc.persistentId > maxPid)
                maxPid = nc.persistentId;
        }
        if (maxPid > 0) {
            ECS::SeedPersistentId(maxPid + 1);
        }
    }

    // Phase C：自动划分（按 blockConfig.cellSize 区块分组——创建区块父实体 + BlockComponent{childEntities,
    // clusterBounds}） 区块父实体持子实体列表（父子关系内建，参考大型引擎 UE AttachChildren/Unity children）；
    // 子实体独立可编辑，仅粗剔除用 clusterBounds；forceVisible 绕过剔除（开发者自定义强制内容）
    // 块大小 = 场景 JSON blockConfig（UE World Partition 模式）：显式配置直接用，缺失时
    // SceneTaskOrchestrator 已按实体世界范围推导（cellSize = clamp(mapExtent/blocksPerAxis)）；兜底 500
    {
        const float blockCellSize =
            (sceneData.blockConfig && sceneData.blockConfig->IsConfigured()) ? sceneData.blockConfig->cellSize : 500.0f;
        struct BlockGroup {
            std::vector<DX12Engine::ECS::Entity> children;
            Math::BoundingAABB bounds;
        };
        std::unordered_map<int64_t, BlockGroup> groups;
        m_memberToBlock.clear(); // 重新划块 → 旧映射作废（成员资格以本次为准）
        auto tfView = registry->view<TransformComponent>();
        for (auto ent : tfView) {
            auto &tc = tfView.get<TransformComponent>(ent);
            const int bx = (int)std::floor(tc.position.x / blockCellSize);
            const int bz = (int)std::floor(tc.position.z / blockCellSize);
            const int64_t key = ((int64_t)bx << 32) | static_cast<uint32_t>(bz);
            auto &g = groups[key];

            // 修复 B：clusterBounds 用成员实际网格包围盒合并（而非 position±1 小盒子——
            // 小盒子导致块实体入格后视锥粗筛 FrustumCullAABB 几乎总被误剔，接近水面时
            // 块内成员/水块消失；与 Editor 八叉树重建同逻辑：中心变换 + 最大缩放 × 半径）
            Math::BoundingAABB memberBounds;
            if (auto *mesh = registry->TryGetComponent<MeshComponent>(ent)) {
                DirectX::XMFLOAT3 center = {0.0f, 0.0f, 0.0f};
                float radius = 0.0f;
                std::visit(
                    [&](const auto &b) {
                        using T = std::decay_t<decltype(b)>;
                        if constexpr (std::is_same_v<T, Math::BoundingAABB>) {
                            center = b.GetCenter();
                            radius = b.GetRadius();
                        } else if constexpr (std::is_same_v<T, Math::BoundingSphere>) {
                            center = b.center;
                            radius = b.radius;
                        } else {
                            Math::BoundingAABB aabb = b.ToAABB();
                            center = aabb.GetCenter();
                            radius = aabb.GetRadius();
                        }
                    },
                    mesh->localBounds);
                DirectX::XMMATRIX worldMat = tc.GetMatrix();
                DirectX::XMVECTOR c = DirectX::XMLoadFloat3(&center);
                c = DirectX::XMVector3TransformCoord(c, worldMat);
                DirectX::XMStoreFloat3(&center, c);
                DirectX::XMVECTOR scaleVec = DirectX::XMVector3Length(
                    DirectX::XMVectorSet(DirectX::XMVectorGetX(worldMat.r[0]), DirectX::XMVectorGetY(worldMat.r[0]),
                                         DirectX::XMVectorGetZ(worldMat.r[0]), 0.0f));
                float maxScale = DirectX::XMVectorGetX(scaleVec);
                scaleVec = DirectX::XMVector3Length(DirectX::XMVectorSet(DirectX::XMVectorGetX(worldMat.r[1]),
                                                                         DirectX::XMVectorGetY(worldMat.r[1]),
                                                                         DirectX::XMVectorGetZ(worldMat.r[1]), 0.0f));
                maxScale = (std::max)(maxScale, DirectX::XMVectorGetX(scaleVec));
                scaleVec = DirectX::XMVector3Length(DirectX::XMVectorSet(DirectX::XMVectorGetX(worldMat.r[2]),
                                                                         DirectX::XMVectorGetY(worldMat.r[2]),
                                                                         DirectX::XMVectorGetZ(worldMat.r[2]), 0.0f));
                maxScale = (std::max)(maxScale, DirectX::XMVectorGetX(scaleVec));
                const float worldRadius = radius * maxScale;
                memberBounds.min = {center.x - worldRadius, center.y - worldRadius, center.z - worldRadius};
                memberBounds.max = {center.x + worldRadius, center.y + worldRadius, center.z + worldRadius};
            } else {
                // 无网格实体（纯 Transform）：position±1 兜底
                memberBounds.min = {tc.position.x - 1.0f, tc.position.y - 1.0f, tc.position.z - 1.0f};
                memberBounds.max = {tc.position.x + 1.0f, tc.position.y + 1.0f, tc.position.z + 1.0f};
            }

            if (g.children.empty()) {
                g.bounds = memberBounds;
            } else {
                g.bounds.min.x = (std::min)(g.bounds.min.x, memberBounds.min.x);
                g.bounds.min.y = (std::min)(g.bounds.min.y, memberBounds.min.y);
                g.bounds.min.z = (std::min)(g.bounds.min.z, memberBounds.min.z);
                g.bounds.max.x = (std::max)(g.bounds.max.x, memberBounds.max.x);
                g.bounds.max.y = (std::max)(g.bounds.max.y, memberBounds.max.y);
                g.bounds.max.z = (std::max)(g.bounds.max.z, memberBounds.max.z);
            }
            g.children.push_back(ent);
        }
        for (const auto &[key, g] : groups) {
            if (g.children.size() < 2)
                continue; // 单实体不成块

            // ── clusterBounds = **cell 空间盒**（2026-12-03 改造）──
            //   x/z 由 cell 边界决定 → 成员在 cell 内运动（物理/动画/Gizmo）**不改变块包围盒、
            //   不需要任何重建**；只有真正跨出 cell（成员出入）才需要事件驱动处理。
            //   y 方向：cell 只按 x/z 划分（见上方分组键），故取成员 Y 并集 + padding；
            //   垂直方向走远时由出界感知路径扩张（EditorPhysicsSystem）。
            const int32_t cellX = static_cast<int32_t>(key >> 32);
            const int32_t cellZ = static_cast<int32_t>(static_cast<uint32_t>(key));
            const float yPad = (std::max)(8.0f, blockCellSize * 0.1f);
            Math::BoundingAABB cellBox;
            cellBox.min = {static_cast<float>(cellX) * blockCellSize, g.bounds.min.y - yPad,
                           static_cast<float>(cellZ) * blockCellSize};
            cellBox.max = {static_cast<float>(cellX + 1) * blockCellSize, g.bounds.max.y + yPad,
                           static_cast<float>(cellZ + 1) * blockCellSize};

            // 同上（2026-12-03 ECS invalid entry 修复）：块实体也必须建在**目标场景自己的 Registry**，
            //   不能走 m_sceneMgr 的"当前活跃 World"，否则组件加到目标表时实体不属于该表 → ECS 弹窗
            const DX12Engine::ECS::Entity blockEntity = registry->CreateEntity();
            const uint64_t blockHandle = static_cast<uint64_t>(blockEntity);
            const auto c = cellBox.GetCenter();
            registry->AddComponent<DX12Engine::ECS::TransformComponent>(blockEntity, DirectX::XMFLOAT3(c.x, c.y, c.z),
                                                                        DirectX::XMFLOAT4(0.0f, 0.0f, 0.0f, 1.0f),
                                                                        DirectX::XMFLOAT3(1.0f, 1.0f, 1.0f), 0.0f);
            DX12Engine::ECS::BlockComponent bc;
            bc.clusterId = static_cast<uint64_t>(key); // 集群标识（区块分组 key）
            bc.memberEntities = g.children;            // 静态成员引用（非父子生命周期——集群大包围盒/可见性）
            bc.clusterBounds = cellBox;                // cell 空间盒（成员在格内运动不失效）
            bc.cellX = cellX;
            bc.cellZ = cellZ;
            bc.cellSize = blockCellSize;
            registry->AddComponent<DX12Engine::ECS::BlockComponent>(blockEntity, std::move(bc));
            // 成员→块映射（2026-12-03）：供"成员出入"感知做 O(1) 查询；
            //   只在划块时重建一次，不随成员运动刷新（运动本身不改变成员资格）。
            for (auto member : g.children)
                m_memberToBlock[static_cast<uint64_t>(member)] = blockHandle;
        }
    }

    // L2a/L2b 旧路径已废弃（2026-08-10 完整清理）：CollectFromBlocks（L2a 块内实例收集，填充
    // 废弃的 GPUInstanceData/m_cpuInstances）与 CreateCullingPipeline（依赖 CollectFromBlocks
    // 计数，m_instanceCount==0 时 return false）从场景加载移除。单实例缓冲合并后实例数据由
    // FrameSync 扁平化（SetFlatInstances → "Instance" 段）驱动，L2b 资源改为首次 SetFlatInstances
    // 实例数就绪后惰性创建（Editor.cpp FrameSync 回调内）。

    m_context->Logging->Info("[SceneConstruct] Scene '{}' constructed: {} entities (switchId={})", sceneData.sceneName,
                             constructed, captureSwitchId);

    // 检测是否为过期回调（用户已切换到另一个场景）
    if (m_sceneSwitchId != captureSwitchId) {
        m_context->Logging->Warn(
            "[SceneEditor] Stale scene construct detected for '{}' (switchId {} != {}), discarding {} entities",
            sceneData.sceneName, captureSwitchId, m_sceneSwitchId, constructed);
        // 释放本次刚创建的实体，避免污染目标场景。
        //   **只动目标 Registry**：绝不能用 m_sceneMgr->RemoveAllEntities()——
        //   每场景独立 World 之后，活跃场景与目标场景不是同一张实体表，那样会把用户正在看的场景清空。
        for (uint64_t handle : snap.entities) {
            registry->DestroyEntity(static_cast<ECS::Entity>(handle));
            m_entityDescs.erase(handle);
        }
        // 清空当前 Tab 的快照
        snap = SceneSnapshot{};
        return;
    }

    // 计算当前场景的内容 hash（加载时的初始状态，用于后续未保存修改检测）
    m_sceneHash = ComputeSceneHash();
    ClearDirty();
    m_context->Logging->Info("[SceneConstruct] Scene hash computed: {}", m_sceneHash);

    // 空间索引重建标记（2026-08-09 时序修复——用户指示）：在此处（ApplyTabState/相机恢复
    // 之前）设置脏状态——此时 ECS 实体已全部构建（数据源就绪），OctreeCullingSystem
    // 下帧 PreCulling 用就绪实体重建（此前在 OnSceneConstructReady 提前 3 秒设置，
    // 重建数据源未就绪 → dynamic extend 后卡死/无实体入格 → 粗筛空 → 无渲染）
    // 2026-08-10 迁移：OctreeSystem → 门面 SpatialIndex()（旧系统文件已删除）
    if (m_context)
        CullingLayer::CullingLayer::GetInstance().SpatialIndex().MarkDirty();

    // [状态注记] 2026-12-05 的"延迟激活"已**回退**：加载完成**不激活、不切 Tab**，
    //   因此这里恢复的是**当前活跃 Tab** 的状态（不是刚加载完的那个；用户点它时才切换过去）。
    // 应用当前 Tab 的完整状态到全局管理器（天空盒、环境光等）
    ApplyTabState(ActiveSceneIndex());

    // 恢复编辑器状态（从快照读取相机，无缓存时使用默认位置）
    RestoreSnapshotCamera(ActiveSceneIndex());

    // 加载完成，清除加载标志
    m_isLoading = false;

    // 打开状态（S2）：场景构建完成 → 会话落 Ready（陈旧产物已在上方 return，不会误置）
    if (auto *s = m_docMgr ? m_docMgr->FindMutable(sceneData.ownerSessionId) : nullptr) {
        s->loading = false;
        s->openState = EditorDocs::EditorSession::OpenState::Ready;
    }

    // 日志：场景构造完成后的最终状态
    auto &cam = DX12Engine::Renderer::CameraManager::GetInstance().GetMainCamera();
    m_context->Logging->Info("[SceneConstruct] Completed scene='{}': {} entities, "
                             "camera({:.1f},{:.1f},{:.1f}), openTabs={}",
                             sceneData.sceneName, constructed, cam.Position.x, cam.Position.y, cam.Position.z,
                             scenes.size());
}

// ========================================================================
// Tab 状态应用（Clear + Rebuild）
// ========================================================================

// ========================================================================
// 每场景独立 World/Registry 的辅助函数（2026-12-03）—— **当前未接入（已回退）**
//
//   ⚠️ 这三个函数没有任何调用点：该改造在实机暴露了回归（多出默认场景 Tab / 切换后渲染不出内容 /
//      多次切换闪退），已回到"单 World + SceneId 过滤"基线（见 Docs/architecture/scene/SceneWorldIsolation.md
//      的回退注记）。保留实现只为后续**分阶段重试**时不必重写；**不要在验证前直接接回调用点**。
// ========================================================================
DX12Engine::ECS::World *SceneEditor::EnsureWorldForScene(uint64_t sceneId) {
    auto it = m_sceneWorlds.find(sceneId);
    if (it != m_sceneWorlds.end())
        return it->second.get();

    auto world = std::make_unique<DX12Engine::ECS::World>();
    world->Initialize();
    auto *raw = world.get();
    m_sceneWorlds.emplace(sceneId, std::move(world));
    if (m_context && m_context->Logging)
        m_context->Logging->Info("[SceneWorld] Created World for sceneId={}", sceneId);
    return raw;
}

void SceneEditor::DestroySceneWorld(uint64_t sceneId) {
    auto it = m_sceneWorlds.find(sceneId);
    if (it == m_sceneWorlds.end())
        return;
    // 若 SceneMgr 仍绑定在该 World 上：优先切到"当前活跃 Tab"的 World。
    //   **不要直接绑 nullptr**：多个系统每帧都用 `m_sceneMgr->GetRegistry()`（view/取组件），
    //   nullptr 会立刻变成空指针访问。只有在已无其它场景时才置空。
    if (m_sceneMgr && m_sceneMgr->GetWorld() == it->second.get()) {
        DX12Engine::ECS::World *fallback = nullptr;
        const auto scenes = SceneSessions();
        const size_t activeIndex = ActiveSceneIndex();
        if (activeIndex < scenes.size()) {
            const uint64_t activeSceneId = scenes[activeIndex]->sceneId;
            if (activeSceneId != sceneId)
                fallback = EnsureWorldForScene(activeSceneId);
        }
        m_sceneMgr->SetWorld(fallback);
    }
    it->second->Shutdown();
    m_sceneWorlds.erase(it);
    if (m_context && m_context->Logging)
        m_context->Logging->Info("[SceneWorld] Destroyed World for sceneId={}", sceneId);
}

void SceneEditor::ResetEcsDerivedCaches() {
    if (!m_context)
        return;
    // 以 entity 为键的全局派生缓存：entity ID 跨 Registry 会重复 → 任何跨场景沿用都会串味
    if (m_context->RenderSlotCache)
        m_context->RenderSlotCache->Clear();
    // 空间索引：清空 + 置脏（剔除系统在 IsDirty 时按当前 Registry 重建）；
    //   SpatialHashGrid::Clear 内部同时清掉 entity 键的 cullDistance / GTA stamp 表。
    //   注意命名空间：CullingLayer 在 `DX12Engine::CullingLayer`（**不在** Renderer 下）
    auto &spatial = CullingLayer::CullingLayer::GetInstance().SpatialIndex();
    spatial.Clear();
    spatial.MarkDirty();
    // 射线器缓存裸 Registry* → 重新指向当前场景的 Registry
    if (m_context->VisibleRaycaster && m_sceneMgr)
        m_context->VisibleRaycaster->Initialize(m_sceneMgr->GetRegistry());
}

void SceneEditor::ApplyTabState(size_t index) {
    if (!m_initialized)
        return;

    // ── P2b（2026-12-04）：场景 Tab 激活 = 绑定**本 Tab 会话自己的** SceneManager ──
    //   每个场景 Tab 从 P2a 起拥有独立 World；切 Tab 就是把编辑器与全局指针换到那个会话的实例。
    //   找不到会话（旧 Tab / 尚未建）时回退默认实例，保证不会绑空（全局指针被 33 处每帧读取）。
    DX12Engine::Scene::SceneManager *tabMgr = nullptr;
    const auto sessions = SceneSessions();
    if (m_docMgr && index < sessions.size()) {
        if (const auto *session = m_docMgr->Find(sessions[index]->id))
            tabMgr = session->sceneMgr.get();
    }
    if (!tabMgr)
        tabMgr = m_defaultSceneManager;
    if (tabMgr) {
        if (m_context)
            m_context->SceneMgr = tabMgr;
        SetSceneManager(tabMgr);
    }

    if (!m_sceneMgr)
        return;
    if (index >= sessions.size())
        return;

    const SceneSnapshot &snap = SceneSnapshotAt(index);

    // 0. 写回旧 Tab 的场景级环境参数（2026-12-03 B1）：
    //    全局雾/天气/HDR 管理器始终代表**当前活跃 Tab** 的现场，切换前必须把现场存回旧 Tab 快照，
    //    否则"A 的雾/天气/HDR 会串到 B"，且保存 B 时会把 A 的值写进 B 的文件（静默写坏存档）。
    const size_t activeIndex = ActiveSceneIndex();
    if (activeIndex < sessions.size() && activeIndex != index && m_context) {
        auto &prevSnap = SceneSnapshotAt(activeIndex);
        CaptureSceneEnv(m_context->DeviceContext, prevSnap.fog, prevSnap.weather, prevSnap.hdr);
    }

    // 0b/0c 回退（2026-12-03）：每场景独立 World 的"重绑 World + 清空 ECS 派生缓存"已撤下——
    //   单 World 模式下实体跨 Tab 常驻、靠 sceneId 过滤，缓存无需在切换时整体失效。
    //   保留 B1 的场景级环境参数写回/恢复（上一段 CaptureSceneEnv / 下方 ApplySceneEnv）。

    // 1. Clear 全局管理器状态
    Renderer::SkyboxManager::GetInstance().ClearSkybox();
    Renderer::LightManager::GetInstance().Clear();
    m_sceneMgr->SetSkybox({});
    m_sceneMgr->SetEnvironment({});
    Renderer::Environment::EnvironmentLayer::Get().Water().SetEnvironmentMap({});

    // 2. Rebuild 全局管理器状态
    m_sceneMgr->SetSkybox(snap.skybox);
    m_sceneMgr->SetEnvironment(snap.environment);

    // 2b. 场景级环境参数（2026-12-03 B1）：雾 / 天气 / HDR 与光源同款 Clear→Rebuild
    if (m_context)
        ApplySceneEnv(m_context->DeviceContext, snap.fog, snap.weather, snap.hdr);

    if (snap.skyboxTextureHandle.IsValid() && snap.skyboxGeometryHandle.IsValid()) {
        Renderer::SkyboxManager::GetInstance().SetSkybox(snap.skyboxTextureHandle, snap.skyboxGeometryHandle);

        // 将环境贴图注入 WaterManager
        auto cubeSRV = Renderer::SkyboxManager::GetInstance().GetCubeSRV();
        if (cubeSRV.ptr != 0) {
            Renderer::Environment::EnvironmentLayer::Get().Water().SetEnvironmentMap(cubeSRV);
        }
    }

    // 3. Rebuild 光源（从快照 lightDescs 重建，供首帧使用；后续由 Editor 的 Immediate
    //    回调通过 ECS view + LightManager API 每帧同步更新）
    // 2026-08-13 用户定案（参考 UE/Unity）：光源方向 = Transform.rotation 单一方向源——
    // 快照重建从场景光源实体（entityDescs）的 transform.rotation 计算方向
    // （XMVector3Rotate(forward=(0,0,1), quat)，对齐 Editor.cpp:621-627 主路径），
    // 不另立 direction 字段（避免光源旋转与投射方向两码事）
    std::vector<DirectX::XMFLOAT4> entityLightDirs;
    for (const auto &eDesc : snap.entityDescs) {
        if (!eDesc.light.has_value())
            continue;
        DirectX::XMFLOAT4 dir(0.0f, -1.0f, 0.0f, 0.0f);
        if (eDesc.transform.has_value() && eDesc.transform->rotation.size() >= 4) {
            DirectX::XMVECTOR forward = DirectX::XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f);
            DirectX::XMVECTOR quat = DirectX::XMVectorSet(eDesc.transform->rotation[0], eDesc.transform->rotation[1],
                                                          eDesc.transform->rotation[2], eDesc.transform->rotation[3]);
            DirectX::XMStoreFloat4(&dir, DirectX::XMVector3Rotate(forward, quat));
        }
        entityLightDirs.push_back(dir);
    }
    uint32_t dirIdx = 0;
    for (const auto &ld : snap.lightDescs) {
        DX12Engine::Renderer::Light light = {};
        light.Strength = {ld.color.size() >= 3 ? ld.color[0] : 1.0f, ld.color.size() >= 3 ? ld.color[1] : 1.0f,
                          ld.color.size() >= 3 ? ld.color[2] : 1.0f, ld.intensity};
        light.Range = ld.range.value_or(light.Range);
        light.FalloffStart = ld.falloffStart.value_or(light.FalloffStart);
        light.FalloffEnd = ld.falloffEnd.value_or(light.FalloffEnd);
        light.SpotPower = ld.spotPower.value_or(light.SpotPower);
        light.CastShadow = ld.castsShadow;
        light.ShadowBias = ld.shadowBias.value_or(light.ShadowBias);
        if (ld.type == "directional") {
            light.Type = 0.0f;
            // 方向 = Transform.rotation（单一方向源）；无对应实体时回退垂直向下（up 退化防御已兜底）
            light.Direction = (dirIdx < entityLightDirs.size()) ? entityLightDirs[dirIdx]
                                                                : DirectX::XMFLOAT4(0.0f, -1.0f, 0.0f, 0.0f);
            ++dirIdx;
            DX12Engine::Renderer::LightManager::GetInstance().SetDirectionalLight(light, 0);
        } else if (ld.type == "point") {
            light.Type = 1.0f;
            DX12Engine::Renderer::LightManager::GetInstance().AddPointLight(light);
        } else if (ld.type == "spot") {
            light.Type = 2.0f;
            light.Direction = (dirIdx < entityLightDirs.size()) ? entityLightDirs[dirIdx]
                                                                : DirectX::XMFLOAT4(0.0f, -1.0f, 0.0f, 0.0f);
            ++dirIdx;
            DX12Engine::Renderer::LightManager::GetInstance().AddSpotLight(light);
        }
    }
    // 环境光从场景环境恢复
    {
        const auto &env = snap.environment;
        if (!env.ambientLight.empty()) {
            DX12Engine::Renderer::LightManager::GetInstance().SetAmbientLight(
                {env.ambientLight[0], env.ambientLight[1], env.ambientLight[2], env.ambientLight[3]});
        }
    }

    m_context->Logging->Info("[ApplyTabState] Completed [{}]: skybox={}, env={}, entities={}, lights={}", index,
                             snap.HasSkybox(), snap.HasEnvironment(), snap.entities.size(), snap.lightDescs.size());
}

// ========================================================================
// SceneSnapshot 序列化 —— [P1 已迁出 2026-12-04]
//   实现已搬到 `Core/EditorSnapshot.cpp`：类型提为公共 `EditorSnapshot`，本类内用
//   `using SceneSnapshot = EditorSnapshot;` 别名保持调用点不变；旧实现已删除
//   （原写法带 `SceneEditor::SceneSnapshot::` 限定，与新版重复定义）。
// ========================================================================

// ========================================================================
// 快照保存/恢复（替代旧 EditorStateFile 方法）
// ========================================================================

void SceneEditor::SaveCurrentSnapshotToDisk() {
    const size_t activeIndex = ActiveSceneIndex();
    if (m_cacheRoot.empty() || GetActiveScenePath().empty() || activeIndex >= SceneSessions().size())
        return;

    SceneSnapshot &snap = SceneSnapshotAt(activeIndex);

    // 从 CameraManager 读取当前相机状态写入快照
    auto &camera = DX12Engine::Renderer::CameraManager::GetInstance().GetMainCamera();
    snap.cameraPosition = camera.Position;
    snap.cameraForward = camera.Forward;

    // 从回调获取当前选中实体的 persistentId 写入快照
    if (m_getSelectionCallback)
        snap.selectedEntity = m_getSelectionCallback();

    // 写入磁盘
    std::string cachePath =
        (std::filesystem::path(m_cacheRoot) / GetActiveScenePath().filename().replace_extension(".snapshot.json"))
            .string();
    if (snap.SaveTo(cachePath)) {
        m_context->Logging->Info("[SaveSnapshot] Wrote to '{}'", cachePath);
    } else {
        m_context->Logging->Warn("[SaveSnapshot] FAILED to write '{}'", cachePath);
    }
}

void SceneEditor::RestoreSnapshotCamera(size_t index) {
    if (index >= SceneSessions().size()) {
        m_context->Logging->Warn("[RestoreCamera] index={} >= tabCount={}, fallback to default", index,
                                 SceneSessions().size());
        ResetCameraToDefault();
        return;
    }

    const SceneSnapshot &snap = SceneSnapshotAt(index);

    // 检查快照是否有有效的相机数据
    if (!snap.HasCamera()) {
        m_context->Logging->Info("[RestoreCamera] No camera data in snapshot[{}] (pos=0,0,0), fallback to default",
                                 index);
        ResetCameraToDefault();
        return;
    }

    auto &camera = DX12Engine::Renderer::CameraManager::GetInstance().GetMainCamera();
    camera.Position = snap.cameraPosition;
    camera.Forward = snap.cameraForward;

    // 从 Forward 重建 Right 和 Up 基向量（龙书风格正交基）
    XMVECTOR L = XMLoadFloat3(&camera.Forward);
    L = XMVector3Normalize(L);
    XMStoreFloat3(&camera.Forward, L);

    XMVECTOR worldUp = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    XMVECTOR R = XMVector3Cross(worldUp, L);
    R = XMVector3Normalize(R);
    XMStoreFloat3(&camera.Right, R);

    XMVECTOR U = XMVector3Cross(L, R);
    U = XMVector3Normalize(U);
    XMStoreFloat3(&camera.Up, U);

    DX12Engine::Renderer::CameraManager::GetInstance().UpdateMainCamera();
}

// ========================================================================
// 多 Tab 管理
// ========================================================================

// ── Tab 数据源 = 会话表（T2，2026-12-04）──
//   场景 Tab 顺序 = sceneId 升序：`m_nextSceneId++` 逐次递增分配，
//   升序等价于原先的创建（push_back）顺序；而 unordered_map 自身的迭代序不稳定，不能直接用。
std::vector<EditorDocs::EditorSession *> SceneEditor::SceneSessions() const {
    std::vector<EditorDocs::EditorSession *> sessions;
    if (!m_docMgr)
        return sessions;

    const auto &all = m_docMgr->GetAll();
    sessions.reserve(all.size());
    for (const auto &entry : all) {
        if (entry.second.kind != EditorDocs::SessionKind::Scene)
            continue;
        // 可写指针：部分调用点要写会话字段（如 MarkDirty 写 dirty）
        if (auto *session = m_docMgr->FindMutable(entry.first))
            sessions.push_back(session);
    }
    std::sort(
        sessions.begin(), sessions.end(),
        [](const EditorDocs::EditorSession *a, const EditorDocs::EditorSession *b) { return a->sceneId < b->sceneId; });
    return sessions;
}

EditorSnapshot &SceneEditor::SceneSnapshotAt(size_t index) {
    // 越界容错：返回静态空快照（保持"越界不崩"的语义 —— 调用点大多已自行做 size 检查）。
    //   ⚠️ 这是**可写引用**：越界写会污染进程级共享静态实例（多线程下还是数据竞争）。
    //   约定：**写路径必须自己判边界**，或直接 `ActiveSceneSession()` 取会话的 `scene`；
    //   本重载只服务于"读+可能写"的既有调用点，新增写点请勿依赖它的容错。
    static EditorSnapshot s_emptySnapshot;
    const auto sessions = SceneSessions();
    if (index >= sessions.size())
        return s_emptySnapshot;
    return sessions[index]->scene;
}

const EditorSnapshot &SceneEditor::SceneSnapshotAt(size_t index) const {
    static const EditorSnapshot s_emptySnapshot{};
    const auto sessions = SceneSessions();
    if (index >= sessions.size())
        return s_emptySnapshot;
    return sessions[index]->scene;
}

std::string SceneEditor::GetActiveSceneName() const {
    // [T2c] 替代原 `GetOpenTabs()[GetActiveTabIndex()].name`：Tab 就是会话，名字直接取会话显示名。
    if (const auto *session = ActiveSceneSession())
        return session->displayName;
    return {};
}

// ========================================================================
// [T4 2026-12-04] 视口层 Tab 栏的宿主接口
//   Tab 栏本体已搬到 `Viewports/ViewportTabBar`；这里只回答"脏不脏/怎么关/是否在加载"，
//   视口不持有任何场景语义（保存确认、hash 判定仍在本类）。
// ========================================================================

bool SceneEditor::RequestTabClose(uint64_t sessionId) {
    if (sessionId == 0)
        return false;

    // 会话可能已被销毁 → 视同已关闭
    const auto scenes = SceneSessions();
    const EditorDocs::EditorSession *target = nullptr;
    for (const EditorDocs::EditorSession *session : scenes) {
        if (session->id == sessionId) {
            target = session;
            break;
        }
    }
    if (!target)
        return true;

    // 脏判定沿用原逻辑（内容 hash 与加载时不一致即视为有未保存修改）
    const bool needsSave = (m_sceneHash != 0 && ComputeSceneHash() != m_sceneHash);
    if (needsSave) {
        if (m_context && m_context->Logging)
            m_context->Logging->Info("[CloseTab] Tab '{}' has unsaved changes (hash diff)", target->displayName);
        m_pendingCloseSession = sessionId;
        ImGui::OpenPopup("SaveConfirmPopup");
        return false; // 转保存确认，视口本帧继续画其他 Tab
    }

    CloseTab(sessionId);
    return true; // 已直接关闭
}

bool SceneEditor::IsSceneLoadingEmpty(uint64_t sessionId) const {
    if (!m_isLoading || sessionId == 0 || sessionId != m_activeSessionId)
        return false;
    if (!HasActiveSceneIndex())
        return false;
    const auto &snap = SceneSnapshotAt(ActiveSceneIndex());
    return snap.entities.empty() && !snap.HasSkybox();
}

// [T4 2026-12-04] `SceneEditor::DrawTabBar` 已**搬到视口层**：见 `Viewports/ViewportTabBar.cpp`。
//   Tab 是视口的坐标（3D / 文本 / 音频共用同一份会话表），绘制与切换发起都归视口；
//   本类只保留"宿主回答"接口（`RequestTabClose` / `IsSceneLoadingEmpty` / `IsClosePending`）
//   与保存确认弹窗（脏标记与 hash 判定属场景语义，不下沉）。

// ── 保存确认弹窗（在 EditorLayout 独立绘制回调中渲染，避免 TabBar 上下文问题） ──
void SceneEditor::DrawSaveConfirmPopup() {
    if (m_pendingCloseSession == 0)
        return;
    // T3：待关闭项记的是**会话 id** → 这里解析出会话本身（弹窗期间该会话可能已被销毁 → 解析不到就不画）
    const auto scenes = SceneSessions();
    EditorDocs::EditorSession *tab = nullptr;
    for (EditorDocs::EditorSession *session : scenes) {
        if (session->id == m_pendingCloseSession) {
            tab = session;
            break;
        }
    }
    if (!tab)
        return;
    ImGui::OpenPopup("SaveConfirmPopup");
    if (ImGui::BeginPopupModal("SaveConfirmPopup", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Save changes to \"%s\" before closing?", tab->displayName.c_str());
        ImGui::Separator();

        if (ImGui::Button("Save", ImVec2(120, 0))) {
            // 保存后关闭：临时切换活跃会话到待关闭的会话，确保导出正确的场景数据
            const uint64_t prevActive = m_activeSessionId;
            m_activeSessionId = m_pendingCloseSession;
            std::filesystem::path savePath = tab->path;
            if (savePath.empty()) {
                savePath = std::filesystem::path(m_cacheRoot).parent_path() / (tab->displayName + ".scene.json");
            }
            SaveSceneAs(savePath);
            m_activeSessionId = prevActive;
            const uint64_t closingSessionId = m_pendingCloseSession;
            m_pendingCloseSession = 0;
            ImGui::CloseCurrentPopup();
            CloseTab(closingSessionId);
        }
        ImGui::SameLine();
        if (ImGui::Button("Don't Save", ImVec2(120, 0))) {
            const uint64_t closingSessionId = m_pendingCloseSession;
            m_pendingCloseSession = 0;
            ImGui::CloseCurrentPopup();
            CloseTab(closingSessionId);
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(120, 0))) {
            m_pendingCloseSession = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

// [T3 2026-12-04] 场景会话的激活落地：由视口层经 `EditorUI::ActivateSession` 分发进来。
void SceneEditor::ActivateSceneSession(uint64_t sessionId) {
    if (sessionId == 0)
        return;

    // 先解析目标会话（期间可能已被关闭 → 本次请求作废）
    const auto scenes = SceneSessions();
    EditorDocs::EditorSession *tab = nullptr;
    for (EditorDocs::EditorSession *session : scenes) {
        if (session->id == sessionId) {
            tab = session;
            break;
        }
    }
    if (!tab)
        return;

    // 早退条件必须是"**编辑器与宿主都**认为它已是活跃会话"：
    //   `m_activeSessionId` 只是场景侧的记账，角色 / 资产预览会话激活时**不会**更新它。
    //   若只看它，从角色会话切回上一次活跃的那个场景 Tab 会被误判成"已在该 Tab 上" →
    //   直接 return，既不调 `Activate` 也不换内容，表现为"点场景 Tab 切不回去"。
    const EditorDocs::EditorSession *globalActive = m_docMgr ? m_docMgr->GetActive() : nullptr;
    const bool alreadyActive = (sessionId == m_activeSessionId) &&
                               (globalActive == nullptr || globalActive->id == sessionId);
    if (alreadyActive)
        return; // 编辑器与宿主都已在它上面

    // 先把**会话宿主的全局活跃会话**切到目标：换全局 `SceneMgr` 与编辑器绑定，并触发激活回调。
    //   这一步原先不存在（活跃 Tab 只记在 `SceneEditor` 内部）；T3 起活跃态以会话 id 为准，
    //   两边必须一起走，否则"编辑器认为 A 活跃、宿主认为 B 活跃"。
    //   注：`Activate` 触发的 `SetOnDocumentActivated → SetSceneManager` 与下方 `ApplyTabState`
    //       绑的是同一个实例，`SetSceneManager` 对同指针提前返回（幂等），不会重复重置缓存。
    if (m_docMgr)
        m_docMgr->Activate(sessionId);

    // 保存当前场景的编辑器状态到快照（此刻活跃会话 id 仍是旧值 → 存回旧 Tab）
    SaveCurrentSnapshotToDisk();

    // 更新活跃会话（不清除实体：实体各自住在所属会话的 World 里）
    m_activeSessionId = sessionId;
    // [T2b] 路径与脏标记由目标会话提供，不再写编辑器副本。

    // 如果目标 Tab 无快照，尝试从缓存加载或创建默认空快照
    // [T2c] 非法下标会落到 `SceneSnapshotAt` 的**可写**静态容错实例上 —— 写它会污染进程级共享实例，
    //   所以这里显式判非法后跳过（正常流程刚设过 m_activeSessionId，必为合法）。
    if (!HasActiveSceneIndex())
        return;
    SceneSnapshot &snap = SceneSnapshotAt(ActiveSceneIndex());
    if (snap.entities.empty() && !snap.HasSkybox()) {
        // 快照为空（默认构造），尝试从磁盘缓存加载
        if (!tab->path.empty()) {
            std::string cachePath = (std::filesystem::path(m_cacheRoot) /
                                     std::filesystem::path(tab->path).filename().replace_extension(".snapshot.json"))
                                        .string();
            if (snap.LoadFrom(cachePath)) {
            }
        }
    }

    // 应用新 Tab 的完整状态到全局管理器（Clear + Rebuild 天空盒、环境光等）
    ApplyTabState(ActiveSceneIndex());

    // 恢复编辑器状态（从快照读取相机，无缓存时使用默认位置）
    RestoreSnapshotCamera(ActiveSceneIndex());

    // 同步恢复选中实体（不走事件驱动，避免 1 帧延迟）
    if (m_restoreSelectionCallback) {
        uint64_t persistentId = GetSnapshotSelectedEntity(ActiveSceneIndex());
        m_restoreSelectionCallback(persistentId);
    }

    // 广播 Tab 切换事件
    Event::MessageDispatcher::GetInstance()->PostEvent(Event::TabSwitchedEvent::StaticTypeHash, 0, tab->sceneId,
                                                       Event::EventPriority::P2_Normal);
}

void SceneEditor::CloseTab(uint64_t sessionId) {
    // T2（2026-12-04）：Tab 列表 = 会话表派生 —— 关 Tab 就是销毁会话，不再维护本地列表
    // T3（2026-12-04）：入参改为**会话 id**；这里先解析成派生序下标（其余逻辑仍按下标走）
    const auto scenes = SceneSessions();
    size_t index = SIZE_MAX;
    for (size_t i = 0; i < scenes.size(); i++) {
        if (scenes[i]->id == sessionId) {
            index = i;
            break;
        }
    }
    if (index == SIZE_MAX)
        return;

    EditorDocs::EditorSession *tab = scenes[index];

    m_context->Logging->Info("[SceneEditor] Closing tab: '{}' (path: {})", tab->displayName, tab->path);

    // 保存被关闭 Tab 的快照到磁盘缓存（确保相机等状态持久化）
    if (!m_cacheRoot.empty() && !tab->path.empty()) {
        auto &snap = SceneSnapshotAt(index);
        std::string cachePath = (std::filesystem::path(m_cacheRoot) /
                                 std::filesystem::path(tab->path).filename().replace_extension(".snapshot.json"))
                                    .string();
        if (snap.SaveTo(cachePath)) {
            m_context->Logging->Info("[CloseTab] Saved snapshot for '{}' to '{}'", tab->displayName, cachePath);
        }
    }

    // 如果关闭的是当前活跃 Tab，切换到上一个 Tab（实体已在 Registry 中，不清除）
    // [同源修复] "是否活跃"要按**全局活跃会话**判定：`m_activeSessionId` 只是场景侧记账，
    //   角色/预览会话活跃时它仍是旧场景 → 若只看它，关掉一个**后台**场景 Tab 会误触发"切到邻居"，
    //   把正在看的角色预览顶掉。
    const EditorDocs::EditorSession *closeGlobalActive = m_docMgr ? m_docMgr->GetActive() : nullptr;
    const bool closingActiveTab = (sessionId == m_activeSessionId) &&
                                  (closeGlobalActive == nullptr || closeGlobalActive->id == sessionId);
    if (closingActiveTab && scenes.size() > 1) {
        size_t newIndex = (index == 0) ? 1 : index - 1;
        // 保存当前场景的快照到磁盘
        SaveCurrentSnapshotToDisk();
        // 更新活跃 Tab（不清除实体：各 Tab 的实体住在自己的 World 里；标签过滤已退役）；T3：按会话 id 记账
        m_activeSessionId = scenes[newIndex]->id;
        // [T2b] 路径与脏标记由新活跃会话提供，不再写编辑器副本。
        // 恢复新活跃 Tab 的状态（天空盒、环境光、相机等）
        ApplyTabState(newIndex);
        RestoreSnapshotCamera(newIndex);
        m_context->Logging->Info("[SceneEditor] Switched to tab '{}' after closing current",
                                 scenes[newIndex]->displayName);
    }

    // 从列表中移除 —— T2：Tab 即会话，关 Tab = 销毁会话。
    // P2a（2026-12-04）：每个 Tab 从 P2a 起拥有独立 World，关 Tab 必须释放，
    //   否则 World/SceneManager 及其内部 RenderScene 会随 Tab 反复开合持续累积。
    //   若它正绑在全局指针上，DestroySession 会先回退默认再释放。
    const uint64_t closingSessionId = tab->id;
    if (closingSessionId != 0 && m_docMgr)
        m_docMgr->DestroySession(closingSessionId);

    // P2a（2026-12-04）：该 Tab 的会话已在上方销毁（它拥有自己的 World）——
    //   实体随 World 一起释放，不再需要"留在共享 Registry + 靠 SceneTag 标记"的做法。
    // T2：快照随会话一起消失，原先的"按索引 erase 快照"不再需要。

    // T3：活跃 Tab 按**会话 id** 记账 —— 原先"关闭位置在活跃下标之前 → 活跃下标前移"的修正不再需要
    //   （id 不随会话增删漂移）。只剩"最后一个 Tab 被关闭"这一种收尾情形。
    if (SceneSessions().empty()) {
        // 最后一个 Tab 被关闭 → **先回退默认场景管理器**：
        //   被销毁会话的 World 已随会话释放，若仍绑着它，m_sceneMgr / 全局指针都会悬空
        //   （全局 `SceneMgr` 被 33 处消费者每帧读取）。
        m_activeSessionId = 0;
        if (m_defaultSceneManager) {
            if (m_context)
                m_context->SceneMgr = m_defaultSceneManager;
            SetSceneManager(m_defaultSceneManager);
        }
        if (m_sceneMgr)
            m_sceneMgr->RemoveAllEntities();
        m_entityDescs.clear();
        // 清除全局管理器状态
        DX12Engine::Renderer::SkyboxManager::GetInstance().ClearSkybox();
        m_sceneMgr->SetSkybox({});
        m_sceneMgr->SetEnvironment({});
        // [T2b] 无活跃会话时 GetActiveScenePath()/IsDirty() 自然返回空/未脏，无需清副本。
        m_context->Logging->Info("[SceneEditor] Last tab closed, back to empty state");
    }
    // 如果关闭的是当前活跃 Tab 且已在 SwitchScene 中处理，无需额外操作
}

// ========================================================================
// 获取活跃 Tab 的实体列表
// ========================================================================

const std::vector<uint64_t> &SceneEditor::GetActiveEntities() const {
    static std::vector<uint64_t> s_empty;
    const size_t activeIndex = ActiveSceneIndex();
    if (SceneSessions().size() <= activeIndex)
        return s_empty;
    return SceneSnapshotAt(activeIndex).entities;
}

// ── T3（2026-12-04）：活跃会话 id → 派生序下标 ──
//   场景 Tab 的唯一状态源是会话表；活跃态改记**会话 id**（`m_activeSessionId`，0 = 无），
//   所有"按活跃 Tab 取下标"的调用点统一走这里，下标只在真正需要按下标取（快照/实体列表）时才派生。
//   找不到（无活跃会话 / 会话已被销毁）返回 `kInvalidSceneIndex`（语义 = -1）——
//   0 是合法的第一个 Tab，不能再用它表示"没有"；调用方必须判 `HasActiveSceneIndex()`。
size_t SceneEditor::ActiveSceneIndex() const {
    if (m_activeSessionId == 0)
        return kInvalidSceneIndex;
    const auto sessions = SceneSessions();
    for (size_t i = 0; i < sessions.size(); i++) {
        if (sessions[i]->id == m_activeSessionId)
            return i;
    }
    return kInvalidSceneIndex;
}

// ── T2b（2026-12-04）：路径与脏标记改读**活跃场景会话** ──
//   原先 `m_activeScenePath` / `m_sceneFilePath` / `m_dirty` 是三个 per-Tab 副本，
//   与 `EditorSession::path` / `dirty` 双源并存 → 容易出现"会话改了、编辑器没跟上"。
//   现在统一以会话为准；无活跃场景会话时保持原来的空/未脏语义。

EditorDocs::EditorSession *SceneEditor::ActiveSceneSession() const {
    auto scenes = SceneSessions();
    const size_t activeIndex = ActiveSceneIndex();
    if (activeIndex >= scenes.size())
        return nullptr;
    return scenes[activeIndex];
}

std::filesystem::path SceneEditor::GetActiveScenePath() const {
    if (const auto *session = ActiveSceneSession())
        return std::filesystem::path(session->path);
    return {};
}

std::filesystem::path SceneEditor::GetSceneFilePath() const { return GetActiveScenePath(); }

bool SceneEditor::IsDirty() const {
    if (const auto *session = ActiveSceneSession())
        return session->dirty;
    return false;
}

void SceneEditor::ClearDirty() {
    if (auto *session = ActiveSceneSession())
        session->dirty = false;
}

uint64_t SceneEditor::GetTabSessionIdByPath(const std::string &scenePath) const {
    if (scenePath.empty())
        return 0;
    const std::filesystem::path want = std::filesystem::path(scenePath).lexically_normal();
    for (const auto &session : SceneSessions()) {
        if (std::filesystem::path(session->path).lexically_normal() == want)
            return session->id;
    }
    return 0;
}

uint64_t SceneEditor::GetActiveTabSessionId() const {
    const auto sessions = SceneSessions();
    const size_t activeIndex = ActiveSceneIndex();
    if (sessions.size() <= activeIndex)
        return 0;
    return sessions[activeIndex]->id;
}

uint64_t SceneEditor::GetActiveSceneId() const {
    const auto sessions = SceneSessions();
    const size_t activeIndex = ActiveSceneIndex();
    if (sessions.size() <= activeIndex)
        return 0;
    return sessions[activeIndex]->sceneId;
}

uint64_t SceneEditor::GetBlockOfMember(uint64_t memberHandle) const {
    auto it = m_memberToBlock.find(memberHandle);
    return (it == m_memberToBlock.end()) ? 0ull : it->second;
}

std::optional<DX12Engine::Resource::WorldConfigDesc> SceneEditor::GetWorldConfig() const {
    // Octree 空间索引世界范围（S1_SpatialCulling.md §7.5）：从当前活跃 Tab 快照读取
    // （加载时推导/JSON 显式配置缓存）；未加载/未配置返回 nullopt → 调用方回退默认 + Build 兜底。
    const size_t activeIndex = ActiveSceneIndex();
    if (activeIndex < SceneSessions().size()) {
        const auto &snap = SceneSnapshotAt(activeIndex);
        if (snap.worldConfig && snap.worldConfig->IsConfigured())
            return snap.worldConfig;
    }
    return std::nullopt;
}

// ========================================================================
// 装配实现（原 `Scene/SceneAssembler.cpp`，2026-12-05 并入本编辑器）
//   装配是**消费者**的行为，实现直接定义在消费者处 —— 不再有独立的 xxxxAssembler。
//   注：函数体内仍有 `AssetManager::Load` 的同步加载（`.character` 复合资产展开），
//       那是"迁就内部复合资产"的过渡形态；目前没有递归解析的需要，暂时保留调用。
// ========================================================================
void SceneEditor::ConstructEntity(DX12Engine::ECS::Entity entity, const DX12Engine::Resource::EntityDesc &eDesc,
                                  const std::unordered_map<std::string, DX12Engine::Resource::GeometryHandle> &geoMap,
                                  const std::unordered_map<std::string, DX12Engine::Resource::MaterialHandle> &matMap,
                                  const DX12Engine::Resource::SceneEnvironment &sceneEnv,
                                  DX12Engine::ECS::Registry *registry, DX12Engine::Boot::GameContext *context) {
    // 装配实现内大量使用 Resource / Renderer 的非限定名 —— 只在函数体内引入，避免污染整个文件。
    using namespace DX12Engine::Resource;
    using namespace DX12Engine::Renderer;

    // 2026-12-05 解析下沉：`EntityDesc` 里的引用已由 `SceneLoader` 归一化为**虚拟绝对路径**，
    //   装配层不做任何目录处理；同步 loader 在各自入口统一转物理。
    auto *log = context->Logging;
    auto *geoMgr = context->GeometryResourceManager;

    // 0. NameComponent — 名称与持久化 ID
    {
        ECS::NameComponent nameComp;
        // 优先从 JSON 恢复 persistentId（关系引用的 targetId 基于此匹配）
        // 无 JSON ID 时（如编辑器新建实体），由 NextPersistentId 分配
        if (!eDesc.persistentId.empty()) {
            nameComp.persistentId = std::stoull(eDesc.persistentId, nullptr, 16);
        } else {
            nameComp.persistentId = ECS::NextPersistentId();
        }
        nameComp.name = eDesc.name.empty() ? "Entity" : eDesc.name;
        registry->AddComponent<ECS::NameComponent>(entity, std::move(nameComp));
    }

    // 0a. StaticComponent — 静态实体持久化（v2 方案，见 StaticEntityPersistentBuffer.md）
    //     加载时按 persistentId 从 precomputed 取回烘焙矩阵（基准值，仅首次加载消费）；
    //     运行时依赖 worldDirty / 缓存矩阵 / 持久缓冲地址（Step3 填充）
    {
        const auto &env = sceneEnv;
        const Resource::PrecomputedStaticData *pre = env.precomputed ? &*env.precomputed : nullptr;
        bool isStatic = false;
        ECS::StaticComponent sc;
        if (pre && !eDesc.persistentId.empty()) {
            for (const auto &pi : pre->instances) {
                if (pi.persistentId == eDesc.persistentId) {
                    if (pi.world.size() >= 16)
                        std::memcpy(&sc.cachedWorld, pi.world.data(), sizeof(DirectX::XMFLOAT4X4));
                    if (pi.worldInvTranspose.size() >= 16) {
                        std::memcpy(&sc.cachedWorldInvTranspose, pi.worldInvTranspose.data(),
                                    sizeof(DirectX::XMFLOAT4X4));
                    } else {
                        sc.cachedWorldInvTranspose = sc.cachedWorld; // 均匀缩放：worldInvTranspose = world
                    }
                    sc.worldDirty = false; // 烘焙值就绪，无需运行时重算
                    isStatic = true;
                    break;
                }
            }
        }
        // 未在 precomputed 命中 → 按场景默认动静策略分配（默认 static）
        if (!isStatic && env.entityMotionPolicy == "static")
            isStatic = true;
        // 物理驱动实体（dynamic / kinematic）**不参与静态烘焙**（2026-12-03）：
        //   静态路径会用 cachedWorld / cachedWorldBounds 代替实时 Transform，
        //   而物理每帧改写 Transform → 剔除包围盒与碰撞位置不一致（RenderDoc 里 1 帧有 1 帧无）。
        if (isStatic && eDesc.physics) {
            const auto &motion = eDesc.physics->motion;
            if (motion == "dynamic" || motion == "kinematic")
                isStatic = false;
        }
        if (isStatic)
            registry->AddComponent<ECS::StaticComponent>(entity, std::move(sc));
    }

    // 1. Transform
    if (eDesc.transform) {
        const auto &t = *eDesc.transform;
        DirectX::XMFLOAT3 pos(t.position[0], t.position[1], t.position[2]);
        DirectX::XMFLOAT4 rot(
            t.rotation.size() >= 4 ? t.rotation[0] : 0.0f, t.rotation.size() >= 4 ? t.rotation[1] : 0.0f,
            t.rotation.size() >= 4 ? t.rotation[2] : 0.0f, t.rotation.size() >= 4 ? t.rotation[3] : 1.0f);
        DirectX::XMFLOAT3 scl(t.scale[0], t.scale[1], t.scale[2]);
        // 剔除距离（MPD @CullFar，承载于变换组件；缩放联动见 TransformComponent::GetEffectiveCullDistance）
        registry->AddComponent<ECS::TransformComponent>(entity, pos, rot, scl, t.cullDistance);
    }

    // 2. Mesh
    if (eDesc.mesh) {
        const auto &m = *eDesc.mesh;
        auto it = geoMap.find(m.geometry);
        if (it != geoMap.end() && it->second.IsValid()) {
            GeometryHandle geoHandle = it->second;
            geoMgr->Retain(geoHandle);

            log->Debug("[SceneEditor][Assemble] Entity '{}' mesh geometry='{}' found in geoMap, handle(idx={})",
                       eDesc.name, m.geometry, geoHandle.index);

            ECS::MeshComponent meshComp;
            LODMesh lodMesh;
            lodMesh.lodChain = {geoHandle};
            meshComp.lodMeshHandle = context->LODSystem->RegisterLODMesh(lodMesh);
            meshComp.receivesShadow = m.receivesShadow;
            meshComp.castsShadow = m.castsShadow; // 投射阴影（进入阴影剔除 → 阴影贴图渲染，2026-08-13）

            if (auto *bounds = geoMgr->GetBounds(geoHandle)) {
                meshComp.localBounds = *bounds;
            }

            // 渲染槽位：填充单个 RenderSlotComponent（§4.1b/c/d，Slot.shaderType = 渲染器标记）
            // 取代已废弃的三材质组件分发挂载（§4.1a PBRMaterialComponent 等）
            const std::vector<SubMeshInfo> *subMeshes = geoMgr->GetSubMeshInfo(geoHandle);
            log->Debug("[SceneEditor][Assemble] Entity '{}' GetSubMeshInfo: {} subMeshes (ptr={})", eDesc.name,
                       subMeshes ? subMeshes->size() : 0, (void *)subMeshes);
            ECS::RenderSlotComponent slotComp;
            // 按材质 key 聚合（定案 7.2a，2026-08-08）：同材质的多个子网格区间并入同一槽位，
            // 取消"槽位 i ↔ 子网格 i 一对一"——子网格不应决定槽位/桶粒度（否则桶=子网格数，
            // ExecuteIndirect 命令爆炸）。槽位粒度 = 材质（渲染器），subMeshRanges 聚合多段。
            for (size_t i = 0; i < m.materials.size(); ++i) {
                auto matIt = matMap.find(m.materials[i]);
                if (matIt == matMap.end() || !matIt->second.IsValid()) {
                    log->Warn("[SceneEditor][Assemble] Entity '{}' slot#{}: '{}' NOT FOUND in matMap", eDesc.name, i,
                              m.materials[i]);
                    continue;
                }

                // 路由键：MaterialData.name = .mat shader 字符串（MaterialLoadTask L78）
                const MaterialData *md =
                    context->MaterialMgr ? context->MaterialMgr->GetMaterial(matIt->second) : nullptr;
                ShaderType st = md ? ParseShaderType(md->name) : ShaderType::Unknown;

                // 查找同材质槽位（materials 数量小，线性查找；用索引避免 push_back 失效指针）
                int slotIdx = -1;
                for (size_t j = 0; j < slotComp.slots.size(); ++j) {
                    if (slotComp.slots[j].material == matIt->second) {
                        slotIdx = static_cast<int>(j);
                        break;
                    }
                }
                if (slotIdx < 0) {
                    ECS::RenderSlot newSlot;
                    newSlot.material = matIt->second;
                    newSlot.shaderType = st;
                    slotComp.slots.push_back(std::move(newSlot));
                    slotIdx = static_cast<int>(slotComp.slots.size() - 1);
                }

                log->Debug("[SceneEditor][Assemble] Entity '{}' slot#{}: material='{}' handleIdx={} shaderType={}",
                           eDesc.name, i, m.materials[i], matIt->second.index, static_cast<int>(st));

                // 子网格区间并入该材质槽（同材质多子网格 → subMeshRanges 多段聚合）
                if (subMeshes && i < subMeshes->size()) {
                    slotComp.slots[slotIdx].subMeshRanges.push_back(
                        {(*subMeshes)[i].startIndex, (*subMeshes)[i].indexCount});
                    log->Debug("[SceneEditor][Assemble] Entity '{}' slot#{}: subMeshRange({},{}) from GetSubMeshInfo",
                               eDesc.name, i, (*subMeshes)[i].startIndex, (*subMeshes)[i].indexCount);
                } else if (subMeshes && !subMeshes->empty()) {
                    slotComp.slots[slotIdx].subMeshRanges.push_back(
                        {(*subMeshes)[0].startIndex, (*subMeshes)[0].indexCount});
                } else {
                    log->Warn("[SceneEditor][Assemble] Entity '{}' slot#{}: NO submesh info, skipping", eDesc.name,
                              i);
                }
            }
            if (slotComp.IsValid()) {
                registry->AddComponent<ECS::RenderSlotComponent>(entity, std::move(slotComp));
                // §4.1b/c/d：实体 CRUD → 缓存表 MarkDirty（下帧 Builder 检查后重建）
                if (context && context->RenderSlotCache)
                    context->RenderSlotCache->MarkDirty();
            }

            registry->AddComponent<ECS::MeshComponent>(entity, std::move(meshComp));
        } else {
            log->Warn("[SceneEditor][Assemble] Geometry '{}' not found for entity '{}'", m.geometry, eDesc.name);
        }
    }

    // 2s. 蒙皮（2026-12-03 四端补齐）：`skinned` 描述 → SkinnedComponent + 槽位路由改 "skinned" 桶
    //   此前 Desc/from_json/SceneLoader 三端都有、编排器从未消费 → 角色实体只有静态网格、
    //   AnimationAdvancer 拿不到实体 → 动画永远不动。补齐后：骨架/剪辑直接进 ECS，
    //   由 AnimationAdvancer 每帧采样并写 Skinning 段，SkinnedRenderer 在 Opaque 阶段绘制。
    if (eDesc.skinned) {
        const auto &sd = *eDesc.skinned;
        // 2026-12-05：路径已由解析器归一化（虚拟绝对），loader 入口再转物理
        const std::string skelAbs = sd.skeleton;
        const std::string clipAbs = sd.animationClip;
        ECS::SkinnedComponent skinnedComp;
        if (!sd.skeleton.empty() && context && context->SkeletonMgr) {
            skinnedComp.skeletonHandle = context->SkeletonMgr->LoadFromJSON(skelAbs);
            if (!skinnedComp.skeletonHandle.IsValid())
                log->Warn("[SceneEditor][Assemble] Entity '{}': skeleton load FAILED '{}'", eDesc.name, skelAbs);
        }
        if (skinnedComp.skeletonHandle.IsValid() && !sd.animationClip.empty() && context && context->AnimationMgr) {
            if (const auto *skeleton = context->SkeletonMgr->GetSkeleton(skinnedComp.skeletonHandle)) {
                skinnedComp.clip = context->AnimationMgr->LoadFromJSON(clipAbs, skeleton->BoneNames);
                skinnedComp.currentClip = sd.animationClip;
                if (!skinnedComp.clip.IsValid())
                    log->Warn("[SceneEditor][Assemble] Entity '{}': clip load FAILED '{}'", eDesc.name, clipAbs);
            }
        }
        if (skinnedComp.IsValid()) {
            skinnedComp.skeletonPath = sd.skeleton; // 导出端往返留痕
            skinnedComp.clipPath = sd.animationClip;
            registry->AddComponent<ECS::SkinnedComponent>(entity, skinnedComp);
            // 槽位路由：蒙皮网格必须进 "skinned" 桶（SkinnedRenderItemBuilder 只消费该桶）
            if (auto *slotComp = registry->TryGetComponent<ECS::RenderSlotComponent>(entity)) {
                for (auto &slot : slotComp->slots)
                    slot.shaderType = ShaderType::Skinned;
            }
            if (context && context->RenderSlotCache)
                context->RenderSlotCache->MarkDirty();
        } else {
            log->Warn("[SceneEditor][Assemble] Entity '{}': skinned declared but skeleton invalid", eDesc.name);
        }
    }

    // 2t. 角色复合资产（.character，2026-12-03 原子化场景）
    //   展开成与普通实体**完全同构**的组件：Mesh + RenderSlot(skinned) + Skinned。
    //   于是渲染/剔除/阴影/属性卡/大纲都不需要特例——这就是"原子化场景"的落点。
    //   引擎只消费"FBX → 自有格式"的完成品，不做美术工具的事。
    if (eDesc.character && !eDesc.character->asset.empty() && context) {
        // 场景内引用已由解析器归一化；`.character` 内部引用也由 `ParseCharacterFile` 一并展开
        const std::string charPath = eDesc.character->asset;
        Resource::CharacterParseResult charParsed;
        if (!Resource::ParseCharacterFile(charPath, charParsed) || !charParsed.valid) {
            log->Warn("[SceneEditor][Assemble] Entity '{}': .character parse FAILED '{}' ({})", eDesc.name, charPath,
                      charParsed.error);
        } else {
            std::string meshPath, bonePath, clipPath;
            std::vector<std::string> matPaths;
            std::vector<std::string> animPaths;
            for (const auto &dep : charParsed.dependencies) {
                switch (dep.type) {
                case Resource::AssetType::Mesh:
                    meshPath = dep.path;
                    break;
                case Resource::AssetType::Skeleton:
                    bonePath = dep.path;
                    break;
                case Resource::AssetType::Material:
                    matPaths.push_back(dep.path);
                    break;
                case Resource::AssetType::Animation:
                    animPaths.push_back(dep.path); // 与 clipNames 同序
                    break;
                default:
                    break;
                }
            }

            // 初始剪辑：startClip > defaultClip > 第一个
            if (!animPaths.empty()) {
                size_t clipIdx = 0;
                const std::string want =
                    !eDesc.character->startClip.empty() ? eDesc.character->startClip : charParsed.defaultClip;
                if (!want.empty()) {
                    for (size_t i = 0; i < charParsed.clipNames.size() && i < animPaths.size(); ++i) {
                        if (charParsed.clipNames[i] == want) {
                            clipIdx = i;
                            break;
                        }
                    }
                }
                clipPath = animPaths[clipIdx];
            }

            // `.character` 内部引用已由 `ParseCharacterFile` 展开为虚拟绝对路径，装配层不再解析
            const std::string boneAbs = bonePath;
            const std::string clipAbs = clipPath;
            const std::string meshAbs = meshPath;
            std::vector<std::string> matAbsPaths;
            matAbsPaths.reserve(matPaths.size());
            for (const auto &mp : matPaths)
                matAbsPaths.push_back(mp);

            // 骨架 + 剪辑（同步）
            ECS::SkinnedComponent skinnedComp;
            if (!bonePath.empty() && context->SkeletonMgr)
                skinnedComp.skeletonHandle = context->SkeletonMgr->LoadFromJSON(boneAbs);
            if (skinnedComp.skeletonHandle.IsValid() && !clipPath.empty() && context->AnimationMgr) {
                if (const auto *skel = context->SkeletonMgr->GetSkeleton(skinnedComp.skeletonHandle)) {
                    skinnedComp.clip = context->AnimationMgr->LoadFromJSON(clipAbs, skel->BoneNames);
                    skinnedComp.currentClip = clipPath;
                }
            }
            if (!skinnedComp.IsValid())
                log->Warn("[SceneEditor][Assemble] Character '{}': skeleton invalid '{}'", eDesc.name, boneAbs);
            else {
                skinnedComp.skeletonPath = bonePath; // 导出端往返留痕
                skinnedComp.clipPath = clipPath;
                registry->AddComponent<ECS::SkinnedComponent>(entity, skinnedComp);
            }

            // 材质：**必须走 AssetManager（MaterialLoadTask）**，它会解析纹理路径并写入 SRV 索引；
            //   之前直接 ParseMaterialFile + RegisterMaterial 跳过了纹理解析 → 角色"材质丢失（只剩纯色）"。
            //   装配采用计数栅栏：材质 N 个 + 网格 1 个全部完成 → 一次性建槽位/组件（回调均在主线程）。
            auto matHandles = std::make_shared<std::vector<Resource::MaterialHandle>>(matAbsPaths.size());
            auto meshHandle = std::make_shared<Resource::GeometryHandle>(Resource::GeometryHandle::Invalid());
            auto pending = std::make_shared<int>(static_cast<int>(matAbsPaths.size()) + 1);
            const std::string entName = eDesc.name;
            const std::string clipForLog = clipPath;

            auto finalize = [registry, context, log, entity, entName, clipForLog, matHandles, meshHandle]() {
                if (!meshHandle->IsValid()) {
                    log->Warn("[SceneEditor][Assemble] Character '{}': mesh handle invalid (assembly skipped)",
                              entName);
                    return;
                }
                ECS::MeshComponent meshComp;
                LODMesh lodMesh;
                lodMesh.lodChain = {*meshHandle};
                if (context->LODSystem)
                    meshComp.lodMeshHandle = context->LODSystem->RegisterLODMesh(lodMesh);
                meshComp.castsShadow = true;
                meshComp.receivesShadow = true;
                if (auto *bounds = context->GeometryResourceManager->GetBounds(*meshHandle))
                    meshComp.localBounds = *bounds;

                ECS::RenderSlotComponent slotComp;
                const auto *subMeshes = context->GeometryResourceManager->GetSubMeshInfo(*meshHandle);
                // 槽位构造**与 City 场景实体一致**（§7.2a 定案）：按**材质聚合**，
                // 同材质的多个子网格区间并入同一槽位（槽位粒度=材质，不是子网格）。
                size_t validSlots = 0;
                for (size_t i = 0; i < matHandles->size(); ++i) {
                    const auto handle = (*matHandles)[i];
                    if (!handle.IsValid()) {
                        if (log)
                            log->Warn("[SceneEditor][Assemble] Character '{}' slot#{}: material handle INVALID",
                                      entName, i);
                        continue;
                    }
                    int slotIdx = -1;
                    for (size_t j = 0; j < slotComp.slots.size(); ++j) {
                        if (slotComp.slots[j].material == handle) {
                            slotIdx = static_cast<int>(j);
                            break;
                        }
                    }
                    if (slotIdx < 0) {
                        ECS::RenderSlot newSlot;
                        newSlot.material = handle;
                        // 蒙皮网格强制走 "skinned" 桶（材质 name 是 "PBR/Standard"，按材质路由会落到 opaque）
                        newSlot.shaderType = ShaderType::Skinned;
                        slotComp.slots.push_back(std::move(newSlot));
                        slotIdx = static_cast<int>(slotComp.slots.size() - 1);
                    }
                    if (subMeshes && i < subMeshes->size())
                        slotComp.slots[slotIdx].subMeshRanges.push_back(
                            {(*subMeshes)[i].startIndex, (*subMeshes)[i].indexCount});
                    else if (subMeshes && !subMeshes->empty())
                        slotComp.slots[slotIdx].subMeshRanges.push_back(
                            {subMeshes->front().startIndex, subMeshes->front().indexCount});
                    ++validSlots;
                    if (log)
                        log->Info(
                            "[SceneEditor][Assemble] Character '{}' slot#{}: handleIdx={} gpuIndex={} slotRanges={}",
                            entName, i, handle.index,
                            context->MaterialMgr ? context->MaterialMgr->GetGPUIndex(handle) : 0u,
                            slotComp.slots[slotIdx].subMeshRanges.size());
                }
                if (slotComp.IsValid())
                    registry->AddComponent<ECS::RenderSlotComponent>(entity, std::move(slotComp));
                registry->AddComponent<ECS::MeshComponent>(entity, std::move(meshComp));
                if (context->RenderSlotCache)
                    context->RenderSlotCache->MarkDirty();
                log->Info("[SceneEditor][Assemble] Character '{}' assembled: slots={}/{} valid, clip='{}'", entName,
                          validSlots, matHandles->size(), clipForLog);
            };

            auto onOneDone = [pending, finalize]() {
                if (--(*pending) == 0)
                    finalize();
            };

            for (size_t i = 0; i < matAbsPaths.size(); ++i) {
                Resource::AssetManager::GetInstance().Load(
                    matAbsPaths[i], [matHandles, i, onOneDone, log, entName](const Resource::AssetResult &res) {
                        if (res.success && res.materialHandle.IsValid())
                            (*matHandles)[i] = res.materialHandle;
                        else if (log)
                            log->Warn("[SceneEditor][Assemble] Character '{}': material[{}] load FAILED '{}'", entName,
                                      i, res.path);
                        onOneDone();
                    });
            }

            if (!meshAbs.empty()) {
                Resource::AssetManager::GetInstance().Load(
                    meshAbs, [meshHandle, onOneDone, log, entName](const Resource::AssetResult &res) {
                        if (res.success && res.geometryHandle.IsValid())
                            *meshHandle = res.geometryHandle;
                        else if (log)
                            log->Warn("[SceneEditor][Assemble] Character '{}': mesh load FAILED '{}'", entName,
                                      res.path);
                        onOneDone();
                    });
            } else {
                onOneDone(); // 无网格：把网格那一份计数就地减掉
            }
        }
    }

    // 3. Light
    if (eDesc.light) {
        const auto &ld = *eDesc.light;
        ECS::LightComponent lightComp;
        if (ld.type == "directional")
            lightComp.type = 0.0f;
        else if (ld.type == "point")
            lightComp.type = 1.0f;
        else if (ld.type == "spot")
            lightComp.type = 2.0f;
        if (ld.color.size() >= 4) {
            lightComp.strength = {ld.color[0], ld.color[1], ld.color[2], ld.intensity};
        } else if (ld.color.size() >= 3) {
            lightComp.strength = {ld.color[0], ld.color[1], ld.color[2], ld.intensity};
        }
        lightComp.range = ld.range.value_or(lightComp.range);
        if (ld.falloffStart.has_value())
            lightComp.falloffStart = *ld.falloffStart;
        if (ld.falloffEnd.has_value())
            lightComp.falloffEnd = *ld.falloffEnd;
        if (ld.spotPower.has_value())
            lightComp.spotPower = *ld.spotPower;
        lightComp.castShadow = ld.castsShadow;
        if (ld.shadowBias.has_value())
            lightComp.shadowBias = *ld.shadowBias;
        registry->AddComponent<ECS::LightComponent>(entity, std::move(lightComp));
        log->Info("[SceneEditor][Assemble] LightComponent added to '{}': type={} intensity={} range={} falloff={}-{} "
                  "spotPower={} shadow={}",
                  eDesc.name, ld.type, ld.intensity, ld.range.value_or(lightComp.range),
                  ld.falloffStart.value_or(lightComp.falloffStart), ld.falloffEnd.value_or(lightComp.falloffEnd),
                  ld.spotPower.value_or(lightComp.spotPower), ld.castsShadow);
    }

    // 4. Camera
    if (eDesc.camera) {
        const auto &cd = *eDesc.camera;
        ECS::CameraComponent cameraComp;
        cameraComp.fov = cd.fov;
        cameraComp.orthoSize = cd.orthoSize;
        cameraComp.nearPlane = cd.nearPlane;
        cameraComp.farPlane = cd.farPlane;
        cameraComp.isMain = cd.isMain;
        cameraComp.projection =
            (cd.projection == "orthographic") ? ECS::ProjectionType::Orthographic : ECS::ProjectionType::Perspective;
        registry->AddComponent<ECS::CameraComponent>(entity, std::move(cameraComp));
        log->Info("[SceneEditor][Assemble] CameraComponent added to '{}': fov={} orthoSize={} near={} far={} proj={} "
                  "isMain={}",
                  eDesc.name, cd.fov, cd.orthoSize, cd.nearPlane, cd.farPlane, cd.projection, cd.isMain);
    }

    // 4a. ReflectionProbe
    if (eDesc.reflectionProbe) {
        const auto &rd = *eDesc.reflectionProbe;
        ECS::ReflectionProbeComponent probeComp;
        probeComp.captureRange = rd.range;
        probeComp.resolution = rd.resolution;
        probeComp.updatePriority = rd.updatePriority;
        registry->AddComponent<ECS::ReflectionProbeComponent>(entity, std::move(probeComp));
        log->Info("[SceneEditor][Assemble] ReflectionProbeComponent added to '{}': range={} resolution={} priority={}",
                  eDesc.name, rd.range, rd.resolution, rd.updatePriority);
    }

    // 4b. Relationships（实体关系）
    for (const auto &rd : eDesc.relationships) {
        ECS::RelationshipKind kind = ECS::RelationshipKind::Parent;
        if (rd.kind == "socket")
            kind = ECS::RelationshipKind::Socket;
        else if (rd.kind == "group")
            kind = ECS::RelationshipKind::Group;
        else if (rd.kind == "follow")
            kind = ECS::RelationshipKind::Follow;

        ECS::RelationshipComponent relComp;
        relComp.targetId = rd.targetId;
        relComp.kind = kind;
        registry->AddComponent<ECS::RelationshipComponent>(entity, std::move(relComp));

        if (kind == ECS::RelationshipKind::Socket && !rd.socketName.empty()) {
            ECS::SocketAttachmentComponent socketComp;
            socketComp.socketName = rd.socketName;
            registry->AddComponent<ECS::SocketAttachmentComponent>(entity, std::move(socketComp));
        }
    }

    // 5p. 物理组件（2026-12-03 首段）：`physics`/`collider` 任一存在即挂组件，
    //     实际建体由 `PhysicsWorld::SyncFromECS` 在第一次看到该实体时完成（ECS 是唯一数据源）。
    if (eDesc.physics || eDesc.collider) {
        ECS::RigidBodyComponent rb;
        if (eDesc.physics) {
            const auto &pd = *eDesc.physics;
            rb.motion = (pd.motion == "static")
                            ? ECS::BodyMotion::Static
                            : (pd.motion == "kinematic" ? ECS::BodyMotion::Kinematic : ECS::BodyMotion::Dynamic);
            rb.mass = pd.mass;
            rb.friction = pd.friction;
            rb.restitution = pd.restitution;
            rb.linearDamping = pd.linearDamping;
            rb.angularDamping = pd.angularDamping;
            rb.allowSleeping = pd.allowSleeping;
            rb.useGravity = pd.useGravity;
            rb.layer = static_cast<uint32_t>(pd.layer < 0 ? 0 : pd.layer);
        } else {
            // 只有 collider 没写 physics → 视为静态碰撞体（最符合直觉：地形/墙）
            rb.motion = ECS::BodyMotion::Static;
            rb.layer = 0;
        }
        registry->AddComponent<ECS::RigidBodyComponent>(entity, rb);

        ECS::ColliderComponent col;
        if (eDesc.collider) {
            const auto &cd = *eDesc.collider;
            col.shape = (cd.shape == "sphere") ? ECS::ColliderShape::Sphere : ECS::ColliderShape::Box;
            if (cd.halfExtents.size() >= 3)
                col.halfExtents = {cd.halfExtents[0], cd.halfExtents[1], cd.halfExtents[2]};
            col.radius = cd.radius;
            if (cd.localOffset.size() >= 3)
                col.localOffset = {cd.localOffset[0], cd.localOffset[1], cd.localOffset[2]};
            col.layer = static_cast<uint32_t>(cd.layer < 0 ? 0 : cd.layer);
            col.isTrigger = cd.isTrigger;

            // fit = "mesh"（2026-12-03，**数据显式声明**）：由网格 localBounds 推导半尺寸与局部中心。
            //   引擎不做"自动挂载"决策——只有场景数据写了 `collider.fit = "mesh"` 才走这里；
            //   这样批量给场景内容挂碰撞体不必在 JSON 里写死数字，同时保持"挂不挂/挂什么由数据决定"。
            if (cd.fit == "mesh") {
                if (auto *fitMesh = registry->TryGetComponent<ECS::MeshComponent>(entity)) {
                    Math::BoundingAABB localBox;
                    bool haveBox = false;
                    std::visit(
                        [&](const auto &b) {
                            using T = std::decay_t<decltype(b)>;
                            if constexpr (std::is_same_v<T, Math::BoundingAABB>) {
                                localBox = b;
                                haveBox = true;
                            } else if constexpr (std::is_same_v<T, Math::BoundingSphere>) {
                                localBox.min = {b.center.x - b.radius, b.center.y - b.radius, b.center.z - b.radius};
                                localBox.max = {b.center.x + b.radius, b.center.y + b.radius, b.center.z + b.radius};
                                haveBox = true;
                            } else {
                                localBox = b.ToAABB();
                                haveBox = true;
                            }
                        },
                        fitMesh->localBounds);

                    if (haveBox) {
                        DirectX::XMFLOAT3 fitScale = {1.0f, 1.0f, 1.0f};
                        DirectX::XMFLOAT4 fitRot = {0.0f, 0.0f, 0.0f, 1.0f};
                        if (auto *fitTf = registry->TryGetComponent<ECS::TransformComponent>(entity)) {
                            fitScale = fitTf->scale;
                            fitRot = fitTf->rotation;
                        }
                        const DirectX::XMFLOAT3 boxCenter = localBox.GetCenter();
                        const DirectX::XMFLOAT3 boxExt = localBox.GetExtents(); // 半尺寸
                        DirectX::XMFLOAT3 half = {(std::max)(boxExt.x * std::abs(fitScale.x), 0.01f),
                                                  (std::max)(boxExt.y * std::abs(fitScale.y), 0.01f),
                                                  (std::max)(boxExt.z * std::abs(fitScale.z), 0.01f)};
                        col.halfExtents = half;
                        if (col.shape == ECS::ColliderShape::Sphere) {
                            // 球体：取最大半尺寸作为半径（fit 只保证包住）
                            col.radius = (std::max)({half.x, half.y, half.z});
                        }
                        const DirectX::XMFLOAT3 centerScaled = {boxCenter.x * fitScale.x, boxCenter.y * fitScale.y,
                                                                boxCenter.z * fitScale.z};
                        DirectX::XMFLOAT3 centerRotated = {0.0f, 0.0f, 0.0f};
                        DirectX::XMStoreFloat3(&centerRotated,
                                               DirectX::XMVector3Rotate(DirectX::XMLoadFloat3(&centerScaled),
                                                                        DirectX::XMLoadFloat4(&fitRot)));
                        col.localOffset = centerRotated;
                        // 地面/芯片类碰撞体的世界 Y 微调（数据声明，2026-12-03）：
                        //   实测 mapChip03 顶面 0.047、mapParts00 顶面 0 → 叠层地面站立时会视觉下陷，
                        //   用 `fitBiasY` 把该类盒顶抬到统一地面高度（0 = 不抬）。
                        col.localOffset.y += cd.fitBiasY;
                    }
                }
            }
        }
        registry->AddComponent<ECS::ColliderComponent>(entity, col);
    }

    // 5. 水组件（WaterComponent）— 波浪参数直接写入 ECS，由 WaterManager::CollectFromECS 收集
    if (eDesc.water) {
        const auto &wd = *eDesc.water;

        // 调试：检查 mesh 和 materials 状态
        if (eDesc.mesh) {
            log->Debug("[SceneEditor][Assemble] Water '{}' mesh geometry='{}' materials.size={}", eDesc.name,
                       eDesc.mesh->geometry, eDesc.mesh->materials.size());
        } else {
            log->Debug("[SceneEditor][Assemble] Water '{}' has no mesh component", eDesc.name);
        }

        // 查找材质（MeshDesc 中有 materials[]，用第一个 key 查找 matMap）
        if (eDesc.mesh && !eDesc.mesh->materials.empty()) {
            auto matIt = matMap.find(eDesc.mesh->materials[0]);
            if (matIt != matMap.end() && matIt->second.IsValid()) {
                // 不再创建持久 ObjectConstants CB（§10.5 数据上传铁律：Builder 填 CPU 数据，
                // FrameSync 每帧 RingBuffer 上传，禁止装配期分配 GPU 资源）
                ECS::WaterComponent waterComp;
                waterComp.materialHandle = matIt->second;
                waterComp.amplitude = wd.amplitude;
                waterComp.frequency = wd.frequency;
                waterComp.speed = wd.speed;
                waterComp.direction = wd.direction;
                registry->AddComponent<ECS::WaterComponent>(entity, waterComp);
                log->Info("[SceneEditor][Assemble] WaterComponent added to '{}': wave=({},{},{},{})", eDesc.name,
                          wd.amplitude, wd.frequency, wd.speed, wd.direction);
            }
        } else {
            log->Warn("[SceneEditor][Assemble] Water '{}' has no material, skipped", eDesc.name);
        }
    }

    // 5b. 公告牌组件（BillboardComponent）——纯 VS 展开实例，无几何/子网格
    //     桶模式（规则 24）：同时建 RenderSlotComponent 单槽（shaderType=Billboard），
    //     Builder 走 ForEachBucket("billboard") 消费，不用 ECS view 直接遍历。
    if (eDesc.billboard) {
        const auto &bd = *eDesc.billboard;

        ECS::BillboardMode bm = ECS::BillboardMode::AxisY;
        if (bd.mode == "full")
            bm = ECS::BillboardMode::Full;
        else if (bd.mode == "spherical")
            bm = ECS::BillboardMode::Spherical;
        else if (bd.mode == "xcross")
            bm = ECS::BillboardMode::XCross;

        MaterialHandle billboardMat;
        if (!bd.material.empty()) {
            auto matIt = matMap.find(bd.material);
            if (matIt != matMap.end() && matIt->second.IsValid())
                billboardMat = matIt->second;
            else
                log->Warn("[SceneEditor][Assemble] Billboard '{}': material '{}' not found in scene materials",
                          eDesc.name, bd.material);
        }

        // 尺寸：JSON 未显式给（<=0）→ 由网格 localBounds × |scale| 推导。
        // 这样"声明为公告牌"是数据驱动的组件标签，尺寸不写死在 JSON 里、也不会与网格漂移。
        float bbWidth = bd.width;
        float bbHeight = bd.height;
        if (bbWidth <= 0.0f || bbHeight <= 0.0f) {
            const auto *meshComp = registry->TryGetComponent<ECS::MeshComponent>(entity);
            const auto *xf = registry->TryGetComponent<ECS::TransformComponent>(entity);
            const float sx = xf ? (xf->scale.x < 0.0f ? -xf->scale.x : xf->scale.x) : 1.0f;
            const float sy = xf ? (xf->scale.y < 0.0f ? -xf->scale.y : xf->scale.y) : 1.0f;
            if (meshComp) {
                if (const auto *aabb = std::get_if<Math::BoundingAABB>(&meshComp->localBounds)) {
                    const DirectX::XMFLOAT3 ext = aabb->GetExtents();
                    if (bbWidth <= 0.0f)
                        bbWidth = ext.x * 2.0f * sx;
                    if (bbHeight <= 0.0f)
                        bbHeight = ext.y * 2.0f * sy;
                } else if (const auto *sphere = std::get_if<Math::BoundingSphere>(&meshComp->localBounds)) {
                    if (bbWidth <= 0.0f)
                        bbWidth = sphere->radius * 2.0f * sx;
                    if (bbHeight <= 0.0f)
                        bbHeight = sphere->radius * 2.0f * sy;
                }
            }
            if (bbWidth <= 0.0f)
                bbWidth = 2.0f;
            if (bbHeight <= 0.0f)
                bbHeight = 4.0f;
        }

        ECS::BillboardComponent bbComp;
        bbComp.materialHandle = billboardMat;
        bbComp.width = bbWidth;
        bbComp.height = bbHeight;
        bbComp.mode = bm;
        bbComp.minDistance = bd.minDistance;
        bbComp.maxDistance = bd.maxDistance;
        // 纹理走材质（MaterialData.BaseColorTexIndex）——专用公告牌 Texture2DArray 的供给链尚未建立，
        // 因此 textureArrayIndex 恒 0、textureHandle 暂不解析（Builder 以材质有效性为准）
        bbComp.textureArrayIndex = 0;
        registry->AddComponent<ECS::BillboardComponent>(entity, bbComp);

        if (billboardMat.IsValid()) {
            if (registry->HasComponent<ECS::RenderSlotComponent>(entity)) {
                // 数据约定：公告牌实体不应再有 PBR 材质槽（否则只会被网格路径绘制、公告牌不生效）。
                // 出现即说明场景数据里 mesh.materials 没清空——按数据错误提示，不静默双建。
                log->Warn(
                    "[SceneEditor][Assemble] Billboard '{}': 实体已有 RenderSlotComponent（mesh.materials 非空）→ "
                    "PBR 槽优先，公告牌不生效；请在场景数据中清空该实体的 mesh.materials",
                    eDesc.name);
            } else {
                ECS::RenderSlotComponent slotComp;
                ECS::RenderSlot slot;
                slot.material = billboardMat;
                slot.shaderType = ShaderType::Billboard;
                // subMeshRanges 留空：公告牌没有几何，Builder 按实例缓冲 + VS 展开绘制
                slotComp.slots.push_back(std::move(slot));
                registry->AddComponent<ECS::RenderSlotComponent>(entity, std::move(slotComp));
                log->Info("[SceneEditor][Assemble] Billboard '{}': mode={} {}x{} material='{}' → slot(billboard)",
                          eDesc.name, bd.mode, bd.width, bd.height, bd.material);
            }
        } else {
            log->Warn(
                "[SceneEditor][Assemble] Billboard '{}': 无有效材质 → 不建渲染槽（仅保留 BillboardComponent）",
                eDesc.name);
        }
    }

    // 6. 标签组件（天空盒已移至 OnDependenciesLoaded 通过 SkyboxManager 设置，不在实体中）
    if (eDesc.opaque)
        registry->AddComponent<ECS::OpaqueTag>(entity);
    if (eDesc.transparent)
        registry->AddComponent<ECS::TransparentTag>(entity);

    // 7. 递归 children
    for (const auto &childDesc : eDesc.children) {
        ECS::Entity child = registry->CreateEntity();
        ConstructEntity(child, childDesc, geoMap, matMap, sceneEnv, registry, context);
    }
}

// ========================================================================
// 统一打开入口的 handler（2026-12-05，R9）
//   `.scene` / `.json` 与其它文件**同一入口**：`AssetBrowser → Open → 帧同步点 → 本类 parse/build`。
//   资源浏览器不再自己 `SceneLoader`、也不再持有编排器（`m_sceneCtor` 已迁入本类）。
// ========================================================================
void SceneEditor::RegisterDocumentHandlers(EditorDocs::DocumentOpenService &service) {
    service.RegisterHandler(
        ".scene", EditorDocs::SessionKind::Scene,
        [this](EditorDocs::EditorSession &s) { return ParseSceneDocument(s); },
        [this](EditorDocs::EditorSession &s) { return BuildSceneDocument(s); });
    service.RegisterHandler(
        ".json", EditorDocs::SessionKind::Scene,
        [this](EditorDocs::EditorSession &s) { return ParseSceneDocument(s); },
        [this](EditorDocs::EditorSession &s) { return BuildSceneDocument(s); });
}

/// 阶段 1：解析场景文件 → 暂存 desc（纯 CPU；不建 GPU 资源、不提交构建）
bool SceneEditor::ParseSceneDocument(EditorDocs::EditorSession &session) {
    auto *log = m_context ? m_context->Logging : nullptr;
    const std::string ext = EditorDocs::LowerExtOf(session.path);

    Resource::SceneDescription desc;
    try {
        if (ext == ".scene")
            desc = Resource::SceneLoader::LoadFromFileBinary(session.path);
        else
            desc = Resource::SceneLoader::LoadFromFile(session.path);
    } catch (const std::exception &e) {
        if (log)
            log->Error("[SceneEditor] 场景文件解析失败: {} ({})", session.path, e.what());
        return false;
    }

    // 编辑器侧导出记账（原先由 AssetBrowser 的 desc sink 推过来，现在解析就发生在本类）
    SetPendingSceneDescription(desc);
    m_pendingOpenSceneDesc = std::move(desc);
    if (log)
        log->Info("[SceneEditor][Parse] 场景解析完成: {} (name='{}')", session.path,
                  m_pendingOpenSceneDesc->metadata.name);
    return true;
}

/// 阶段 2：提交场景构建（ownerSessionId = 会话 id → 实体落到该会话自己的 World）
bool SceneEditor::BuildSceneDocument(EditorDocs::EditorSession &session) {
    if (!m_context || !m_pendingOpenSceneDesc)
        return false;
    auto *log = m_context->Logging;

    // 场景切换口径（原 `SwitchScene` 的职责）：序列号、空间索引脏标记、保存旧快照
    m_sceneSwitchId++;
    CullingLayer::CullingLayer::GetInstance().SpatialIndex().MarkDirty();
    SaveCurrentSnapshotToDisk();

    // 会话的 sceneId（快照与 SceneManager 绑定用）+ 从磁盘缓存载入快照
    session.sceneId = m_nextSceneId++;
    const std::string cachePath =
        (std::filesystem::path(m_cacheRoot) /
         std::filesystem::path(session.path).filename().replace_extension(".snapshot.json"))
            .string();
    if (!session.scene.LoadFrom(cachePath)) {
        session.scene = EditorSnapshot{};
        if (log)
            log->Info("[SceneEditor] 场景 '{}' 无快照缓存，使用默认空快照", session.displayName);
    }

    // 加载中 + 在途（S2）：Queued/Opening 期间的重复双击会被入口忽略
    m_isLoading = true;
    session.loading = true;
    session.openState = EditorDocs::EditorSession::OpenState::Opening;
    m_activeSessionId = session.id;

    Resource::SceneDescription desc = std::move(*m_pendingOpenSceneDesc);
    m_pendingOpenSceneDesc.reset();
    const uint64_t ownerSessionId = session.id;
    const std::string sceneName = desc.metadata.name;

    // 编排器由本编辑器持有（消费方拥有）：失败回调只负责落 Failed，成功路径由 OnSceneConstructReady 落 Ready
    m_sceneOrchestrator.LoadScene(
        desc, m_context, Resource::HeapTag::EditorViewport,
        [this, ownerSessionId, sceneName](bool success) {
            if (success)
                return;
            if (auto *s = m_docMgr ? m_docMgr->FindMutable(ownerSessionId) : nullptr) {
                s->loading = false;
                s->openState = EditorDocs::EditorSession::OpenState::Failed;
            }
            m_isLoading = false;
            // 2026-12-05：失败 → 丢弃激活意图 + UI 提示 + **销毁失败会话的数据**
            //   （Tab 一并消失，视口留在原会话；不再像以前那样留一个空 Tab + 空视口）
            if (m_docMgr) {
                m_docMgr->NotifySessionFailed(ownerSessionId, sceneName);
                m_docMgr->EraseSession(ownerSessionId);
            }
            if (m_context && m_context->Logging)
                m_context->Logging->Error("[SceneEditor] 场景加载失败: '{}' (session={})", sceneName, ownerSessionId);
        },
        session.path, DX12Engine::Scene::GENERATOR_TYPE_SCENE_CONSTRUCTOR, ownerSessionId);
    return true;
}

/// 启动默认场景（无文件来源）：原 `EditorAssetManager::LoadSceneDescription` 的职责
void SceneEditor::LoadDefaultSceneDescription(const DX12Engine::Resource::SceneDescription &desc) {
    if (!m_context)
        return;
    m_context->Logging->Info("[SceneEditor] 加载默认场景描述: {}", desc.metadata.name);

    // 与"打开场景文件"同一口径：先切到无文件来源（清活跃会话），再提交构建
    SwitchScene(desc.metadata.name, std::filesystem::path{});
    SetPendingSceneDescription(desc);

    m_sceneOrchestrator.LoadScene(
        desc, m_context, Resource::HeapTag::EditorViewport,
        [this, desc](bool success) {
            if (m_context && m_context->Logging)
                m_context->Logging->Info("[SceneEditor] 默认场景 '{}' 加载{}", desc.metadata.name,
                                         success ? "成功" : "失败");
        },
        "", DX12Engine::Scene::GENERATOR_TYPE_SCENE_CONSTRUCTOR, m_activeSessionId);
}