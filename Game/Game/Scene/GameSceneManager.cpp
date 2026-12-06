#include "GameSceneManager.h"
#include "Asset/IO/Loader/SceneLoader.h"
#include "Boot/GameContext.h"
#include "Core/SharedDataStore/SharedDataStore.h"
#include "ECS/Core/Registry.h"
#include "Event/EventTypes.h"
#include "Event/MessageDispatcher.h"
#include "Framework/SystemRegistry.h"
#include "Scene/SceneConstructor.h"

using namespace DX12Engine;
using namespace DX12Engine::ECS;
using namespace DX12Engine::Event;
using namespace DX12Engine::Scheduler;

// ========================================================================
// 初始化/销毁
// ========================================================================

void GameSceneManager::Initialize(DX12Engine::World::WorldController *sceneMgr, DX12Engine::Boot::GameContext *context) {
    if (m_initialized)
        return;

    m_sceneMgr = sceneMgr;
    m_context = context;
    m_initialized = true;
}

void GameSceneManager::Shutdown() {
    if (!m_initialized)
        return;

    m_sceneCtor.reset();
    m_sceneMgr = nullptr;
    m_context = nullptr;
    m_initialized = false;
}

// ========================================================================
// 场景构造系统注册
// ========================================================================

void GameSceneManager::RegisterSceneConstructSystem() {
    if (!m_initialized || !m_sceneMgr)
        return;

    SystemRegistry::Register(
        {.name = "SceneConstructSystem",
         .func =
             [this](const MessageContext &ctx) {
                 // payload: 高位 = 生成器类型, 低位 = 任务数据（sceneId）
                 uint32_t generatorType = static_cast<uint32_t>((ctx.payload >> 32) & 0xFFFFFFFF);
                 uint32_t sceneId = static_cast<uint32_t>(ctx.payload & 0xFFFFFFFF);

                 // 只处理 SceneConstructor 的完成事件
                 if (generatorType != DX12Engine::Construct::GENERATOR_TYPE_SCENE_CONSTRUCTOR)
                     return;

                 std::string storeKey = "scene_construct_" + std::to_string(sceneId);
                 m_context->Logging->Info("[SceneConstructSystem] Triggered (id={}, key={})", sceneId, storeKey);

                 auto &store = Core::SharedDataStore::GetInstance();
                 auto sceneData = store.GetTypedData<DX12Engine::Construct::SceneConstructData>(storeKey);
                 if (!sceneData) {
                     m_context->Logging->Error("[SceneConstructSystem] Scene data not found: {}", storeKey);
                     return;
                 }

                 m_context->Logging->Info("[SceneConstructSystem] Found data: entities={}, geoMap={}, matMap={}",
                                          sceneData->entities.size(), sceneData->geoMap.size(),
                                          sceneData->matMap.size());

                 // 构造所有实体
                 OnSceneConstructReady(*sceneData);

                 store.RemoveTypedData(storeKey);
             },
         .phase = TaskPhase::Render,
         .threadType = ThreadType::Main,
         .priority = TaskPriority::Normal,
         .interestedMessages = {static_cast<uint32_t>(Event::EventType::GeneratorTaskCompleteEvent)}});
}

// ========================================================================
// 异步场景加载
// ========================================================================

void GameSceneManager::LoadSceneAsync(const std::string &filePath) {
    if (!m_initialized || !m_context)
        return;

    m_context->Logging->Info("[GameSceneManager] Loading scene: {}", filePath);

    // Step 1: SceneLoader 解析 JSON → SceneDescription
    DX12Engine::Resource::SceneDescription desc;
    try {
        desc = DX12Engine::Resource::SceneLoader::LoadFromFile(std::filesystem::path(filePath));
    } catch (const std::exception &e) {
        m_context->Logging->Error("[GameSceneManager] Failed to load scene file: {}", e.what());
        return;
    }

    // Step 2: SceneConstructor 异步加载依赖
    // SceneConstructor 生命周期由 m_sceneCtor 持有，加载完成后自动释放
    m_sceneCtor = std::make_unique<DX12Engine::Scene::SceneConstructor>();
    m_sceneCtor->LoadScene(desc, m_context, DX12Engine::Resource::HeapTag::Default, [this](bool success) {
        m_context->Logging->Info("[GameSceneManager] Scene load {}", success ? "succeeded" : "failed");
        m_sceneCtor.reset();
    });
}

// ========================================================================
// 场景构造完成处理
// ========================================================================

void GameSceneManager::OnSceneConstructReady(const Construct::SceneConstructData &sceneData) {
    if (!m_sceneMgr)
        return;

    auto *registry = m_sceneMgr->GetRegistry();

    // 设置场景环境数据（2026-12-05 Step 0）：一次写入**完整**数据块（天空盒/环境光/雾/天气/HDR）。
    //   等价于原先"条件写 skybox + environment"两步（编排器无条件填充这两项），
    //   新增字段目前无渲染消费方，属影子数据；Step 1 起才切换为从本块取值。
    m_sceneMgr->SetSceneEnvironment(sceneData.sceneEnvironment);

    uint32_t constructed = 0;

    // 2026-08-18 修复：实例池预分配（对齐 Editor 端 EditorSceneManager::OnSceneConstructReady——
    // 此前无调用者，ConstructEntity 内 AllocateInstanceData 恒失败 → instanceDataIndex 全 UINT32_MAX →
    // 构建器 BuildOpaqueRenderItemIndirect 全部跳过 → 剔除 dispatch 链路断）
    m_sceneMgr->PreallocateInstanceData(static_cast<uint32_t>(sceneData.entities.size()));

    for (const auto &eDesc : sceneData.entities) {
        // Step 1: 创建空实体（2026-12-05 Step 4a：直接走 World + 显式缓存失效通知）
        uint64_t handle = static_cast<uint64_t>(m_sceneMgr->GetWorld()->CreateEntity());
        m_sceneMgr->NotifyWorldChanged();
        auto entity = static_cast<ECS::Entity>(handle);

        // Step 2: 生成器创建组件
        Scene::SceneConstructor::ConstructEntity(entity, eDesc, sceneData.geoMap, sceneData.matMap, registry,
                                                 m_context);

        // Step 3: 场景构造完成，继续下一个实体
        constructed++;
    }

    m_context->Logging->Info("[GameSceneManager] Scene '{}' constructed: {} entities", sceneData.sceneName,
                             constructed);
}