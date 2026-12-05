#include "SceneManager.h"
#include "Boot/GameContext.h"
#include "ECS/World.h"
#include "Renderer/Effects/AO/AmbientOcclusionManager.h"
#include "Renderer/PipelineLayer/RenderSlotCache.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Scene/LightManager/LightManager.h"
#include "Renderer/Scene/ReflectionProbeManager/ReflectionProbeManager.h"
#include "Renderer/Environment/EnvironmentLayer.h" // 大气环境层（Fog/Weather/Water 的统一入口）
#include "Resource/Core/DescriptorHeapCollection.h"

using namespace DX12Engine;
using namespace DX12Engine::Scene;

// ========================================================================
// 构造/析构
// ========================================================================

SceneManager::~SceneManager() { Shutdown(); }

// 大气环境层（2026-12-03）：场景管理器作为上层统一入口返回该层，
//   上层（Editor/Game/系统）经 EnvironmentLayer 访问 Fog/Weather/Water，而不是各自 include 三个管理器。
Renderer::Environment::EnvironmentLayer &SceneManager::GetAtmosphereLayer() {
    return Renderer::Environment::EnvironmentLayer::Get();
}

// ========================================================================
// 初始化/销毁
// ========================================================================

void SceneManager::Initialize(ECS::World *world) {
    if (m_world)
        return;

    m_world = world;
    m_state = SceneState::None;

    // 创建 RenderScene 渲染上下文容器（不设指针，由 Bootstrap 后续配置）
    m_renderScene = std::make_unique<RenderScene>();
}

void SceneManager::SetWorld(ECS::World *world) {
    // 2026-12-03：每场景独立 World/Registry —— 切换场景时重绑。
    //   **不要重建 m_renderScene**：Bootstrap 已向其中注入 LightManager / ReflectionProbeManager /
    //   AmbientOcclusionManager / DescriptorHeaps / DeviceContext（Bootstrap.cpp:655 起）。
    //   重建会让这些指针变空 → 下一次 GetRenderScene()->GetLightManager() 等访问即
    //   空指针成员访问闪退（实测 0xC0000005 @ 0x5128）。场景相关内容由各构建器每帧重建。
    m_world = world;
    m_state = SceneState::None;
}

void SceneManager::Shutdown() {
    if (!m_world)
        return;

    // 销毁所有实体
    m_world->RemoveAllEntities();

    m_world = nullptr;
    m_state = SceneState::None;
}

// ========================================================================
// 实体管理（委托给 World）
// ========================================================================

uint64_t SceneManager::CreateEntity() {
    if (!m_world)
        return UINT64_MAX;

    auto entity = m_world->CreateEntity();
    // §4.1b/c/d：实体 CRUD → 缓存表 MarkDirty（下帧 Builder 检查后重建）
    if (m_renderSlotCache)
        m_renderSlotCache->MarkDirty();
    return static_cast<uint64_t>(entity);
}

std::vector<uint64_t> SceneManager::CreateEntities(uint32_t count) {
    std::vector<uint64_t> handles;
    if (!m_world || count == 0)
        return handles;

    handles.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        handles.push_back(CreateEntity());
    }
    return handles;
}

void SceneManager::RemoveEntity(uint64_t entity) {
    if (!m_world)
        return;

    m_world->DestroyEntity(static_cast<ECS::Entity>(entity));
    // §4.1b/c/d：实体 CRUD → 缓存表 MarkDirty
    if (m_renderSlotCache)
        m_renderSlotCache->MarkDirty();
}

void SceneManager::RemoveAllEntities() {
    if (!m_world)
        return;

    m_world->RemoveAllEntities();
    // §4.1b/c/d：实体 CRUD → 缓存表 MarkDirty（场景切换全量清理）
    if (m_renderSlotCache)
        m_renderSlotCache->MarkDirty();
}

// ========================================================================
// 环境状态
// ========================================================================

void SceneManager::SetSkybox(const Resource::SkyboxDesc &skybox) { m_skybox = skybox; }

void SceneManager::SetEnvironment(const Resource::EnvironmentDesc &env) { m_environment = env; }

// ========================================================================
// 场景生命周期
// ========================================================================

void SceneManager::PrepareSceneSwitch(const std::string &newSceneName, SceneTransition transition) {
    if (!m_world)
        return;

    // 清除所有实体
    m_world->RemoveAllEntities();

    // 更新场景名称和状态
    m_sceneName = newSceneName;
    m_state = SceneState::Active;
}