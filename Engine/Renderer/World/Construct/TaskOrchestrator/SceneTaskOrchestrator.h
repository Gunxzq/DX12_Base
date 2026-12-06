#pragma once

#include "Asset/Definitions/SceneDescription.h"
#include "ECS/Core/Entity.h"
#include "Resource/AssetManager/AssetManager.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include "Resource/GpuResourceManager.h"
#include "Resource/Struct/MaterialHandle.h"
#include "World/Construct/ConstructData.h"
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

namespace Construct {

class SceneTaskOrchestrator {
public:
    SceneTaskOrchestrator() = default;
    ~SceneTaskOrchestrator() = default;

    SceneTaskOrchestrator(const SceneTaskOrchestrator &) = delete;
    SceneTaskOrchestrator &operator=(const SceneTaskOrchestrator &) = delete;

    using Callback = std::function<void(bool success)>;

    void Load(const Resource::SceneDescription &desc, Boot::GameContext *context,
              Resource::HeapTag heapTag = Resource::HeapTag::Default, Callback onComplete = nullptr,
              const std::string &sceneFilePath = "", uint32_t genType = GENERATOR_TYPE_SCENE_CONSTRUCTOR,
              uint64_t ownerSessionId = 0);

    /// 获取当前是否正在加载
    bool IsLoading() const { return m_loading; }

    /// 产物 → 资产描述（**双向管线的反向端**，与 `Load` 对称；无状态，可任意调用）
    ///   `sourceMeta` 提供产物不承载的资产上下文（metadata / dependencies / materials / precomputed）；
    ///   `environment` 由会话提供（环境真相在会话）；产物的数据字段覆盖之。
    ///   注意：产物 `geoMap` / `matMap` 是运行期句柄，**不回写**描述（描述里存 key）。
    static Resource::SceneDescription ToDescription(const SceneConstructData &data,
                                                    const Resource::SceneDescription &sourceMeta,
                                                    const World::WorldEnvironmentData &environment);

private:
    // 依赖加载完成后的处理
    void OnDependenciesLoaded();

    /// 场景所有依赖（含材质 buffer）GPU 就绪后的回调
    void OnReady(uint32_t taskId);

    /// 提交天空盒程序化几何任务：成功后把 GeometryHandle 写进 `m_envData`，
    ///   再释放批次子任务（有批次 → 由 onAllComplete 进装配；无批次 → 直接进装配）。
    void SubmitProceduralSkyboxGeometry();

    // ── 编排上下文 ──
    Boot::GameContext *m_context = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;
    Resource::AssetBatchPtr m_batch; // 当前加载批次的指针，用于追加子任务
    Callback m_onComplete;
    bool m_loading = false;

    // ── 异步装配输入（依赖批完成与程序化天空盒几何分属两个异步阶段，装配要用同一份数据）──
    Resource::SceneDescription m_desc;                      // 装配输入（场景描述）
    std::shared_ptr<World::WorldEnvironmentData> m_envData; // 装配中的环境数据（跨阶段共享天空盒几何句柄）
    uint32_t m_genType = GENERATOR_TYPE_SCENE_CONSTRUCTOR;  // 生成器类型（产物身份 + 事件 payload 高位）
    uint64_t m_ownerSessionId = 0;                          // 归属会话（产物 id.ownerSessionId）
    std::string m_FilePath;                                 // 场景文件路径（日志定位）
};

} // namespace Construct
} // namespace DX12Engine
