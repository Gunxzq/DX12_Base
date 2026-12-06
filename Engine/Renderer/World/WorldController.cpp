#include "WorldController.h"
#include "Boot/GameContext.h"
#include "ECS/World.h"
#include "Renderer/Effects/AO/AmbientOcclusionManager.h"
#include "Renderer/Effects/AutoExposure/AutoExposureManager.h" // 环境落地：HdrDesc.autoExposure
#include "Renderer/Effects/Bloom/BloomManager.h"               // 环境落地：HdrDesc.bloom
#include "Renderer/Effects/Hzb/HzbManager.h"                  // 换世界：HZB 内容重置为退化值（PipelineWarmup.md §三）
#include "Renderer/Effects/Taa/TaaManager.h"                  // 换世界：TAA 历史作废（下一帧重新累积）
#include "Renderer/PipelineLayer/RenderSlotCache.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/World/Environment/Fog/FogManager.h"         // 环境落地：数据 = Resource::FogDesc（管理器直接持有）
#include "Renderer/World/Environment/Hdr/HdrManager.h"         // HDR 参数（设备上下文已不再持有）
#include "Renderer/World/Environment/Sky/SkyboxManager.h"      // 环境落地：SkyboxDesc → 天空盒资源
#include "Renderer/World/Environment/Weather/WeatherManager.h" // 环境落地：WeatherDesc ↔ WeatherManager
#include "Renderer/World/Scene/Water/WaterManager.h" // 迁移后在此路径，需显式 include
#include "Renderer/World/Scene/LightManager/LightManager.h"
#include "Renderer/World/Scene/ReflectionProbeManager/ReflectionProbeManager.h"
#include "Resource/Core/DescriptorHeapCollection.h"

using namespace DX12Engine;
using namespace DX12Engine::World;

// ========================================================================
// 构造/析构
// ========================================================================

WorldController::~WorldController() { Shutdown(); }

WorldController &WorldController::GetInstance() {
    static WorldController s_instance; // 进程级唯一；进程退出时析构 → Shutdown
    return s_instance;
}

// 2026-12-05 Step 4b：`GetAtmosphereLayer()` 已删除（0 调用者）——
//   需要 Fog / Weather / Water 时直接对应管理器单例（`FogManager::GetInstance()` 等）。

// ========================================================================
// 初始化/销毁
// ========================================================================

void WorldController::Initialize(ECS::World *world, const World::WorldEnvironmentData &environment) {
    if (m_world)
        return;

    m_world = world;
    m_state = WorldState::Empty;

    // 世界环境：以默认值为底，叠加传入的覆盖字段，再下发（雾/天气/环境光/HDR/曝光/泛光 + 天空盒）
    m_environment = World::MakeDefaultEnvironment();
    World::MergeEnvironment(m_environment, environment);
    ApplyEnvironment();
    // 2026-12-05 Step 3：不再创建 RenderScene（该类已删除）。
    //   上下文基础设施（DescriptorHeaps / DeviceContext）由 GameContext 提供，
    //   各管理器为进程级服务（单例 / Bootstrap 持有），世界侧无需再持一层转发壳。
}

void WorldController::SetWorld(ECS::World *world, const World::WorldEnvironmentData &environment) {
    // 每会话独立 World/Registry —— 换绑时同步重设世界环境（赋值 + 下发）。
    // 2026-12-05 Step 3：`m_renderScene` 已删除，"重建会让注入指针变空 → 空指针闪退"的约束随之消失。
    m_world = world;
    m_state = WorldState::Empty;

    // 换绑世界：环境"默认值为底 + 覆盖叠加"，避免继承上一个世界的残留
    m_environment = World::MakeDefaultEnvironment();
    World::MergeEnvironment(m_environment, environment);
    ApplyEnvironment();

    // ── A 类资源（跨场景复用）换世界时的处理（PipelineWarmup.md §三，2026-12-06）──
    //   资源**不销毁**，只把"已写入内容"重置为无效值，避免新世界第一帧读到上一世界的状态：
    //     HZB → 按 reduction 配对的退化值（Farthest 不剔任何东西 / Nearest 射线永不跳过）
    //     TAA → 历史作废（内容不再可信），下一帧重新累积
    //     桶   → 清每帧派生产物（缓存表保留；脏了才由 EditorBuilderUpload 重建）
    DX12Engine::Renderer::HzbManager::GetInstance().ResetChainContent();
    DX12Engine::Renderer::TaaManager::GetInstance().InvalidateHistory();
    if (m_renderSlotCache)
        m_renderSlotCache->ClearBuckets();
}

void WorldController::Shutdown() {
    if (!m_world)
        return;

    // 销毁所有实体
    m_world->RemoveAllEntities();

    m_world = nullptr;
    m_state = WorldState::Empty;
}

// ========================================================================
// 实体管理（2026-12-05 Step 4a：转发已删除，实体 CRUD 由消费者直接对 World 调用）
// ========================================================================

uint64_t WorldController::CreateEntity() {
    if (!m_world)
        return UINT64_MAX;

    auto entity = m_world->CreateEntity();
    // §4.1b/c/d：实体 CRUD → 缓存表 MarkDirty（下帧 Builder 检查后重建）
    if (m_renderSlotCache)
        m_renderSlotCache->MarkDirty();
    return static_cast<uint64_t>(entity);
}

std::vector<uint64_t> WorldController::CreateEntities(uint32_t count) {
    std::vector<uint64_t> handles;
    if (!m_world || count == 0)
        return handles;

    handles.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        handles.push_back(CreateEntity());
    }
    return handles;
}

void WorldController::RemoveEntity(uint64_t entity) {
    if (!m_world)
        return;

    m_world->DestroyEntity(static_cast<ECS::Entity>(entity));
    // §4.1b/c/d：实体 CRUD → 缓存表 MarkDirty
    if (m_renderSlotCache)
        m_renderSlotCache->MarkDirty();
}

void WorldController::RemoveAllEntities() {
    if (!m_world)
        return;

    m_world->RemoveAllEntities();
    // §4.1b/c/d：实体 CRUD → 缓存表 MarkDirty（世界切换全量清理）
    if (m_renderSlotCache)
        m_renderSlotCache->MarkDirty();
}

void WorldController::NotifyWorldChanged() {
    if (m_renderSlotCache)
        m_renderSlotCache->MarkDirty();
}

// ========================================================================
// 环境状态
// ========================================================================

// 覆盖语义：提供的字段覆盖现值，未提供的保留（I10）；随后全量下发。
void WorldController::SetEnvironment(const World::WorldEnvironmentData &environment) {
    World::MergeEnvironment(m_environment, environment);
    ApplyEnvironment();
}

void WorldController::ApplyEnvironment() {
    World::ApplyEnvironment(m_environment);       // 参数：雾/天气/环境光/HDR/曝光/泛光
    World::ApplyEnvironmentSkybox(m_environment); // 天空盒 + 水面环境反射贴图
}

void WorldController::ResetEnvironmentToDefaults() {
    m_environment = World::MakeDefaultEnvironment(); // 全字段有效 = 全量默认值（不含天空盒）
    ApplyEnvironment();
}

void WorldController::CaptureEnvironmentFromServices() {
    World::CaptureEnvironmentFromServices(m_environment); // 仅参数；天空盒句柄保持数据现值
}

// ========================================================================
// 世界生命周期
// ========================================================================

// 2026-12-05 Step 4c：`PrepareSceneSwitch` 已删除（0 调用者）。
//   世界切换 = 会话换绑（SessionRegistry::Activate）+ 应用目标会话的 WorldEnvironmentData。

// ========================================================================
// 世界环境下发
//
// 数据（`WorldEnvironmentData`）是唯一真相；渲染侧服务只是**缓存 + 上传器**。
//   · 写方向：加载 / 切换 / 面板编辑后调 `ApplyEnvironment`（全量推送、幂等覆盖）
//   · 读方向：切走 / 导出前调 `CaptureEnvironmentFromServices` 把现场收进数据
// 因此服务**不需要**被 Clear() 式重置——下一次 Apply 会整体覆盖。
// ========================================================================

// tonemap 算子的字符串 ↔ 常量互转已收敛到 `World::HdrManager.h`（TonemapOpFromString /
//   TonemapStringFromOp），此处不再重复实现。

void World::ApplyEnvironment(const World::WorldEnvironmentData &env) {
    // 覆盖模式：各管理器的 Set 方法自行判断有效性（未提供 = 哨兵值 → 保持现值不动）
    DX12Engine::World::FogManager::GetInstance().SetParams(env.fog);
    DX12Engine::World::WeatherManager::GetInstance().SetParams(env.weather);

    // ── 环境光（光照 PS 读它；空向量 = 未提供）──
    if (env.HasAmbient()) {
        const auto &ambient = env.ambientLight;
        World::LightManager::GetInstance().SetAmbientLight(
            {ambient[0], ambient[1], ambient[2], ambient.size() > 3 ? ambient[3] : 1.0f});
    }

    // ── HDR / 自动曝光 / 泛光（各自管理器判断有效性）──
    DX12Engine::World::HdrManager::GetInstance().SetParams(env.hdr);
    DX12Engine::World::AutoExposureManager::GetInstance().SetParams(env.autoExposure);
    DX12Engine::World::BloomManager::GetInstance().SetParams(env.bloom);
}

void World::ApplyEnvironmentSkybox(const World::WorldEnvironmentData &env) {
    if (!env.skyboxProvided)
        return; // 未提供 → 保持现状（覆盖模式）

    auto &skyboxMgr = World::SkyboxManager::GetInstance();
    auto &water = DX12Engine::World::WaterManager::GetInstance();

    // 显式提供但句柄无效 → 按"空天空盒"处理（清空 + 清水面环境贴图）
    if (!env.skyboxTextureHandle.IsValid() || !env.skyboxGeometryHandle.IsValid()) {
        skyboxMgr.ClearSkybox();
        water.SetEnvironmentMap({});
        return;
    }

    // 强度 < 0 = 用管理器默认
    const float intensity = env.skyboxIntensity >= 0.0f ? env.skyboxIntensity : 1.0f;
    skyboxMgr.SetSkybox(env.skyboxTextureHandle, env.skyboxGeometryHandle, intensity);

    // 天空盒立方图同时作为水面环境反射贴图
    auto cubeSRV = skyboxMgr.GetCubeSRV();
    if (cubeSRV.ptr != 0)
        water.SetEnvironmentMap(cubeSRV);
}

void World::CaptureEnvironmentFromServices(World::WorldEnvironmentData &env) {
    // ── 雾（数据与运行时同一结构 → 整块取回）──
    env.fog = DX12Engine::World::FogManager::GetInstance().GetParams();

    // ── 天气（数据与运行时同一结构 → 整块取回；wetness / puddleThreshold 仍是独立标量）──
    {
        const auto &weather = DX12Engine::World::WeatherManager::GetInstance();
        auto &wd = env.weather;
        wd.rain = weather.GetRainParams();
        wd.wetness = weather.GetWetness();
        wd.lightning = weather.GetLightningParams();
        wd.lens = weather.GetLensParams();
        wd.puddleThreshold = weather.GetPuddleThreshold();
    }

    // ── 环境光（面板直接改 LightManager，故以它为准捕获；数据侧是扁平 ambientLight）──
    {
        const auto ambient = World::LightManager::GetInstance().GetAmbientLight();
        env.ambientLight = {ambient.x, ambient.y, ambient.z, ambient.w};
    }

    // ── HDR / 自动曝光 / 泛光（同一结构 → 整块取回）──
    env.hdr = DX12Engine::World::HdrManager::GetInstance().GetParams();
    env.autoExposure = DX12Engine::World::AutoExposureManager::GetInstance().GetParams();
    env.bloom = DX12Engine::World::BloomManager::GetInstance().GetParams();
}