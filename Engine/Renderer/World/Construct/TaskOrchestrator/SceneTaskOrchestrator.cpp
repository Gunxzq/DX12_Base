#include "SceneTaskOrchestrator.h"
#include "Background/GeometryProceduralTask.h"
#include "Boot/GameContext.h"
#include "ConstructTaskUtils.h"
#include "Core/SharedDataStore/SharedDataStore.h" // 环境产物入库（Step 4b：键见 MakeEnvironmentKey）
#include "Logger/Logger.h"
#include "Renderer/RHI/D3D12DeviceContext.h" // GetDevice / GetCommandManager（程序化几何任务）
#include "Renderer/World/Construct/ConstructData.h"
#include "Resource/AssetManager/AssetManager.h"
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace DX12Engine::Construct {

using namespace DX12Engine::Resource;
using namespace DX12Engine::World;

namespace {

constexpr const char *kLogTag = "SceneTaskOrchestrator";
// 环境产物键统一由 `ConstructIdentity.h` 的 `MakeEnvironmentKey` 提供（本文件不再另建一份）。
//   CORE 不做"环境 → 各管理器"的下发：编排器只把含 GPU 句柄的 `WorldEnvironmentData` 算出来并入库，
//   下发归消费方（编辑器会话：`EditorSession::environment` → `WorldController`）。

/// 天空盒是否需要**程序化生成**几何：没有 mesh key、且声明了 procedural.type
bool NeedsProceduralSkybox(const SceneEnvironment &env) {
    return env.skybox && env.skybox->geometry.empty() && !env.skybox->procedural.type.empty();
}

} // namespace

void SceneTaskOrchestrator::Load(const SceneDescription &desc, Boot::GameContext *context, HeapTag heapTag,
                                 Callback onComplete, const std::string &sceneFilePath, uint32_t genType,
                                 uint64_t ownerSessionId) {
    m_desc = desc;
    m_genType = genType;
    m_ownerSessionId = ownerSessionId;
    m_FilePath = sceneFilePath;
    m_context = context;
    m_heapTag = heapTag;
    m_onComplete = std::move(onComplete);
    m_loading = true;

    // 装配中的环境数据：天空盒程序化几何在**另一个异步阶段**产出句柄 → 先建容器，两阶段共享
    //   2026-12-06：基值改为**全未提供哨兵**（MakeOverrideEnvironment）——
    //   后续只填"文件里真的出现的块"（见 Step 3），否则引擎默认值会被当成显式覆盖
    //   （踩坑：场景文件无 fog/weather 段却出现贴地雾与湿地积水）。
    m_envData = std::make_shared<WorldEnvironmentData>(World::MakeOverrideEnvironment());

    auto *log = context ? context->Logging : nullptr;

    if (!context || !context->GeometryResourceManager) {
        if (log)
            log->Error("[{}] Invalid GameContext", kLogTag);
        m_loading = false;
        if (m_onComplete)
            m_onComplete(false);
        return;
    }

    // 收集依赖路径（2026-12-05 解析下沉）：路径已由解析器（SceneLoader）归一化为**虚拟绝对**
    //   （/Content/...），编排器不做任何目录处理；AssetManager 在入口统一转物理。
    //   类型不显式声明——由后缀推断（见 AssetLoaderImprovement.md）
    std::vector<std::string> assets;

    for (const auto &[key, path] : desc.dependencies.meshes) {
        assets.emplace_back(path);
    }
    // 材质不加入 batch——内联材质在装配阶段按纹理键注册
    for (const auto &[key, path] : desc.dependencies.textures) {
        assets.emplace_back(path);
    }
    for (const auto &[key, path] : desc.dependencies.terrains) {
        assets.emplace_back(path);
    }

    // 收集 entities 中 mesh.geometry 的 procedural:// URI（不存于 dependencies.meshes）
    for (const auto &entity : desc.entities) {
        if (entity.mesh && !entity.mesh->geometry.empty() && entity.mesh->geometry.find("procedural://") == 0) {
            assets.emplace_back(entity.mesh->geometry);
            if (log)
                log->Info("[{}] Collected procedural URI: {}", kLogTag, entity.mesh->geometry);
        }
    }

    const bool procSkybox = NeedsProceduralSkybox(desc.sceneEnvironment);

    if (assets.empty()) {
        // 没有依赖资产：程序化天空盒几何是唯一可能的异步阶段
        if (log)
            log->Info("[{}] No assets to load, entering assembly directly", kLogTag);
        if (procSkybox)
            SubmitProceduralSkyboxGeometry(); // 其回调里会进 OnDependenciesLoaded
        else
            OnDependenciesLoaded();
        return;
    }

    if (log)
        log->Info("[{}] Submitting batch: {} assets ({}meshes {}textures {}terrains)", kLogTag, assets.size(),
                  desc.dependencies.meshes.size(), desc.dependencies.textures.size(),
                  desc.dependencies.terrains.size());

    // 提交批量加载（SceneTaskOrchestrator 由持有方保持生命周期）
    // 分发任务前同步 heapTag（编辑器多堆模式：纹理 SRV 必须落在渲染绑定的 EditorViewport 堆）
    AssetManager::GetInstance().SetHeapTag(m_heapTag);
    m_batch = AssetManager::GetInstance().LoadBatch(assets, nullptr, [this]() {
        auto *l = m_context ? m_context->Logging : nullptr;
        if (l)
            l->Info("[{}] Batch onAllComplete fired -> OnDependenciesLoaded", kLogTag);
        OnDependenciesLoaded();
    });

    if (procSkybox) {
        // 批次要等程序化几何就绪：子任务计数挂住 onAllComplete，句柄写入 m_envData 后放行
        if (m_batch)
            m_batch->OnSubTaskBegin();
        SubmitProceduralSkyboxGeometry();
    }

    if (log)
        log->Info("[{}] Batch submitted, ptr={}", kLogTag, static_cast<void *>(m_batch.get()));
}

// ========================================================================
// SubmitProceduralSkyboxGeometry — 天空盒几何（程序化路径）的异步 GPU 资源
//   产物只有一个句柄：写进 m_envData->skyboxGeometryHandle，装配阶段直接取用
// ========================================================================

void SceneTaskOrchestrator::SubmitProceduralSkyboxGeometry() {
    auto *log = m_context ? m_context->Logging : nullptr;
    const auto &sb = *m_desc.sceneEnvironment.skybox; // NeedsProceduralSkybox 已保证 skybox 存在

    if (sb.procedural.type.empty() && log)
        log->Warn("[{}] Skybox geometry type not specified, procedural default will be used", kLogTag);

    const std::string type = sb.procedural.type.empty() ? "cube" : sb.procedural.type;

    // 几何句柄的异步产物容器（跨阶段共享；句柄最终落到 m_envData）
    auto procResult = std::make_shared<Async::GeometryProceduralOutput>();
    auto task = Async::GeometryProceduralTask::Create(type, sb.procedural, m_context->DeviceContext->GetDevice(),
                                                      &m_context->DeviceContext->GetCommandManager(),
                                                      m_context->GeometryResourceManager, procResult);

    auto prevOnComplete = task.onComplete;
    task.onComplete = [this, prevOnComplete, procResult, log](bool success) {
        if (prevOnComplete)
            prevOnComplete(success);

        if (success && procResult->success && m_envData) {
            m_envData->skyboxGeometryHandle = procResult->geometryHandle;
            if (log)
                log->Info("[{}] Skybox geometry ready (procedural)", kLogTag);
        } else if (log) {
            log->Warn("[{}] Skybox procedural geometry failed", kLogTag);
        }

        // 有批次 → 交回批次计数，等资产也齐了再装配；无批次（无依赖资产）→ 直接装配
        if (m_batch)
            m_batch->OnSubTaskEnd();
        else
            OnDependenciesLoaded();
    };

    if (m_context->BackgroundExecutor) {
        m_context->BackgroundExecutor->SubmitLoadTask(std::move(task));
        if (log)
            log->Info("[{}] Submitted procedural geometry task for skybox: type='{}'", kLogTag, type);
    } else {
        // 无后台执行器：几何句柄留空，但装配照常进行（不能因此卡死整条构建）
        if (log)
            log->Warn("[{}] No BackgroundExecutor available, procedural skybox geometry skipped", kLogTag);
        if (m_batch)
            m_batch->OnSubTaskEnd();
        else
            OnDependenciesLoaded();
    }
}

// ========================================================================
// OnDependenciesLoaded — **装配**（主线程）
//   句柄映射 → 装配 SceneConstructData + WorldEnvironmentData → 入库 → 材质 buffer 上传
// ========================================================================

void SceneTaskOrchestrator::OnDependenciesLoaded() {
    if (!m_context) {
        m_loading = false;
        if (m_onComplete)
            m_onComplete(false);
        return;
    }

    auto *log = m_context->Logging;

    // ================================================================
    // Step 1: GPU 句柄映射（纹理 → SRV / 几何键 → GeometryHandle / 材质键 → MaterialHandle）
    //   依赖批已加载完成，这里只从缓存取句柄，不发任何加载任务
    // ================================================================
    const Construct::TextureSrvTable texTable = Construct::BuildTextureSrvTable(m_desc, m_context, kLogTag);
    auto geoMap = Construct::BuildGeometryMap(m_desc, m_context, kLogTag, /*collectProceduralUris=*/true);
    auto matMap = Construct::RegisterInlineMaterials(m_desc, m_context, texTable, kLogTag);

    // ================================================================
    // Step 2: 装配 SceneConstructData（纯搬运）
    //   blockConfig / worldConfig：JSON 给了就搬，没给就留空——**不推导**（推导归构建侧）
    // ================================================================
    auto sceneData = std::make_shared<SceneConstructData>();
    sceneData->id.name = m_desc.metadata.name;
    sceneData->id.genType = m_genType;
    sceneData->id.ownerSessionId = m_ownerSessionId;
    sceneData->entities = m_desc.entities;
    sceneData->precomputed = m_desc.precomputed;
    sceneData->entityMotionPolicy = m_desc.entityMotionPolicy;
    sceneData->waterBlocks = m_desc.waterBlocks;
    sceneData->blockConfig = m_desc.blockConfig;
    sceneData->worldConfig = m_desc.worldConfig;

    // ================================================================
    // Step 3: 装配 WorldEnvironmentData（环境字段 + 全部 GPU 句柄）
    //   天空盒纹理句柄：依赖表键 → 路径 → 资产缓存里的 GPU 资源
    //   天空盒几何句柄：mesh key 走几何表；程序化路径由 Step 0 的异步任务写入 m_envData
    // ================================================================
    auto env = m_envData ? m_envData : std::make_shared<WorldEnvironmentData>(World::MakeOverrideEnvironment());
    const auto &sceneEnv = m_desc.sceneEnvironment;
    // 只搬"文件里真的出现的块"（提供掩码，2026-12-06）：未提供的块保持哨兵，
    //   下游 `MergeEnvironment` / `*Manager::SetParams` 据此跳过 → 运行时保持引擎现值，
    //   不会把 `SceneEnvironment` 的默认值错当成显式覆盖。
    if (sceneEnv.ambientProvided)
        env->ambientLight = sceneEnv.ambientLight;
    if (sceneEnv.fogProvided)
        env->fog = sceneEnv.fog;
    if (sceneEnv.weatherProvided)
        env->weather = sceneEnv.weather;
    if (sceneEnv.hdrProvided)
        env->hdr = sceneEnv.hdr;
    // 自动曝光 / 泛光是独立效果（与 hdr 平级），各自判断是否提供
    if (sceneEnv.autoExposureProvided)
        env->autoExposure = sceneEnv.autoExposure;
    if (sceneEnv.bloomProvided)
        env->bloom = sceneEnv.bloom;

    if (sceneEnv.skybox) {
        const auto &sb = *sceneEnv.skybox;
        // 新模型：天空盒不再有描述结构体，句柄即描述；强度随覆盖一起提供
        env->skyboxProvided = true;
        env->skyboxIntensity = sb.intensity;

        const auto depIt = m_desc.dependencies.textures.find(sb.texture);
        if (depIt != m_desc.dependencies.textures.end()) {
            auto &cache = AssetManager::GetInstance().GetCache();
            const auto cacheIt = cache.find(depIt->second);
            if (cacheIt != cache.end() && cacheIt->second.success && cacheIt->second.gpuHandle.IsValid())
                env->skyboxTextureHandle = cacheIt->second.gpuHandle;
            else if (log)
                log->Error("[{}] Skybox texture '{}' has no GPU handle", kLogTag, sb.texture);
        } else if (log && !sb.texture.empty()) {
            log->Error("[{}] Skybox texture key '{}' not found in dependencies.textures", kLogTag, sb.texture);
        }

        if (!sb.geometry.empty()) {
            const auto geoIt = geoMap.find(sb.geometry);
            if (geoIt != geoMap.end())
                env->skyboxGeometryHandle = geoIt->second;
            else if (log)
                log->Error("[{}] Skybox geometry key '{}' not found in geometry map", kLogTag, sb.geometry);
        }
    }

    // 句柄表随产物一起交付（消费者按 key 取）
    sceneData->geoMap = std::move(geoMap);
    sceneData->matMap = std::move(matMap);

    // ================================================================
    // Step 4: 入库（两份产物同一票号）
    // ================================================================
    const uint32_t taskId = Construct::StoreConstructProduct(sceneData, kLogTag);

    // ================================================================
    // Step 4b: 环境产物入库（同一票号）—— 引擎 CORE 只**交付**，不做管理器下发
    //   交付物 = 含天空盒纹理/几何句柄的 `WorldEnvironmentData`；消费方（编辑器会话 / Game）
    //   按 `MakeEnvironmentKey(genType, taskId)` 取，再经 `WorldController` 幂等下发到
    //   天空盒 / 雾 / 天气 / HDR / 自动曝光 / 泛光 各管理器。
    //   历史教训：此前这份数据算完即随局部 shared_ptr 释放（键函数零调用点）→
    //   会话 environment 恒为默认值 → `ApplyTabState` 报 `skybox=false`、SkyboxManager 永远 invalid。
    // ================================================================
    {
        const std::string envKey = MakeEnvironmentKey(m_genType, taskId);
        Core::SharedDataStore::GetInstance().StoreTypedData(envKey, env);
        if (log)
            log->Info("[{}] 环境产物入库: key='{}' skybox={} ambient=({:.2f},{:.2f},{:.2f}) fog={} weather={}",
                      kLogTag, envKey, env->skyboxProvided ? 1 : 0,
                      env->ambientLight.size() > 0 ? env->ambientLight[0] : 0.0f,
                      env->ambientLight.size() > 1 ? env->ambientLight[1] : 0.0f,
                      env->ambientLight.size() > 2 ? env->ambientLight[2] : 0.0f,
                      env->HasFog() ? 1 : 0, env->HasWeather() ? 1 : 0);
    }

    // ================================================================
    // Step 5: 材质常量缓冲上传（GPU 就绪后才发事件；batch 挂子任务保证顺序）
    // ================================================================
    Construct::UploadMaterialBuffer(m_context, m_heapTag, m_batch, kLogTag, m_desc.metadata.name,
                                    [this, taskId](bool ok) {
                                        if (ok) {
                                            OnReady(taskId);
                                        } else {
                                            m_loading = false;
                                            if (m_onComplete)
                                                m_onComplete(false);
                                        }
                                    });
}

void SceneTaskOrchestrator::OnReady(uint32_t taskId) {
    // 事件 payload：高位 = 生成器类型，低位 = 票号。消费端据此从 SharedDataStore 取产物
    //   （场景产物键 + 环境数据键，见 MakeEnvironmentKey）
    Construct::DispatchConstructComplete(m_genType, taskId);

    if (m_context && m_context->Logging)
        m_context->Logging->Info("[{}] Scene '{}' assembled (taskId={} genType={} file='{}')", kLogTag,
                                 m_desc.metadata.name, taskId, m_genType, m_FilePath);

    m_loading = false;
    if (m_onComplete)
        m_onComplete(true);
}

// ========================================================================
// 产物 → 资产描述（双向管线的反向端，与 `Load` 对称）
//
//   正向：`SceneDescription` ──(Load)──> `SceneConstructData`
//   反向：`SceneConstructData` + `sourceMeta` + 会话环境 ──> `SceneDescription`
//
//   分工：产物承载**数据**（entities / entityMotionPolicy / waterBlocks / blockConfig / worldConfig）；
//        `sourceMeta` 提供产物不承载的**资产上下文**（metadata / dependencies / materials / precomputed）；
//        环境以**会话**为准（`environment` → `sceneEnvironment`）。
//   句柄（geoMap / matMap）不回写：描述里的 `mesh.geometry` / `mesh.materials` 本来就是 key。
// ========================================================================
Resource::SceneDescription SceneTaskOrchestrator::ToDescription(const SceneConstructData &data,
                                                               const Resource::SceneDescription &sourceMeta,
                                                               const World::WorldEnvironmentData &environment) {
    Resource::SceneDescription desc = sourceMeta; // 资产上下文整体继承

    if (!data.id.name.empty())
        desc.metadata.name = data.id.name;

    desc.entities = data.entities;
    desc.entityMotionPolicy = data.entityMotionPolicy;
    desc.waterBlocks = data.waterBlocks;
    desc.blockConfig = data.blockConfig;
    desc.worldConfig = data.worldConfig;

    // 环境真相在会话（含天空盒开关；GPU 句柄不参与 JSON）
    desc.sceneEnvironment = World::ToSceneEnvironment(environment);

    return desc;
}

} // namespace DX12Engine::Construct
