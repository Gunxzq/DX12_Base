#include "EditorSceneManager.h"
#include "Asset/IO/Loader/SceneDescription.h"
#include "Asset/IO/Loader/SceneLoader.h"
#include "Boot/GameContext.h"
#include "Core/SharedDataStore/SharedDataStore.h"
#include "ECS/Core/Components/Block.h" // BlockComponent（Phase C 区块化：集群父子关系/包围盒/强制可见）
#include "ECS/Core/Components/Camera.h"
#include "ECS/Core/Components/Light.h"
#include "ECS/Core/Components/Misc.h" // StaticComponent（静态实体烘焙）
#include "ECS/Core/Components/Name.h"
#include "ECS/Core/Components/ReflectionProbe.h"
#include "ECS/Core/Components/Relationship.h"
#include "ECS/Core/Components/Render.h"
#include "ECS/Core/Components/Tags.h"
#include "ECS/Core/Components/Transform.h"
#include "ECS/Core/Components/Water.h"
#include "ECS/Core/Registry.h"
#include "EditorStrings.h"
#include "Event/EventTypes.h"
#include "Event/MessageDispatcher.h"
#include "Framework/SystemRegistry.h"
// 2026-08-10 清理：InstanceCullingBuffer.h/OctreeSystem.h 旧系统已删除（MarkDirty 联动改走门面）
#include "Renderer/Core/LODSystem.h"
#include "Renderer/CullingLayer/CullingLayer.h" // 剔除层门面（SpatialIndex().MarkDirty()——L1-b 实体 CRUD/场景切换 → 空间索引重建）
#include "Renderer/Material/MaterialManager.h"
#include "Renderer/PipelineLayer/RenderSlotCache.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Scene/CameraManager.h"
#include "Renderer/Scene/LightManager/LightManager.h"
#include "Renderer/Scene/SkyboxManager.h"
#include "Renderer/Environment/EnvironmentLayer.h" // 大气环境层（统一入口：Fog/Weather/Water）
#include "Renderer/Environment/Fog/FogManager.h"    // 雾：完整类型（GetParams 回写用）
#include <cmath>                                 // std::exp2（HDR 回写时从 GetHdrExposure 反推基础曝光）
#include "Renderer/Environment/Weather/WeatherManager.h" // 导出场景时回写天气/雨参数（sceneEnvironment.weather）
#include "Renderer/Environment/Water/WaterManager.h"
#include "Resource/Manager/GeometryResourceManager.h"
#include "Resource/Texture/TextureManager.h"
#include "Resource/Utils/HashUtils.h"
#include "Scene/SceneConstructor.h"
#include "ThirdParty/imgui/imgui.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <type_traits> // std::is_same_v/decay_t（Phase C clusterBounds 用成员实际包围盒，std::visit）

using namespace DX12Engine;
using namespace DX12Engine::ECS;

using namespace DX12Engine::Event;
using namespace DX12Engine::Scheduler;

// ========================================================================
// 初始化/销毁
// ========================================================================

void EditorSceneManager::Initialize(DX12Engine::Scene::SceneManager *sceneMgr, DX12Engine::Boot::GameContext *context) {
    if (m_initialized)
        return;

    m_sceneMgr = sceneMgr;
    m_context = context;

    // 初始化缓存根目录
    if (context && context->ProjectConfig) {
        m_cacheRoot = (std::filesystem::path(context->GetProjectConfig().Root) / "Content/Cache/Editor").string();
        std::error_code ec;
        std::filesystem::create_directories(m_cacheRoot, ec);
    }

    m_initialized = true;
    m_context->Logging->Info("[EditorSceneManager] Initialized (cache root: {})",
                             m_cacheRoot.empty() ? "none" : m_cacheRoot);
}

void EditorSceneManager::Shutdown() {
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

void EditorSceneManager::RegisterSceneConstructSystem() {
    if (!m_initialized || !m_sceneMgr)
        return;

    SystemRegistry::Register(
        {.name = "EditorSceneConstructSystem",
         .func =
             [this](const MessageContext &ctx) {
                 // payload: 高位 = 生成器类型, 低位 = 任务数据（sceneId）
                 uint32_t generatorType = static_cast<uint32_t>((ctx.payload >> 32) & 0xFFFFFFFF);
                 uint32_t sceneId = static_cast<uint32_t>(ctx.payload & 0xFFFFFFFF);

                 // 只处理 SceneConstructor 的完成事件
                 if (generatorType != DX12Engine::Scene::GENERATOR_TYPE_SCENE_CONSTRUCTOR)
                     return;

                 std::string storeKey = "scene_construct_" + std::to_string(sceneId);
                 m_context->Logging->Info("[EditorSceneConstructSystem] Triggered (id={}, key={})", sceneId, storeKey);

                 auto &store = Core::SharedDataStore::GetInstance();
                 auto sceneData = store.GetTypedData<DX12Engine::Scene::SceneConstructData>(storeKey);
                 if (!sceneData) {
                     m_context->Logging->Error("[EditorSceneConstructSystem] Scene data not found: {}", storeKey);
                     return;
                 }

                 m_context->Logging->Info("[EditorSceneConstructSystem] Found data: entities={}, geoMap={}, matMap={}",
                                          sceneData->entities.size(), sceneData->geoMap.size(),
                                          sceneData->matMap.size());

                 // 构造所有实体
                 OnSceneConstructReady(*sceneData);

                 // 场景实体已加入 Registry → 八叉树重建标记（L1-b：脏才重建，
                 // 此前异步加载完成后未触发 MarkDirty，导致新场景实体从未进入八叉树）
                 // 2026-08-10 迁移：OctreeSystem → 门面 SpatialIndex()（旧系统文件已删除）
                 if (m_context)
                     CullingLayer::CullingLayer::GetInstance().SpatialIndex().MarkDirty();

                 store.RemoveTypedData(storeKey);
             },
         .phase = TaskPhase::EarlyUpdate,
         .threadType = ThreadType::Main,
         .interestedMessages = {Event::GeneratorTaskCompleteEvent::StaticTypeHash}});
}

// ========================================================================
// 场景生命周期管理
// ========================================================================

bool EditorSceneManager::SwitchScene(const std::string &newSceneName, const std::filesystem::path &sceneFilePath) {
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
        m_context->Logging->Warn("[SwitchScene] Empty path, setting activeTabIndex=0");
        m_activeTabIndex = 0;
    } else {
        // 检查是否已在 Tab 列表中
        auto it = std::find_if(m_openTabs.begin(), m_openTabs.end(),
                               [&](const SceneTab &tab) { return tab.filePath == sceneFilePath; });

        if (it != m_openTabs.end()) {
            // 已存在 → 不重复加载，不切换 Tab（由用户点击 Tab 触发切换）
            size_t newIdx = std::distance(m_openTabs.begin(), it);
            m_context->Logging->Info("[SwitchScene] EXISTS tab='{}' (idx={}, sceneId={}), skip (user click to switch)",
                                     it->name, newIdx, it->sceneId);
            return false; // 返回 false，调用方应跳过加载
        }

        // 不存在 → 新建 Tab（仅累加，不自动切换，由用户点击 Tab 触发）
        SceneTab newTab;
        newTab.name = newSceneName;
        newTab.filePath = sceneFilePath;
        newTab.dirty = false;
        newTab.sceneId = m_nextSceneId++;
        m_openTabs.push_back(std::move(newTab));

        // 确保 m_snapshots 与 m_openTabs 对齐
        m_snapshots.resize(m_openTabs.size());

        // 标记异步加载中
        m_isLoading = true;

        // 只有无 Tab 时（首个 Tab）才自动激活
        size_t newIdx = m_openTabs.size() - 1;
        SceneSnapshot &snap = m_snapshots[newIdx];
        if (m_openTabs.size() == 1) {
            m_activeTabIndex = newIdx;
            m_context->Logging->Info("[SwitchScene] First tab, auto-activated: '{}' (idx={})", newSceneName, newIdx);
        } else {
            m_context->Logging->Info("[SwitchScene] Added tab '{}' (idx={}), keeping active tab idx={}", newSceneName,
                                     newIdx, m_activeTabIndex);
        }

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

        m_context->Logging->Info("[SwitchScene] NEW tab='{}' (idx={}, sceneId={})", newSceneName, newIdx,
                                 m_openTabs[newIdx].sceneId);
    }

    // 3. 更新活跃场景追踪
    m_activeScenePath = sceneFilePath;
    m_sceneFilePath = sceneFilePath;
    m_dirty = false;
    return true; // 返回 true，调用方应继续加载场景
}

// ========================================================================
// 场景文件管理
// ========================================================================

void EditorSceneManager::NewScene(const std::string &name) {
    if (!m_initialized)
        return;

    m_context->Logging->Info("[EditorSceneManager] Creating new scene: {}", name);
    m_sceneFilePath.clear();
    m_dirty = false;
    m_entityDescs.clear();

    // 清除所有现有实体
    if (m_sceneMgr)
        m_sceneMgr->RemoveAllEntities();

    // 重置相机到默认位置（新场景无缓存）
    ResetCameraToDefault();
}

void EditorSceneManager::SaveScene() {
    if (!m_initialized)
        return;

    if (m_sceneFilePath.empty()) {
        m_context->Logging->Warn("[EditorSceneManager] No scene file path set, cannot save");
        return;
    }
    SaveSceneAs(m_sceneFilePath);
}

void EditorSceneManager::SaveSceneAs(const std::filesystem::path &filePath) {
    if (!m_initialized)
        return;

    m_context->Logging->Info("[EditorSceneManager] Saving scene to: {}", filePath.string());

    // 导出当前场景为 SceneDescription
    auto desc = ExportToDescription();

    // 序列化为 JSON 并写入文件
    if (!Resource::SceneLoader::SaveToFile(desc, filePath)) {
        m_context->Logging->Error("[EditorSceneManager] Failed to save scene to: {}", filePath.string());
        return;
    }

    m_context->Logging->Info("[EditorSceneManager] Scene saved successfully ({})", filePath.string());
    m_sceneFilePath = filePath;
    m_dirty = false;
}

// ========================================================================
// 脏标记管理
// ========================================================================

void EditorSceneManager::MarkDirty() {
    bool wasClean = !m_dirty;
    m_dirty = true;
    // 同步更新当前活跃 Tab 的脏标记（用于 Tab 标题的 "*" 和关闭确认弹窗）
    if (m_activeTabIndex < m_openTabs.size()) {
        m_openTabs[m_activeTabIndex].dirty = true;
    }
    // 实体内容变化 → 空间索引重建标记（L1-b：脏才重建，静态场景零每帧开销）
    // 2026-08-10 迁移：OctreeSystem → 门面 SpatialIndex()（旧系统文件已删除）
    if (m_context)
        CullingLayer::CullingLayer::GetInstance().SpatialIndex().MarkDirty();
    if (wasClean && m_context) {
        m_context->Logging->Info("[MarkDirty] Scene marked dirty (activeTab={}, tabs={})", m_activeTabIndex,
                                 m_openTabs.size());
    }
}

// ========================================================================
// 场景内容 hash（用于未保存修改检测）
// ========================================================================

uint64_t EditorSceneManager::ComputeSceneHash() const {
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

Resource::EntityDesc *EditorSceneManager::GetMutableEntityDesc(uint64_t entity) {
    auto it = m_entityDescs.find(entity);
    if (it != m_entityDescs.end())
        return &it->second;
    return nullptr;
}

void EditorSceneManager::UpdateEntityDesc(uint64_t entity, const Resource::EntityDesc &newDesc) {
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

    MarkDirty(); // 同步更新 m_dirty + tab.dirty
}

// ========================================================================
// 选中实体状态（Tab 切换时快照读写）
// ========================================================================

void EditorSceneManager::SetGetSelectionCallback(std::function<uint64_t()> callback) {
    m_getSelectionCallback = std::move(callback);
}

void EditorSceneManager::SetRestoreSelectionCallback(std::function<void(uint64_t)> callback) {
    m_restoreSelectionCallback = std::move(callback);
}

uint64_t EditorSceneManager::GetSnapshotSelectedEntity(size_t tabIndex) const {
    if (tabIndex >= m_snapshots.size())
        return 0;
    return m_snapshots[tabIndex].selectedEntity;
}

Resource::SceneDescription EditorSceneManager::ExportToDescription() const {
    Resource::SceneDescription desc;
    desc.version = 1;
    desc.metadata.name = m_sceneFilePath.stem().string();
    if (desc.metadata.name.empty())
        desc.metadata.name = "Untitled";

    // 从当前活跃 Tab 的快照中读取原始资产元数据
    const SceneSnapshot *snap = nullptr;
    if (m_activeTabIndex < m_snapshots.size())
        snap = &m_snapshots[m_activeTabIndex];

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
        desc.sceneEnvironment.weather.wetness = DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Weather().GetWetness();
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

    // 3. 获取当前活跃场景 ID
    uint64_t activeSceneId = GetActiveSceneId();

    // 4. 从 ECS Registry 实时遍历当前场景所有实体（不依赖快照缓存列表）
    //    确保模板创建、编辑等操作后新增的实体也能被导出保存
    auto sceneView = registry->view<NameComponent, SceneTagComponent>();
    std::vector<uint64_t> ecsEntities;
    for (auto ent : sceneView) {
        auto &tag = sceneView.get<SceneTagComponent>(ent);
        if (tag.sceneId != activeSceneId)
            continue;
        ecsEntities.push_back(static_cast<uint64_t>(ent));
    }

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

        // 检查 SceneTagComponent
        auto *tag = registry->TryGetComponent<SceneTagComponent>(entity);
        if (!tag || tag->sceneId != activeSceneId)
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

            // 场景过滤：仅当前活跃场景的实体
            auto *tag = registry->TryGetComponent<SceneTagComponent>(ent);
            if (tag && tag->sceneId != activeSceneId)
                continue;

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

Resource::SceneDescription EditorSceneManager::GetDefaultSceneDescription() {
    Resource::SceneDescription desc;
    desc.version = 1;
    desc.metadata.name = "EditorDefault";
    desc.metadata.description = "Editor default scene with skybox";
    desc.baseURL = "Content";
    desc.sceneEnvironment.ambient.ambientLight = {0.25f, 0.25f, 0.35f, 1.0f};
    desc.sceneEnvironment.skybox = Resource::SkyboxDesc{};
    desc.sceneEnvironment.skybox->texture = "default_sky";
    desc.sceneEnvironment.skybox->geometry = "skybox_geo";
    desc.sceneEnvironment.skybox->color = {0.5f, 0.5f, 0.8f, 1.0f};
    desc.dependencies.textures["default_sky"] = "Textures/StandardCubeMap.dds";
    desc.dependencies.meshes["skybox_geo"] = "Models/cube.dxmesh";
    return desc;
}

// ========================================================================
// 相机配置与默认位置
// ========================================================================

void EditorSceneManager::InitCameraConfig(DX12Engine::Boot::GameContext *context) {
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

    context->Logging->Info("[EditorSceneManager] Camera config initialized (FarPlane={})", mainCamera.FarPlane);
}

void EditorSceneManager::ResetCameraToDefault() {
    if (!m_context || !m_context->CameraMgr)
        return;

    auto &mainCamera = m_context->CameraMgr->GetMainCamera();
    mainCamera.Position = DirectX::XMFLOAT3(4.0f, 34.0f, -6.0f);
    mainCamera.Right = DirectX::XMFLOAT3(1.0f, 0.0f, 0.0f);
    mainCamera.Up = DirectX::XMFLOAT3(0.0f, 1.0f, 0.0f);
    mainCamera.Forward = DirectX::XMFLOAT3(0.0f, 0.0f, 1.0f);
    mainCamera.Rotation = DirectX::XMFLOAT3(0.0f, 0.0f, 0.0f);
    m_context->CameraMgr->UpdateMainCamera();

    m_context->Logging->Info("[EditorSceneManager] Camera reset to default position ({:.1f},{:.1f},{:.1f})",
                             mainCamera.Position.x, mainCamera.Position.y, mainCamera.Position.z);
}

// ========================================================================
// 场景构造完成处理
// ========================================================================

void EditorSceneManager::OnSceneConstructReady(const Scene::SceneConstructData &sceneData) {
    if (!m_sceneMgr)
        return;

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

    auto *registry = m_sceneMgr->GetRegistry();

    // 按文件路径匹配 Tab（而非 m_activeTabIndex 或 sceneName，避免过期回调写入错误 Tab）
    size_t tabIndex = SIZE_MAX;
    for (size_t i = 0; i < m_openTabs.size(); i++) {
        if (!sceneData.sceneFilePath.empty() && std::filesystem::path(m_openTabs[i].filePath).lexically_normal() ==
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

    // 2026-08-17：桶分层回调触发点已删除（SetOnSceneConstructReadyCallback 随桶分层移除——
    // 构建器 SetBucketBaseOffset 已清理，renderers 材质数组不再用于 base offset 计算）

    // 在构造新场景实体之前，先恢复当前活跃 Tab 的全局管理器状态
    // 目的是抵消 SceneConstructor::OnDependenciesLoaded 中过早设置的
    // SkyboxManager/WaterManager 全局状态，避免环境光闪烁
    //
    // 注意：光源必须在此 ApplyTabState（含 LightManager::Clear）之前捕获，
    //       否则 LightManager 被清空后 snap.lightDescs 将捕获到空列表
    {
        // 预先捕获当前 LightManager 中的光源到快照
        auto &lm = DX12Engine::Renderer::LightManager::GetInstance();
        if (m_snapshots.size() <= tabIndex)
            m_snapshots.resize(m_openTabs.size());
        auto &snap_pre = m_snapshots[tabIndex];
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
    ApplyTabState(m_activeTabIndex);

    // 确保 m_snapshots 大小与 m_openTabs 对齐
    if (m_snapshots.size() <= tabIndex)
        m_snapshots.resize(m_openTabs.size());

    SceneSnapshot &snap = m_snapshots[tabIndex];

    // 缓存场景环境数据（天空盒、环境光）
    if (sceneData.skybox.has_value())
        snap.skybox = *sceneData.skybox;
    if (sceneData.environment.has_value())
        snap.environment = *sceneData.environment;

    // 缓存天空盒 GPU 句柄（Tab 切换时重建天空盒用）
    if (sceneData.skyboxTextureHandle.IsValid())
        snap.skyboxTextureHandle = sceneData.skyboxTextureHandle;
    if (sceneData.skyboxGeometryHandle.IsValid())
        snap.skyboxGeometryHandle = sceneData.skyboxGeometryHandle;

    // 缓存 GPU 资源映射
    snap.geoMap = sceneData.geoMap;
    snap.matMap = sceneData.matMap;

    // 缓存原始场景资产元数据（用于编辑器 ExportToDescription 重新导出）
    snap.dependencies = sceneData.originalDependencies;
    snap.materials = sceneData.originalMaterials;
    snap.baseURL = sceneData.baseURL;
    // 缓存块划分配置（加载时推导/JSON 显式配置；ExportToDescription 保存时固化，下次加载零重算）
    snap.blockConfig = sceneData.blockConfig;
    // 缓存空间索引世界范围（加载时推导/JSON 显式配置；ExportToDescription 保存时固化，
    // Octree 初始化消费——见 S1_SpatialCulling.md §7.5）
    snap.worldConfig = sceneData.worldConfig;

    // 日志：快照填充前状态
    m_context->Logging->Info("[SceneConstruct] Populating snapshot for tab='{}' (idx={}, sceneId={}): "
                             "skybox={}, env={}, geoMap={}, matMap={}",
                             m_openTabs[tabIndex].name, tabIndex, m_openTabs[tabIndex].sceneId,
                             sceneData.skybox.has_value(), sceneData.environment.has_value(), sceneData.geoMap.size(),
                             sceneData.matMap.size());

    // 创建实体
    snap.entities.clear();
    snap.entityDescs.clear();
    uint32_t constructed = 0;

    for (const auto &eDesc : sceneData.entities) {
        // Step 1: 创建空实体
        uint64_t handle = m_sceneMgr->CreateEntity();
        auto entity = static_cast<ECS::Entity>(handle);

        // Step 2: 生成器创建组件
        Scene::SceneConstructor::ConstructEntity(entity, eDesc, sceneData.geoMap, sceneData.matMap,
                                                 sceneData.sceneEnvironment, registry, m_context);

        // 缓存 EntityDesc（用于编辑器导出）
        m_entityDescs[handle] = eDesc;

        // Step 3: 添加场景标记组件（用于 Builder 过滤和 Tab 切换时保留实体）
        uint64_t activeSceneId = m_openTabs[tabIndex].sceneId;
        registry->AddComponent<SceneTagComponent>(entity, SceneTagComponent{activeSceneId});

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
    // SceneConstructor 已按实体世界范围推导（cellSize = clamp(mapExtent/blocksPerAxis)）；兜底 500
    {
        const float blockCellSize =
            (sceneData.blockConfig && sceneData.blockConfig->IsConfigured()) ? sceneData.blockConfig->cellSize : 500.0f;
        struct BlockGroup {
            std::vector<DX12Engine::ECS::Entity> children;
            Math::BoundingAABB bounds;
        };
        std::unordered_map<int64_t, BlockGroup> groups;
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
            const uint64_t handle = CreateEntity();
            if (handle == UINT64_MAX)
                continue;
            auto blockEntity = static_cast<DX12Engine::ECS::Entity>(handle);
            const auto c = g.bounds.GetCenter();
            registry->AddComponent<DX12Engine::ECS::TransformComponent>(blockEntity, DirectX::XMFLOAT3(c.x, c.y, c.z),
                                                                        DirectX::XMFLOAT4(0.0f, 0.0f, 0.0f, 1.0f),
                                                                        DirectX::XMFLOAT3(1.0f, 1.0f, 1.0f), 0.0f);
            DX12Engine::ECS::BlockComponent bc;
            bc.clusterId = static_cast<uint64_t>(key); // 集群标识（区块分组 key）
            bc.memberEntities = g.children;            // 静态成员引用（非父子生命周期——集群大包围盒/可见性）
            bc.clusterBounds = g.bounds;
            registry->AddComponent<DX12Engine::ECS::BlockComponent>(blockEntity, std::move(bc));
            // 阶段 1a：块实体补加场景标记（与成员一致——CullingSystem 按 sceneId 过滤 +
            // 关闭 Tab 时随场景销毁；缺失会导致块实体 sceneId=0 被活跃场景过滤掉/泄漏）
            registry->AddComponent<SceneTagComponent>(blockEntity, SceneTagComponent{m_openTabs[tabIndex].sceneId});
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
            "[EditorSceneManager] Stale scene construct detected for '{}' (switchId {} != {}), discarding {} entities",
            sceneData.sceneName, captureSwitchId, m_sceneSwitchId, constructed);
        // 释放刚创建的实体，避免污染当前场景
        for (auto it = m_entityDescs.begin(); it != m_entityDescs.end();) {
            it = m_entityDescs.erase(it);
        }
        m_sceneMgr->RemoveAllEntities();
        // 清空当前 Tab 的快照
        snap = SceneSnapshot{};
        return;
    }

    // 计算当前场景的内容 hash（加载时的初始状态，用于后续未保存修改检测）
    m_sceneHash = ComputeSceneHash();
    m_dirty = false;
    m_context->Logging->Info("[SceneConstruct] Scene hash computed: {}", m_sceneHash);

    // 空间索引重建标记（2026-08-09 时序修复——用户指示）：在此处（ApplyTabState/相机恢复
    // 之前）设置脏状态——此时 ECS 实体已全部构建（数据源就绪），OctreeCullingSystem
    // 下帧 PreCulling 用就绪实体重建（此前在 OnSceneConstructReady 提前 3 秒设置，
    // 重建数据源未就绪 → dynamic extend 后卡死/无实体入格 → 粗筛空 → 无渲染）
    // 2026-08-10 迁移：OctreeSystem → 门面 SpatialIndex()（旧系统文件已删除）
    if (m_context)
        CullingLayer::CullingLayer::GetInstance().SpatialIndex().MarkDirty();

    // 应用当前 Tab 的完整状态到全局管理器（天空盒、环境光等）
    ApplyTabState(m_activeTabIndex);

    // 恢复编辑器状态（从快照读取相机，无缓存时使用默认位置）
    RestoreSnapshotCamera(m_activeTabIndex);

    // 加载完成，清除加载标志
    m_isLoading = false;

    // 日志：场景构造完成后的最终状态
    auto &cam = DX12Engine::Renderer::CameraManager::GetInstance().GetMainCamera();
    m_context->Logging->Info("[SceneConstruct] Completed scene='{}': {} entities, "
                             "camera({:.1f},{:.1f},{:.1f}), openTabs={}",
                             sceneData.sceneName, constructed, cam.Position.x, cam.Position.y, cam.Position.z,
                             m_openTabs.size());
}

// ========================================================================
// Tab 状态应用（Clear + Rebuild）
// ========================================================================

void EditorSceneManager::ApplyTabState(size_t index) {
    if (!m_initialized || !m_sceneMgr)
        return;
    if (index >= m_snapshots.size())
        return;

    const SceneSnapshot &snap = m_snapshots[index];

    // 1. Clear 全局管理器状态
    Renderer::SkyboxManager::GetInstance().ClearSkybox();
    Renderer::LightManager::GetInstance().Clear();
    m_sceneMgr->SetSkybox({});
    m_sceneMgr->SetEnvironment({});
    Renderer::Environment::EnvironmentLayer::Get().Water().SetEnvironmentMap({});

    // 2. Rebuild 全局管理器状态
    m_sceneMgr->SetSkybox(snap.skybox);
    m_sceneMgr->SetEnvironment(snap.environment);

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
// SceneSnapshot 序列化
// ========================================================================

bool EditorSceneManager::SceneSnapshot::SaveTo(const std::filesystem::path &path) const {
    nlohmann::json j;

    // skybox
    if (!skybox.texture.empty()) {
        nlohmann::json sb;
        sb["texture"] = skybox.texture;
        if (!skybox.geometry.empty())
            sb["geometry"] = skybox.geometry;
        if (skybox.color.size() >= 4)
            sb["color"] = {skybox.color[0], skybox.color[1], skybox.color[2], skybox.color[3]};
        j["skybox"] = std::move(sb);
    }

    // environment（2026-12-03 单向数据流）：环境光以 **LightManager 运行期值** 为准导出，
    //   而不是读场景描述里的旧值——否则"改了环境光却不保存/保存旧值"。
    {
        const auto &ambient = DX12Engine::Renderer::LightManager::GetInstance().GetAmbientLight();
        nlohmann::json env;
        env["ambientLight"] = {ambient.x, ambient.y, ambient.z, ambient.w};
        j["environment"] = std::move(env);
    }

    // camera
    nlohmann::json cam;
    cam["position"] = {cameraPosition.x, cameraPosition.y, cameraPosition.z};
    cam["forward"] = {cameraForward.x, cameraForward.y, cameraForward.z};
    j["camera"] = std::move(cam);

    // hierarchy (parentMap)
    if (!parentMap.empty()) {
        nlohmann::json pm;
        for (auto &[entityId, parentId] : parentMap)
            pm[entityId] = parentId;
        nlohmann::json hier;
        hier["parentMap"] = std::move(pm);
        j["hierarchy"] = std::move(hier);
    }

    // selection
    if (selectedEntity != 0) {
        j["selection"] = selectedEntity;
    }

    // entityDescs — 暂不序列化（由 .scene.json 提供完整数据）
    // 后续可扩展为增量缓存

    // dependencies
    if (!dependencies.meshes.empty() || !dependencies.textures.empty()) {
        nlohmann::json deps;
        if (!dependencies.meshes.empty())
            deps["meshes"] = dependencies.meshes;
        if (!dependencies.textures.empty())
            deps["textures"] = dependencies.textures;
        j["dependencies"] = std::move(deps);
    }

    // baseURL
    if (!baseURL.empty())
        j["baseURL"] = baseURL;

    // 原子写入
    std::string tmpPath = path.string() + ".tmp";
    {
        std::ofstream ofs(tmpPath);
        if (!ofs.is_open())
            return false;
        ofs << j.dump(2);
        ofs.close();
    }
    std::error_code ec;
    std::filesystem::rename(tmpPath, path, ec);
    return !ec;
}

bool EditorSceneManager::SceneSnapshot::LoadFrom(const std::filesystem::path &path) {
    std::ifstream ifs(path);
    if (!ifs.is_open())
        return false;

    nlohmann::json j;
    try {
        ifs >> j;
    } catch (const nlohmann::json::parse_error &) {
        return false;
    }

    // skybox
    if (j.contains("skybox") && j["skybox"].is_object()) {
        auto &sb = j["skybox"];
        if (sb.contains("texture") && sb["texture"].is_string())
            skybox.texture = sb["texture"].get<std::string>();
        if (sb.contains("geometry") && sb["geometry"].is_string())
            skybox.geometry = sb["geometry"].get<std::string>();
        if (sb.contains("color") && sb["color"].is_array() && sb["color"].size() >= 4)
            skybox.color = {sb["color"][0].get<float>(), sb["color"][1].get<float>(), sb["color"][2].get<float>(),
                            sb["color"][3].get<float>()};
    }

    // environment
    if (j.contains("environment") && j["environment"].is_object()) {
        auto &env = j["environment"];
        if (env.contains("ambientLight") && env["ambientLight"].is_array())
            environment.ambientLight = env["ambientLight"].get<std::vector<float>>();
    }

    // camera
    if (j.contains("camera") && j["camera"].is_object()) {
        auto &cj = j["camera"];
        if (cj.contains("position") && cj["position"].is_array() && cj["position"].size() >= 3) {
            cameraPosition.x = cj["position"][0].get<float>();
            cameraPosition.y = cj["position"][1].get<float>();
            cameraPosition.z = cj["position"][2].get<float>();
        }
        if (cj.contains("forward") && cj["forward"].is_array() && cj["forward"].size() >= 3) {
            cameraForward.x = cj["forward"][0].get<float>();
            cameraForward.y = cj["forward"][1].get<float>();
            cameraForward.z = cj["forward"][2].get<float>();
        }
    }

    // hierarchy
    if (j.contains("hierarchy") && j["hierarchy"].is_object()) {
        auto &hj = j["hierarchy"];
        if (hj.contains("parentMap") && hj["parentMap"].is_object()) {
            for (auto &[entityId, parentId] : hj["parentMap"].items()) {
                if (parentId.is_string())
                    parentMap[entityId] = parentId.get<std::string>();
            }
        }
    }

    // selection
    if (j.contains("selection") && j["selection"].is_number_unsigned())
        selectedEntity = j["selection"].get<uint64_t>();

    // dependencies
    if (j.contains("dependencies") && j["dependencies"].is_object()) {
        auto &dj = j["dependencies"];
        if (dj.contains("meshes") && dj["meshes"].is_object())
            dependencies.meshes = dj["meshes"].get<std::unordered_map<std::string, std::string>>();
        if (dj.contains("textures") && dj["textures"].is_object())
            dependencies.textures = dj["textures"].get<std::unordered_map<std::string, std::string>>();
    }

    // baseURL
    if (j.contains("baseURL") && j["baseURL"].is_string())
        baseURL = j["baseURL"].get<std::string>();

    return true;
}
// ========================================================================

// ========================================================================
// 快照保存/恢复（替代旧 EditorStateFile 方法）
// ========================================================================

void EditorSceneManager::SaveCurrentSnapshotToDisk() {
    if (m_cacheRoot.empty() || m_activeScenePath.empty() || m_activeTabIndex >= m_snapshots.size())
        return;

    SceneSnapshot &snap = m_snapshots[m_activeTabIndex];

    // 从 CameraManager 读取当前相机状态写入快照
    auto &camera = DX12Engine::Renderer::CameraManager::GetInstance().GetMainCamera();
    snap.cameraPosition = camera.Position;
    snap.cameraForward = camera.Forward;

    // 从回调获取当前选中实体的 persistentId 写入快照
    if (m_getSelectionCallback)
        snap.selectedEntity = m_getSelectionCallback();

    // 写入磁盘
    std::string cachePath = (std::filesystem::path(m_cacheRoot) /
                             std::filesystem::path(m_activeScenePath).filename().replace_extension(".snapshot.json"))
                                .string();
    if (snap.SaveTo(cachePath)) {
        m_context->Logging->Info("[SaveSnapshot] Wrote to '{}'", cachePath);
    } else {
        m_context->Logging->Warn("[SaveSnapshot] FAILED to write '{}'", cachePath);
    }
}

void EditorSceneManager::RestoreSnapshotCamera(size_t index) {
    if (index >= m_snapshots.size()) {
        m_context->Logging->Warn("[RestoreCamera] index={} >= m_snapshots.size()={}, fallback to default", index,
                                 m_snapshots.size());
        ResetCameraToDefault();
        return;
    }

    const SceneSnapshot &snap = m_snapshots[index];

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

void EditorSceneManager::DrawTabBar(ImTextureID viewportSRV, ImVec2 *outImageMin, ImVec2 *outImageMax) {
    if (m_openTabs.empty()) {
        // 无 Tab 时显示提示
        ImVec2 contentSize = ImGui::GetContentRegionAvail();
        ImDrawList *drawList = ImGui::GetWindowDrawList();
        ImVec2 posMin = ImGui::GetCursorScreenPos();
        ImVec2 posMax = ImVec2(posMin.x + contentSize.x, posMin.y + contentSize.y);
        drawList->AddRectFilled(posMin, posMax, IM_COL32(40, 40, 50, 255));
        ImGui::Dummy(contentSize);

        const char *hint = EditorStrings::Get("viewport_empty_hint", "Open a scene file to start editing");
        ImVec2 textSize = ImGui::CalcTextSize(hint);
        ImVec2 textPos =
            ImVec2(posMin.x + (contentSize.x - textSize.x) * 0.5f, posMin.y + (contentSize.y - textSize.y) * 0.5f);
        drawList->AddText(textPos, IM_COL32(120, 120, 140, 255), hint);
        return;
    }

    // 使用 ImGui TabBar 绘制场景切换标签，图像在 Tab 内容区内渲染
    // 不设置 SetSelected，让 ImGui 内部管理选中状态
    ImGuiTabBarFlags tabBarFlags = ImGuiTabBarFlags_FittingPolicyScroll | ImGuiTabBarFlags_NoTabListScrollingButtons |
                                   ImGuiTabBarFlags_NoCloseWithMiddleMouseButton;

    if (ImGui::BeginTabBar("SceneTabs", tabBarFlags)) {
        for (size_t i = 0; i < m_openTabs.size(); i++) {
            auto &tab = m_openTabs[i];
            std::string label = tab.name;
            if (tab.dirty)
                label += " *";

            // 所有 Tab 均可关闭
            bool opened = true;
            bool isVisible = ImGui::BeginTabItem(label.c_str(), &opened, ImGuiTabItemFlags_NoPushId);

            if (!opened) {
                // 用户点击了 X 关闭按钮
                bool needsSave = (m_sceneHash != 0 && ComputeSceneHash() != m_sceneHash);
                if (needsSave) {
                    m_context->Logging->Info("[CloseTab] Tab '{}' has unsaved changes (hash diff)", tab.name);
                    // 脏 Tab：不立即关闭，延迟处理并弹保存确认
                    m_pendingCloseTab = i;
                    ImGui::OpenPopup("SaveConfirmPopup");
                    ImGui::EndTabItem();
                    // 不 return——让外层 EndTabBar 执行完毕后渲染弹窗
                    continue;
                } else {
                    // 未修改，直接关闭
                    CloseTab(i);
                }
                ImGui::EndTabItem();
                ImGui::EndTabBar();
                return;
            }

            if (isVisible && i != m_activeTabIndex && m_pendingCloseTab == SIZE_MAX) {
                // 用户点击了非活跃 Tab → 标记切换请求，延迟到帧结束后执行
                // 仅在无待处理关闭弹窗时切换，避免关闭确认弹窗未决定就提前切换场景
                m_pendingSwitchTab = i;
            }

            // 在 Tab 内容区内渲染视口图像（只有当前活跃 Tab 的内容区可见）
            if (isVisible && viewportSRV != ImTextureID_Invalid) {
                ImVec2 contentSize = ImGui::GetContentRegionAvail();
                ImGui::Image(viewportSRV, contentSize);

                // 记录图像位置（供工具栏/ImGuizmo 定位使用）
                ImVec2 imageMin = ImGui::GetItemRectMin();
                ImVec2 imageMax = ImGui::GetItemRectMax();
                if (outImageMin)
                    *outImageMin = imageMin;
                if (outImageMax)
                    *outImageMax = imageMax;

                // 异步加载中，显示加载指示器（仅当活跃 Tab 快照为空时，避免全局 m_isLoading 误判）
                if (m_isLoading && i == m_activeTabIndex && m_snapshots.size() > i) {
                    const auto &snap = m_snapshots[i];
                    bool hasContent = !snap.entities.empty() || snap.HasSkybox();
                    if (!hasContent) {
                        ImDrawList *drawList = ImGui::GetWindowDrawList();
                        // 使用上面记录的 imageMin/imageMax
                        drawList->AddRectFilled(imageMin, imageMax, IM_COL32(0, 0, 0, 120));
                        const char *loadingText = "Loading...";
                        ImVec2 textSize = ImGui::CalcTextSize(loadingText);
                        ImVec2 textPos = ImVec2(imageMin.x + (imageMax.x - imageMin.x - textSize.x) * 0.5f,
                                                imageMin.y + (imageMax.y - imageMin.y - textSize.y) * 0.5f);
                        drawList->AddText(textPos, IM_COL32(255, 255, 255, 255), loadingText);
                    }
                }
            }

            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
}

// ── 保存确认弹窗（在 EditorLayout 独立绘制回调中渲染，避免 TabBar 上下文问题） ──
void EditorSceneManager::DrawSaveConfirmPopup() {
    if (m_pendingCloseTab == SIZE_MAX || m_pendingCloseTab >= m_openTabs.size())
        return;
    ImGui::OpenPopup("SaveConfirmPopup");
    if (ImGui::BeginPopupModal("SaveConfirmPopup", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        auto &tab = m_openTabs[m_pendingCloseTab];
        ImGui::Text("Save changes to \"%s\" before closing?", tab.name.c_str());
        ImGui::Separator();

        if (ImGui::Button("Save", ImVec2(120, 0))) {
            // 保存后关闭：临时切换活跃 Tab 到待关闭的 Tab，确保导出正确的场景数据
            size_t prevActive = m_activeTabIndex;
            m_activeTabIndex = m_pendingCloseTab;
            std::filesystem::path savePath = tab.filePath;
            if (savePath.empty()) {
                savePath = std::filesystem::path(m_cacheRoot).parent_path() / (tab.name + ".scene.json");
            }
            SaveSceneAs(savePath);
            m_activeTabIndex = prevActive;
            size_t idx = m_pendingCloseTab;
            m_pendingCloseTab = SIZE_MAX;
            ImGui::CloseCurrentPopup();
            CloseTab(idx);
        }
        ImGui::SameLine();
        if (ImGui::Button("Don't Save", ImVec2(120, 0))) {
            size_t idx = m_pendingCloseTab;
            m_pendingCloseTab = SIZE_MAX;
            ImGui::CloseCurrentPopup();
            CloseTab(idx);
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(120, 0))) {
            m_pendingCloseTab = SIZE_MAX;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void EditorSceneManager::ProcessPendingTabSwitch() {
    if (m_pendingSwitchTab == SIZE_MAX || m_pendingSwitchTab >= m_openTabs.size()) {
        m_pendingSwitchTab = SIZE_MAX;
        return;
    }

    auto &tab = m_openTabs[m_pendingSwitchTab];
    size_t switchIndex = m_pendingSwitchTab;
    m_pendingSwitchTab = SIZE_MAX;

    if (switchIndex == m_activeTabIndex)
        return; // 已在该 Tab 上

    // 保存当前场景的编辑器状态到快照
    SaveCurrentSnapshotToDisk();

    // 更新活跃 Tab 索引（不清除实体，实体通过 SceneTagComponent 标记）
    m_activeTabIndex = switchIndex;
    m_activeScenePath = tab.filePath;
    m_sceneFilePath = tab.filePath;
    m_dirty = tab.dirty;

    // 确保 m_snapshots 与 m_openTabs 对齐
    if (m_snapshots.size() <= m_activeTabIndex) {
        m_snapshots.resize(m_openTabs.size());
    }

    // 如果目标 Tab 无快照，尝试从缓存加载或创建默认空快照
    SceneSnapshot &snap = m_snapshots[m_activeTabIndex];
    if (snap.entities.empty() && !snap.HasSkybox()) {
        // 快照为空（默认构造），尝试从磁盘缓存加载
        if (!tab.filePath.empty()) {
            std::string cachePath = (std::filesystem::path(m_cacheRoot) /
                                     std::filesystem::path(tab.filePath).filename().replace_extension(".snapshot.json"))
                                        .string();
            if (snap.LoadFrom(cachePath)) {
            }
        }
    }

    // 应用新 Tab 的完整状态到全局管理器（Clear + Rebuild 天空盒、环境光等）
    ApplyTabState(m_activeTabIndex);

    // 恢复编辑器状态（从快照读取相机，无缓存时使用默认位置）
    RestoreSnapshotCamera(m_activeTabIndex);

    // 同步恢复选中实体（不走事件驱动，避免 1 帧延迟）
    if (m_restoreSelectionCallback) {
        uint64_t persistentId = GetSnapshotSelectedEntity(m_activeTabIndex);
        m_restoreSelectionCallback(persistentId);
    }

    // 广播 Tab 切换事件
    Event::MessageDispatcher::GetInstance()->PostEvent(Event::TabSwitchedEvent::StaticTypeHash, 0, tab.sceneId,
                                                       Event::EventPriority::P2_Normal);
}

void EditorSceneManager::SetOnLoadSceneCallback(
    std::function<void(const std::string &, const std::filesystem::path &)> callback) {
    m_onLoadScene = std::move(callback);
}

void EditorSceneManager::CloseTab(size_t index) {
    if (index >= m_openTabs.size())
        return;

    auto &tab = m_openTabs[index];

    m_context->Logging->Info("[EditorSceneManager] Closing tab: '{}' (path: {})", tab.name, tab.filePath.string());

    // 保存被关闭 Tab 的快照到磁盘缓存（确保相机等状态持久化）
    if (m_snapshots.size() > index && !m_cacheRoot.empty() && !tab.filePath.empty()) {
        auto &snap = m_snapshots[index];
        std::string cachePath = (std::filesystem::path(m_cacheRoot) /
                                 std::filesystem::path(tab.filePath).filename().replace_extension(".snapshot.json"))
                                    .string();
        if (snap.SaveTo(cachePath)) {
            m_context->Logging->Info("[CloseTab] Saved snapshot for '{}' to '{}'", tab.name, cachePath);
        }
    }

    // 如果关闭的是当前活跃 Tab，切换到上一个 Tab（实体已在 Registry 中，不清除）
    if (index == m_activeTabIndex && m_openTabs.size() > 1) {
        size_t newIndex = (index == 0) ? 1 : index - 1;
        // 保存当前场景的快照到磁盘
        SaveCurrentSnapshotToDisk();
        // 更新活跃 Tab（不清除实体，SceneTagComponent 过滤由 Builder 负责）
        m_activeTabIndex = newIndex;
        m_activeScenePath = m_openTabs[newIndex].filePath;
        m_sceneFilePath = m_openTabs[newIndex].filePath;
        m_dirty = m_openTabs[newIndex].dirty;
        // 恢复新活跃 Tab 的状态（天空盒、环境光、相机等）
        ApplyTabState(newIndex);
        RestoreSnapshotCamera(newIndex);
        m_context->Logging->Info("[EditorSceneManager] Switched to tab '{}' after closing current",
                                 m_openTabs[newIndex].name);
    }

    // 从列表中移除
    m_openTabs.erase(m_openTabs.begin() + index);

    // 清理该 Tab 的缓存状态
    if (m_snapshots.size() > index)
        m_snapshots.erase(m_snapshots.begin() + index);

    // 调整 m_activeTabIndex
    if (index < m_activeTabIndex) {
        m_activeTabIndex--;
    } else if (m_openTabs.empty()) {
        // 最后一个 Tab 被关闭 → 清除所有实体，回到空状态
        m_activeTabIndex = 0;
        m_sceneMgr->RemoveAllEntities();
        m_entityDescs.clear();
        // 清除全局管理器状态
        DX12Engine::Renderer::SkyboxManager::GetInstance().ClearSkybox();
        m_sceneMgr->SetSkybox({});
        m_sceneMgr->SetEnvironment({});
        m_activeScenePath.clear();
        m_sceneFilePath.clear();
        m_dirty = false;
        m_context->Logging->Info("[EditorSceneManager] Last tab closed, back to empty state");
    }
    // 如果关闭的是当前活跃 Tab 且已在 SwitchScene 中处理，无需额外操作
}

// ========================================================================
// 获取活跃 Tab 的实体列表
// ========================================================================

const std::vector<uint64_t> &EditorSceneManager::GetActiveEntities() const {
    static std::vector<uint64_t> s_empty;
    if (m_snapshots.size() <= m_activeTabIndex)
        return s_empty;
    return m_snapshots[m_activeTabIndex].entities;
}

uint64_t EditorSceneManager::GetActiveSceneId() const {
    if (m_openTabs.size() <= m_activeTabIndex)
        return 0;
    return m_openTabs[m_activeTabIndex].sceneId;
}

std::optional<DX12Engine::Resource::WorldConfigDesc> EditorSceneManager::GetWorldConfig() const {
    // Octree 空间索引世界范围（S1_SpatialCulling.md §7.5）：从当前活跃 Tab 快照读取
    // （加载时推导/JSON 显式配置缓存）；未加载/未配置返回 nullopt → 调用方回退默认 + Build 兜底。
    if (m_activeTabIndex < m_snapshots.size()) {
        const auto &snap = m_snapshots[m_activeTabIndex];
        if (snap.worldConfig && snap.worldConfig->IsConfigured())
            return snap.worldConfig;
    }
    return std::nullopt;
}