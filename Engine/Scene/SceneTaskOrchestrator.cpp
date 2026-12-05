#include "SceneTaskOrchestrator.h"
#include "Background/GeometryProceduralTask.h"
#include "Background/MaterialLoadTask.h" // ParseMaterialFile（同步解析 .mat → MaterialData）
#include "Boot/GameContext.h"
#include "Core/Vfs.h" // 路径统一解析（虚拟根 = 项目根，2026-12-05）
#include "Logger/Logger.h"
#include "Renderer/Core/LODSystem.h"
#include "Renderer/Effects/AutoExposure/AutoExposureManager.h" // 场景 sceneEnvironment.hdr.autoExposure → 自动曝光参数
#include "Renderer/Effects/Bloom/BloomManager.h"               // 场景 sceneEnvironment.hdr.bloom → 泛光参数
#include "Renderer/Environment/EnvironmentLayer.h"             // 大气环境层（统一入口：Fog/Weather/Water）
#include "Renderer/Environment/Fog/FogManager.h"               // 雾：完整类型（SetParams 等）
#include "Renderer/Environment/Water/WaterManager.h"
#include "Renderer/Environment/Weather/WeatherManager.h" // 场景 sceneEnvironment.weather → WeatherManager（雨参数唯一来源）
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Renderer/Material/MaterialManager.h"
#include "Renderer/PipelineLayer/RenderSlotCache.h"
#include "Renderer/PipelineLayer/ShaderRoute.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Scene/LightManager/LightManager.h" // 环境光注入（加载时一次，单向数据流）
#include "Renderer/Scene/SkyboxManager.h"
#include "Resource/AssetManager/AssetManager.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include "Scene/ConstructTaskUtils.h" // 共用无状态工具（句柄映射 / 材质注册 / 材质上传 / 产物入库 / 发事件）
#include "Scene/SceneConstructData.h"
#include <algorithm> // std::clamp/std::min/std::max（blockConfig 推导，阶段 0c）
#include <cmath>     // std::isfinite（worldConfig 推导防御，2026-08-10）
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Scene {

using namespace DX12Engine::Resource;
using namespace DX12Engine::Renderer; // ShaderType/ParseShaderType（材质路由，RendererDataDriven.md §4.1a）

namespace {

/// 日志前缀（不带方括号；共用工具函数内部拼成 "[前缀] …"）
constexpr const char *kLogTag = "SceneTaskOrchestrator";

} // namespace

// ========================================================================
// 2026-12-05 改造：本文件只保留**场景专属**的编排段
//
// 原先本文件内还有三段与角色/资产预览编排器**逐份重复**的代码，现已抽到
//   `Scene/ConstructTaskUtils.h` 的无状态工具函数（各编排器函数级共用，互不套用）：
//     · `IsSrgbTexFormat` / `IsProceduralUri`            → Construct::
//     · Step 1 纹理 key → SRV 索引表                      → Construct::BuildTextureSrvTable
//     · Step 2 依赖 key → GeometryHandle（含 procedural）  → Construct::BuildGeometryMap
//     · Step 3 内联材质 → MaterialManager::RegisterMaterial → Construct::RegisterInlineMaterials
//     · 材质常量缓冲上传（COPY 上传 + barrier + Buffer SRV） → Construct::UploadMaterialBuffer
//     · 产物票号 / SharedDataStore 入库                    → Construct::StoreConstructProduct
//     · GeneratorTaskCompleteEvent 投递                   → Construct::DispatchConstructComplete
//
// 仍然只属于场景的（不抽、别处也不用）：纹理原始 GPU 资源映射（天空盒用）、天空盒程序化
//   几何 + SkyboxManager、雾 / 天气 / HDR・曝光・泛光 / 环境光写入、块划分 blockConfig
//   与空间索引 worldConfig 的推导、sceneFilePath 与编辑器导出记账。
//
// 另：[2026-12-04] 角色复合资产的合成不在本文件（已并入 `CharacterTaskOrchestrator::Compose`），
//   本类只做编排：依赖批 → 材质注册/barrier → 事件 → 装配。
// ========================================================================

void SceneTaskOrchestrator::LoadScene(const SceneDescription &desc, Boot::GameContext *context, HeapTag heapTag,
                                      Callback onComplete, const std::string &sceneFilePath, uint32_t genType,
                                      uint64_t ownerSessionId) {
    m_desc = desc;
    m_genType = genType;               // 构建身份（C1）：决定事件 payload 高位与产物 key
    m_ownerSessionId = ownerSessionId; // 归属会话：组装构造数据时写入，消费端据此选 World / 登记归属
    m_context = context;
    m_heapTag = heapTag;
    m_onComplete = std::move(onComplete);
    m_sceneFilePath = sceneFilePath;
    m_loading = true;

    auto *log = context ? context->Logging : nullptr;

    if (!context || !context->GeometryResourceManager) {
        auto *log2 = context ? context->Logging : nullptr;
        if (log2)
            log2->Error("[{}] Invalid GameContext", kLogTag);
        if (m_onComplete)
            m_onComplete(false);
        m_loading = false;
        return;
    }

    // 收集所有依赖路径（2026-12-05 解析下沉）：路径已由解析器（SceneLoader）归一化为**虚拟绝对**
    //   （/Content/...），编排器不做任何目录处理；AssetManager 在入口统一转物理。
    //   类型不显式声明——由后缀推断（见 AssetLoaderImprovement.md）
    std::vector<std::string> assets;

    for (const auto &[key, path] : desc.dependencies.meshes) {
        assets.emplace_back(path);
    }
    // 材质不加入 batch——等纹理加载完成后在 OnDependenciesLoaded 中统一解析注册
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

    // 依赖路径无需再改写：解析器输出的形态与 AssetManager 缓存 key 完全一致（虚拟绝对），
    //   消费者按同一字符串查缓存即可命中（旧的"就地改写 m_desc.dependencies"已删除）。

    if (assets.empty()) {
        // 没有依赖，直接构造实体
        if (log)
            log->Info("[{}] No assets to load, constructing directly", kLogTag);
        OnDependenciesLoaded();
        return;
    }

    if (log)
        log->Info("[{}] Submitting batch: {} assets ({}meshes {}textures {}terrains)", kLogTag, assets.size(),
                  desc.dependencies.meshes.size(), desc.dependencies.textures.size(),
                  desc.dependencies.terrains.size());

    // 提交批量加载（SceneTaskOrchestrator 由 GameWorld 持有，生命周期足够长）
    // 分发任务前同步 heapTag（编辑器多堆模式：纹理 SRV 必须落在渲染绑定的 EditorViewport 堆）
    AssetManager::GetInstance().SetHeapTag(m_heapTag);
    m_batch = AssetManager::GetInstance().LoadBatch(assets, nullptr, [this]() {
        auto *l = m_context ? m_context->Logging : nullptr;
        if (l)
            l->Info("[{}] Batch onAllComplete fired -> OnDependenciesLoaded", kLogTag);
        OnDependenciesLoaded();
    });
    if (log)
        log->Info("[{}] Batch submitted, ptr={}", kLogTag, static_cast<void *>(m_batch.get()));
}

// ========================================================================
// OnDependenciesLoaded — 依赖就绪（主线程）
//   句柄映射 / 材质注册（共用工具）→ 场景专属：纹理原始 GPU 资源 + 天空盒 + 全局环境
//   → 产物组装（含块划分 / worldConfig / 导出记账）→ 材质 buffer 上传 → 事件
// ========================================================================

void SceneTaskOrchestrator::OnDependenciesLoaded() {
    if (!m_context) {
        if (m_onComplete)
            m_onComplete(false);
        m_loading = false;
        return;
    }

    auto *log = m_context->Logging;

    // ================================================================
    // Step 1: 建立 textureKey → SRV 索引映射（+ 格式表，供色彩空间校验）
    // ================================================================
    const Construct::TextureSrvTable texTable = Construct::BuildTextureSrvTable(m_desc, m_context, kLogTag);

    // ================================================================
    // Step 2: 建立 key → GeometryHandle 映射（含实体内联 procedural:// 几何体）
    // ================================================================
    auto geoMap = Construct::BuildGeometryMap(m_desc, m_context, kLogTag, /*collectProceduralUris=*/true);

    // ================================================================
    // Step 3: 内联材质 → 纹理 key → SRV 索引 → 注册材质
    // ================================================================
    auto matMap = Construct::RegisterInlineMaterials(m_desc, m_context, texTable, kLogTag);

    auto &cache = AssetManager::GetInstance().GetCache();

    // ================================================================
    // Step 4: 建立 textureKey → 原始 GPU 资源映射（供场景全局资源使用）
    //   场景专属：天空盒要拿原始纹理资源，角色/预览都不需要。
    // ================================================================
    std::unordered_map<std::string, GpuResourceHandle> texResourceMap;
    for (const auto &[key, path] : m_desc.dependencies.textures) {
        auto it = cache.find(path);
        if (it != cache.end() && it->second.success && it->second.gpuHandle.IsValid()) {
            texResourceMap[key] = it->second.gpuHandle;
        }
    }

    // ================================================================
    // Step 5: 场景全局天空盒（通过 SkyboxManager 直接设置，不走 ECS）
    // ================================================================
    if (m_desc.sceneEnvironment.skybox) {
        const auto &sb = *m_desc.sceneEnvironment.skybox;
        GpuResourceHandle texRes;
        auto texIt = texResourceMap.find(sb.texture);
        if (texIt != texResourceMap.end() && texIt->second.IsValid())
            texRes = texIt->second;
        else
            log->Error("[{}] Skybox texture '{}' not found", kLogTag, sb.texture);

        if (sb.procedural.type.empty()) {
            log->Warn("[{}] Skybox geometry type not specified, procedural default will be used", kLogTag);
            // 降级使用程序化立方体
        }

        // 程序化生成天空盒几何体：通过异步任务管线加载
        auto procResult = std::make_shared<Async::GeometryProceduralOutput>();
        auto task = Async::GeometryProceduralTask::Create(sb.procedural.type.empty() ? "cube" : sb.procedural.type,
                                                          sb.procedural, m_context->DeviceContext->GetDevice(),
                                                          &m_context->DeviceContext->GetCommandManager(),
                                                          m_context->GeometryResourceManager, procResult);

        // 注册完成回调：拿到 GeometryHandle 后设置天空盒
        auto prevOnComplete = task.onComplete;
        task.onComplete = [this, prevOnComplete, texRes, sb, log, procResult](bool success) {
            if (prevOnComplete)
                prevOnComplete(success);

            if (success && procResult->success) {
                GeometryHandle skyGeo = procResult->geometryHandle;
                m_skyboxProceduralHandles.push_back(skyGeo);

                if (texRes.IsValid() && skyGeo.IsValid()) {
                    SkyboxManager::GetInstance().SetSkybox(texRes, skyGeo);
                    // 天空亮度乘子（skybox.intensity，2026-12-02）：LDR 天空 ≤1，乘上后进入 HDR 区间
                    SkyboxManager::GetInstance().SetIntensity(sb.intensity);
                    if (log)
                        log->Info("[{}] Skybox set via SkyboxManager: tex='{}' geo=procedural({}) intensity={}",
                                  kLogTag, sb.texture, sb.procedural.type.empty() ? "cube" : sb.procedural.type,
                                  sb.intensity);

                    auto cubeSRV = SkyboxManager::GetInstance().GetCubeSRV();
                    if (cubeSRV.ptr != 0) {
                        DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Water().SetEnvironmentMap(cubeSRV);
                        if (log)
                            log->Info("[{}] Environment map injected into WaterManager", kLogTag);
                    }
                } else if (log) {
                    log->Warn("[{}] Skybox incomplete: texValid={} geoValid={}", kLogTag, texRes.IsValid(),
                              skyGeo.IsValid());
                }
            }
        };

        // 提交到后台执行器（与现有异步加载管线一致）
        if (m_context && m_context->BackgroundExecutor) {
            m_context->BackgroundExecutor->SubmitLoadTask(std::move(task));
            log->Info("[{}] Submitted procedural geometry task for skybox: type='{}'", kLogTag,
                      sb.procedural.type.empty() ? "cube" : sb.procedural.type);
        } else {
            log->Warn("[{}] No BackgroundExecutor available, procedural skybox deferred", kLogTag);
        }
    }

    // ================================================================
    // Step 6: 产物组装（通用段）+ 场景级环境写入 + 场景专属段（块划分 / worldConfig）
    // ================================================================

    // 组装场景数据
    auto sceneData = std::make_shared<SceneConstructData>();
    sceneData->sceneName = m_desc.metadata.name;
    sceneData->sceneFilePath = m_sceneFilePath;
    sceneData->ownerSessionId = m_ownerSessionId; // 归属会话：消费端据此选 World + 登记归属
    sceneData->entities = m_desc.entities;
    sceneData->geoMap = std::move(geoMap);
    sceneData->matMap = std::move(matMap);

    // 携带场景环境数据（供构造系统设置到 SceneManager）
    sceneData->skybox = m_desc.sceneEnvironment.skybox;
    sceneData->environment = m_desc.sceneEnvironment.ambient;
    // 完整场景环境（静态实体烘焙 precomputed / entityMotionPolicy，装配侧消费）
    sceneData->sceneEnvironment = m_desc.sceneEnvironment;

    // 雾配置（2026-12-03）：场景级 `sceneEnvironment.fog` → FogManager（**雾参数的唯一来源**）。
    //   缺省（场景文件没写 fog 段）= FogDesc 默认值，等价于"编辑器默认雾"。
    //   注意 maxViewDistance 同时是剔除截断距离，场景里调它等于同时调绘制列表长度。
    {
        const auto &fd = m_desc.sceneEnvironment.fog;
        DX12Engine::Renderer::FogManager::Params fp;
        fp.enabled = fd.enabled;
        if (fd.color.size() >= 3)
            fp.color = {fd.color[0], fd.color[1], fd.color[2]};
        fp.density = fd.density;
        fp.startDistance = fd.startDistance;
        fp.endDistance = fd.endDistance;
        fp.heightBase = fd.heightBase;
        fp.heightFalloff = fd.heightFalloff;
        fp.heightDensityScale = fd.heightDensityScale;
        fp.sunScatter = fd.sunScatter;
        fp.anisotropy = fd.anisotropy;
        fp.maxViewDistance = fd.maxViewDistance;
        // 贴地水雾 / 第二层高度雾（2026-12-03 P2-1：原先是代码常量，面板能调但保存即丢）
        fp.mistEnabled = fd.mistEnabled;
        fp.mistHeight = fd.mistHeight;
        fp.mistDensity = fd.mistDensity;
        fp.mistNoiseScale = fd.mistNoiseScale;
        fp.mistLayerEnabled = fd.mistLayerEnabled;
        fp.mistLayerDensity = fd.mistLayerDensity;
        fp.mistLayerFalloff = fd.mistLayerFalloff;
        fp.mistLayerColorMix = fd.mistLayerColorMix;
        DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Fog().SetParams(fp);
    }

    // 天气（2026-12-03）：场景级 `sceneEnvironment.weather.rain` → WeatherManager（**雨参数唯一来源**）。
    //   缺省（场景没写 weather）= RainDesc 默认值。编辑器的雨系统每帧从这里拉参数 → RainRenderer。
    {
        const auto &rd = m_desc.sceneEnvironment.weather.rain;
        DX12Engine::Renderer::WeatherManager::RainParams rp;
        rp.enabled = rd.enabled;
        rp.intensity = rd.intensity;
        rp.fallSpeed = rd.fallSpeed;
        rp.boxHeight = rd.boxHeight;
        rp.boxHalfWidth = rd.boxHalfWidth;
        rp.windAngle = rd.windAngle;
        rp.streakLength = rd.streakLength;
        rp.streakWidth = rd.streakWidth;
        rp.opacity = rd.opacity;
        rp.fadeNDC = rd.fadeNDC;
        DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Weather().SetRainParams(rp);
        // 地表湿润度（与雨独立）：光照 PS 读它做"湿地面"
        DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Weather().SetWetness(
            m_desc.sceneEnvironment.weather.wetness);

        // 进阶天气参数（2026-12-03 P2-1）：闪电 / 镜头雨效 / 积水阈值
        //   这三类此前是 WeatherManager / RainRenderer / lighting.hlsl 里的代码常量，场景文件无从表达。
        const auto &wd = m_desc.sceneEnvironment.weather;
        {
            auto &weather = DX12Engine::Renderer::Environment::EnvironmentLayer::Get().Weather();
            auto &lightning = weather.GetMutableLightningParams();
            lightning.enabled = wd.lightning.enabled;
            lightning.minInterval = wd.lightning.minInterval;
            lightning.maxInterval = wd.lightning.maxInterval;
            lightning.flashDuration = wd.lightning.flashDuration;
            lightning.intensityMul = wd.lightning.intensityMul;
            lightning.coolTint = wd.lightning.coolTint;

            auto &lens = weather.GetMutableLensParams();
            lens.enabled = wd.lens.enabled;
            lens.count = static_cast<uint32_t>(wd.lens.count < 0 ? 0 : wd.lens.count);
            lens.size = wd.lens.size;
            lens.opacity = wd.lens.opacity;
            lens.vignette = wd.lens.vignette;

            weather.SetPuddleThreshold(wd.puddleThreshold);
        }
    }

    // 场景级 HDR / 曝光 / 泛光（2026-12-03）：从 `sceneEnvironment.hdr` 应用到渲染侧。
    //   与编辑器"环境属性卡"走同一条路径（DeviceContext setter + Manager::Params）；
    //   TAA / SSR / 质量档属引擎全局，仍留在 renderer.json，不参与这里。
    if (m_context && m_context->DeviceContext) {
        auto *dc = m_context->DeviceContext;
        const auto &h = m_desc.sceneEnvironment.hdr;

        dc->SetHdrExposure(h.exposure);
        dc->SetHdrEv(h.ev);
        dc->SetHdrSaturation(h.saturation);
        dc->SetHdrContrast(h.contrast);
        dc->SetHdrSrgbEncode(h.srgbEncode);
        dc->SetHdrDebugOverRange(h.debugOverRange);

        // tonemap 字符串 → operator（0=ACES 拟合 1=Reinhard 2=Clamp）
        uint32_t tonemapOp = 0;
        if (h.tonemap == "Reinhard")
            tonemapOp = 1;
        else if (h.tonemap == "Clamp")
            tonemapOp = 2;
        dc->SetHdrTonemapOperator(tonemapOp);

        // 自动曝光：enabled 由 DeviceContext 侧读取，其余参数进 Manager::Params
        dc->SetHdrAutoExposureEnabled(h.autoExposure.enabled);
        dc->SetHdrAutoKey(h.autoExposure.key);
        dc->SetHdrAutoMinScale(h.autoExposure.minScale);
        dc->SetHdrAutoMaxScale(h.autoExposure.maxScale);
        dc->SetHdrAutoSpeedBrighten(h.autoExposure.speedBrighten);
        dc->SetHdrAutoSpeedDarken(h.autoExposure.speedDarken);
        dc->SetHdrAutoDeadbandEV(h.autoExposure.deadbandEV);
        dc->SetHdrAutoMaxStepEV(h.autoExposure.maxStepEV);
        DX12Engine::Renderer::AutoExposureManager::Params ae;
        ae.key = h.autoExposure.key;
        ae.minScale = h.autoExposure.minScale;
        ae.maxScale = h.autoExposure.maxScale;
        ae.speedBrighten = h.autoExposure.speedBrighten;
        ae.speedDarken = h.autoExposure.speedDarken;
        ae.deadbandEV = h.autoExposure.deadbandEV;
        ae.maxStepEV = h.autoExposure.maxStepEV;
        DX12Engine::Renderer::AutoExposureManager::GetInstance().SetParams(ae);

        // 泛光
        dc->SetHdrBloomEnabled(h.bloom.enabled);
        dc->SetHdrBloomThreshold(h.bloom.threshold);
        dc->SetHdrBloomSoftKnee(h.bloom.softKnee);
        dc->SetHdrBloomIntensity(h.bloom.intensity);
        dc->SetHdrBloomUpsampleWeight(h.bloom.upsampleWeight);
        DX12Engine::Renderer::BloomManager::Params bp;
        bp.threshold = h.bloom.threshold;
        bp.softKnee = h.bloom.softKnee;
        bp.intensity = h.bloom.intensity;
        bp.upsampleWeight = h.bloom.upsampleWeight;
        DX12Engine::Renderer::BloomManager::GetInstance().SetParams(bp);
    }

    // 环境光（2026-12-03 单向数据流）：**只在加载时注入一次** LightManager，此后运行期由它持有。
    //   运行中不再从场景描述回灌（否则面板/运行时的修改会被每帧覆盖）；
    //   场景保存时以 LightManager::GetAmbientLight() 为准回写（见 EditorSceneManager 导出）。
    if (!m_desc.sceneEnvironment.ambient.ambientLight.empty()) {
        const auto &ambient = m_desc.sceneEnvironment.ambient.ambientLight;
        DX12Engine::Renderer::LightManager::GetInstance().SetAmbientLight(
            {ambient[0], ambient[1], ambient[2], ambient.size() > 3 ? ambient[3] : 1.0f});
    }

    sceneData->waterBlocks = m_desc.waterBlocks; // 水块（邻接 Sea 合并——程序化水面四边形）

    // 块划分配置（UE World Partition 模式，CullingBlueprint.md §4.1）：
    // JSON 显式配置（blockConfig.cellSize>0）直接用；缺失则按实体世界范围推导
    // cellSize = clamp(mapExtent / blocksPerAxis)，blocksPerAxis 默认 4，上下限 100~1000
    {
        if (m_desc.blockConfig && m_desc.blockConfig->IsConfigured()) {
            sceneData->blockConfig = m_desc.blockConfig;
        } else {
            const int bpa =
                (m_desc.blockConfig && m_desc.blockConfig->blocksPerAxis > 0) ? m_desc.blockConfig->blocksPerAxis : 4;
            const float minCell = (m_desc.blockConfig && m_desc.blockConfig->minCellSize > 0.0f)
                                      ? m_desc.blockConfig->minCellSize
                                      : 100.0f;
            const float maxCell = (m_desc.blockConfig && m_desc.blockConfig->maxCellSize > 0.0f)
                                      ? m_desc.blockConfig->maxCellSize
                                      : 1000.0f;

            float minX = 1e30f, maxX = -1e30f, minZ = 1e30f, maxZ = -1e30f;
            for (const auto &e : m_desc.entities) {
                if (e.transform && e.transform->position.size() >= 3) {
                    minX = (std::min)(minX, e.transform->position[0]);
                    maxX = (std::max)(maxX, e.transform->position[0]);
                    minZ = (std::min)(minZ, e.transform->position[2]);
                    maxZ = (std::max)(maxZ, e.transform->position[2]);
                }
            }
            Resource::BlockConfigDesc bc;
            bc.blocksPerAxis = bpa;
            bc.minCellSize = minCell;
            bc.maxCellSize = maxCell;
            if (maxX > minX || maxZ > minZ) {
                const float mapExtent = (std::max)(maxX - minX, maxZ - minZ);
                bc.cellSize = (std::clamp)(mapExtent / static_cast<float>(bpa), minCell, maxCell);
            }
            sceneData->blockConfig = bc;
        }
    }

    // 空间索引世界范围（OctreeSystem，S1_SpatialCulling.md §7.5）：
    // JSON 显式配置（worldConfig.worldSize>0）直接用；缺失则按实体 worldBounds 全范围推导
    // worldSize = max(spanX,spanY,spanZ) * 1.2 + 包围盒中心（与 OctreeSystem::Build 阶段 1 同款，
    // 保证 Octree 初始化即覆盖全场景，逐实体 AddEntity 不再触发动态扩容 O(N²) 卡死）
    {
        if (m_desc.worldConfig && m_desc.worldConfig->IsConfigured()) {
            sceneData->worldConfig = m_desc.worldConfig;
        } else {
            Resource::WorldConfigDesc wc;
            float cMinX = 1e30f, cMaxX = -1e30f, cMinY = 1e30f, cMaxY = -1e30f, cMinZ = 1e30f, cMaxZ = -1e30f;
            for (const auto &e : m_desc.entities) {
                if (e.transform && e.transform->position.size() >= 3) {
                    // 防御性修复（2026-08-10）：跳过非有限 position——NaN/Inf 参与 min/max 会污染
                    // 包围盒推断（cMinX..cMaxZ 变 NaN）→ worldSize NaN → halfCells (int)ceil(NaN) UB
                    // → 格子遍历爆炸。此处仅初始化推断（口径 = 实体位置点，不含 mesh radius）；
                    // 完整覆盖由 OctreeSystem::Build 阶段 1 按真实 worldBounds 兜底（max 取大）。
                    const float px = e.transform->position[0];
                    const float py = e.transform->position[1];
                    const float pz = e.transform->position[2];
                    if (!std::isfinite(px) || !std::isfinite(py) || !std::isfinite(pz))
                        continue;
                    cMinX = (std::min)(cMinX, px);
                    cMaxX = (std::max)(cMaxX, px);
                    cMinY = (std::min)(cMinY, py);
                    cMaxY = (std::max)(cMaxY, py);
                    cMinZ = (std::min)(cMinZ, pz);
                    cMaxZ = (std::max)(cMaxZ, pz);
                }
            }
            if (cMaxX > cMinX || cMaxY > cMinY || cMaxZ > cMinZ) {
                wc.center[0] = (cMinX + cMaxX) * 0.5f;
                wc.center[1] = (cMinY + cMaxY) * 0.5f;
                wc.center[2] = (cMinZ + cMaxZ) * 0.5f;
                const float spanX = cMaxX - cMinX, spanY = cMaxY - cMinY, spanZ = cMaxZ - cMinZ;
                wc.worldSize = (std::max)({spanX, spanY, spanZ}) * 1.2f;
            }
            sceneData->worldConfig = wc;
        }
    }

    // [2026-12-04] 原此处把 m_original* 拷进 sceneData->originalDependencies/originalMaterials/baseURL
    //   （供编辑器重新导出）——已删除：编辑器导出记账归编辑器侧，CORE 不填这三个字段。

    // 携带天空盒 GPU 句柄（Tab 切换时重建用）
    if (m_desc.sceneEnvironment.skybox) {
        const auto &sb = *m_desc.sceneEnvironment.skybox;
        auto texIt = texResourceMap.find(sb.texture);
        if (texIt != texResourceMap.end() && texIt->second.IsValid())
            sceneData->skyboxTextureHandle = texIt->second;
        if (!sb.geometry.empty()) {
            auto geoIt = sceneData->geoMap.find(sb.geometry);
            if (geoIt != sceneData->geoMap.end() && geoIt->second.IsValid())
                sceneData->skyboxGeometryHandle = geoIt->second;
        } else if (!sb.procedural.type.empty() && !m_skyboxProceduralHandles.empty()) {
            sceneData->skyboxGeometryHandle = m_skyboxProceduralHandles.back();
        }
    }

    // 身份字段（C1）：消费方据此确认"这是我这类型生成器产的产物"
    sceneData->genType = m_genType;

    // ================================================================
    // Step 7: 产物入库（共用工具：票号 + SharedDataStore）→ 材质 buffer 就绪后发事件
    //   票号由**进程级**发号器分配 —— 不再用函数级 static 计数，
    //   否则其它编排器必然另起计数、与场景撞号。
    // ================================================================
    const uint32_t taskId = Construct::StoreConstructProduct(sceneData, kLogTag);
    m_taskId = taskId;
    const uint32_t sceneId = taskId; // 兼容下方 lambda / 日志沿用的局部名

    // 材质 GPU 就绪后才发事件（安全回调点；batch 用于挂住 onAllComplete 直到上传完成）
    Construct::UploadMaterialBuffer(m_context, m_heapTag, m_batch, kLogTag, m_desc.metadata.name,
                                    [this, sceneId](bool ok) {
                                        if (ok) {
                                            OnSceneReady(sceneId);
                                        } else if (m_onComplete) {
                                            m_onComplete(false);
                                        }
                                    });
}

// ========================================================================
// OnSceneReady — 场景所有依赖（含材质 buffer）GPU 就绪后的回调
// ========================================================================

void SceneTaskOrchestrator::OnSceneReady(uint64_t sceneId) {
    // 发事件通知场景构造系统：payload 高位 = 本次构建的生成器类型（m_genType），低位 = 票号
    Construct::DispatchConstructComplete(m_genType, static_cast<uint32_t>(sceneId));

    if (m_context && m_context->Logging)
        m_context->Logging->Info("[{}] Scene '{}' ready (id={} genType={})", kLogTag, m_desc.metadata.name, sceneId,
                                 m_genType);
    if (m_onComplete)
        m_onComplete(true);
    m_loading = false;
}

// [2026-12-04] 装配已迁到 Editor 侧，现直接定义在 `SceneEditor::ConstructEntity`（消费者处）—— CORE 只保留编排。

} // namespace DX12Engine::Scene
