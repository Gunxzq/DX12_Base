#pragma once

#include "Asset/IO/Loader/CharacterLoader.h" // CharacterParseResult（.character 复合资产解析结果，2026-12-04 刀1）
#include "Asset/IO/Loader/SceneDescription.h"
#include "ECS/Core/Entity.h"
#include "Renderer/Material/MaterialHandle.h"
#include "Resource/AssetManager/AssetManager.h"
#include "Resource/Character/CharacterData.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include "Resource/GpuResourceManager.h"
#include "Scene/SceneConstructData.h" // 数据契约（生成器类型 ID / IntegrationTarget / SceneConstructData / key 编码）
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine {

namespace Boot {
class GameContext;
}

namespace Resource {
struct GeometryHandle;
} // namespace Resource

namespace ECS {
class Registry;
}

namespace Scene {

// ========================================================================
// SceneTaskOrchestrator — 场景构造系统
//
// 接收 SceneDescription（已解析的场景 JSON），
// 异步加载所有依赖资产，完成后发送 GeneratorTaskCompleteEvent，
// 由 SceneConstructSystem 响应并构造 ECS 实体。
//
// 职责边界：
//   AssetManager: 文件 IO → GPU 资源句柄
//   SceneTaskOrchestrator: 资源句柄 → 场景构造数据 + 材质 buffer 上传
//   SceneConstructSystem: 场景构造数据 → ECS 实体
// ========================================================================

class SceneTaskOrchestrator {
public:
    SceneTaskOrchestrator() = default;
    ~SceneTaskOrchestrator() = default;

    SceneTaskOrchestrator(const SceneTaskOrchestrator &) = delete;
    SceneTaskOrchestrator &operator=(const SceneTaskOrchestrator &) = delete;

    using Callback = std::function<void(bool success)>;

    /// 加载场景（不直接构造实体，完成后发事件）
    /// @param genType 构建身份：决定事件 payload 高位与产物 key（2026-12-04 C1）
    /// @param ownerSessionId 归属会话（非 0 → 构造系统走"会话级构建"分支，不要求匹配场景 Tab；C4）
    void LoadScene(const Resource::SceneDescription &desc, Boot::GameContext *context,
                   Resource::HeapTag heapTag = Resource::HeapTag::Default, Callback onComplete = nullptr,
                   const std::string &sceneFilePath = "", uint32_t genType = GENERATOR_TYPE_SCENE_CONSTRUCTOR,
                   uint64_t ownerSessionId = 0);

    /// 获取当前是否正在加载
    bool IsLoading() const { return m_loading; }

    // [2026-12-04] `ConstructEntity` 已归入集成阶段，且**已迁出 CORE** —— 现在直接定义在
    //   消费者 `SceneEditor`（`Editor/EditorLib/Editors/SceneEditor`）内（装配是编辑器侧上下文相关行为，CORE 不提供）。
    //   编排器（本类）不再持有装配声明，职责收敛为"依赖批 → 材质注册 → 就绪编排 → 发事件"。

private:
    // 依赖加载完成后的处理
    void OnDependenciesLoaded();

    /// 场景所有依赖（含材质 buffer）GPU 就绪后的回调
    void OnSceneReady(uint64_t sceneId);

    Resource::SceneDescription m_desc;
    std::string m_sceneFilePath; // 原始场景文件路径
    Boot::GameContext *m_context = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;
    Resource::AssetBatchPtr m_batch; // 当前加载批次的指针，用于追加子任务
    Callback m_onComplete;
    bool m_loading = false;

    /// 本次构建的归属会话（0 = 普通场景构建；非 0 = 会话级构建，构造系统不要求匹配 Tab）
    uint64_t m_ownerSessionId = 0;

    uint32_t m_genType = GENERATOR_TYPE_SCENE_CONSTRUCTOR;
    uint32_t m_taskId = 0;

    // 程序化生成的天空盒几何体句柄（Tab 切换时保持存活）
    std::vector<Resource::GeometryHandle> m_skyboxProceduralHandles;
};

} // namespace Scene
} // namespace DX12Engine
