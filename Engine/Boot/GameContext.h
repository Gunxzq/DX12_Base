#pragma once

#include "Core/ProjectConfig.h"
#include "ECS/Core/Entity.h"
#include "GameTimer.h"
#include "Logger/Logger.h"
#include "Resource/Struct/TextureHandle.h"
#include "World/Runtime/Query/VisibleRaycaster.h"
#include "World/Scene/CameraManager.h"

// 前向声明 Renderer 命名空间中的类型
namespace DX12Engine::Renderer {
class D3D12DeviceContext;
class AmbientOcclusionManager;
class LODSystem;
class VisibleRaycaster;
class RenderSlotCache;
template <D3D12_COMMAND_LIST_TYPE Type> class CommandAllocatorPool;
template <D3D12_COMMAND_LIST_TYPE Type> class CommandListPool;
class CommandList;
} // namespace DX12Engine::Renderer

// 前向声明 World 命名空间中的类型（环境/场景管理器已迁入）
namespace DX12Engine::World {
class CameraManager;
class ReflectionProbeManager;
} // namespace DX12Engine::World

// 前向声明 DebugUI 命名空间中的类型（引擎 CORE 监控，2026-12-03）
namespace DX12Engine::DebugUI {
class MonitorHub; // 引擎监控（Bootstrap 初始化，声明式 section 聚合；见 Docs/architecture/core/EngineMonitor.md）
}

namespace DX12Engine {
namespace Renderer {
class FrameResourceManager;
struct RaycastResult;
} // namespace Renderer

namespace Resource {
class DescriptorHeapCollection;
class DepthStencilPool;
class RenderTargetPool;
class GeometryResourceManager;
class MaterialManager;
class SkeletonManager;
class AnimationManager;
class TextureManager;
} // namespace Resource
namespace Input {
class InputManager;
}

namespace Event {
class MessageDispatcher;
}

namespace ECS {
class Registry;
}

namespace Scheduler {
class FrameDriver;
}

namespace Logger {
class Logger;
}

namespace Async {
class BackgroundExecutor;
}

namespace Platform {
class Window;
}

namespace World {
class WorldController;
}

namespace Boot {

// ========================================================================
// 前向声明
// ========================================================================

class ConfigManager;
class GameTimer;

// ========================================================================
// GameContext - 依赖注入容器
// ========================================================================

class GameContext {
public:
    GameContext() = default;
    ~GameContext() = default;

    // 禁止拷贝和移动
    GameContext(const GameContext &) = delete;
    GameContext &operator=(const GameContext &) = delete;
    GameContext(GameContext &&) = delete;
    GameContext &operator=(GameContext &&) = delete;

    // ── 基础设施子系统指针 ──
    const Core::ProjectConfig *ProjectConfig = nullptr; // 项目配置（路径等）
    Platform::Window *Window = nullptr;
    ConfigManager *Config = nullptr;
    Logger::Logger *Logging = nullptr;
    GameTimer *MainTimer = nullptr;
    Event::MessageDispatcher *Dispatcher = nullptr;

    // ── 调度与数据层指针 ──
    Scheduler::FrameDriver *FrameDriver = nullptr;
    Async::BackgroundExecutor *BackgroundExecutor = nullptr;
    World::WorldController *SceneMgr = nullptr; // 世界控制器（非拥有；Bootstrap 注入）

    // ── 引擎监控（只读；Bootstrap 初始化后注入，Editor/Game 共用同一个单例）──
    //   与 CullingLayer 同款「引擎级单例 + 上下文指针」做法：采样在 FrameDriver/TaskGraphBuilder 内部，
    //   面板由 DebugUI 承载；Game 端不需要任何额外代码。
    DebugUI::MonitorHub *MonitorHub = nullptr;

    // ── 渲染子系统指针 ──
    Renderer::D3D12DeviceContext *DeviceContext = nullptr;
    World::CameraManager *CameraMgr = nullptr;

    /// 反射探针管理器（2026-12-05 Step 3）：此前只能经
    ///   `WorldController::GetRenderScene()->GetReflectionProbeManager()` 转发访问。
    ///   实例由 Bootstrap 持有（`m_reflectionProbeManager`，非单例），上下文只暴露指针。
    World::ReflectionProbeManager *ReflectionProbeMgr = nullptr;

    Renderer::FrameResourceManager *FrameResourceManager = nullptr;

    Resource::MaterialManager *MaterialMgr = nullptr;
    Resource::TextureManager *TextureMgr = nullptr;
    Resource::GeometryResourceManager *GeometryResourceManager = nullptr;
    Resource::SkeletonManager *SkeletonMgr = nullptr;
    Resource::AnimationManager *AnimationMgr = nullptr;
    Resource::DescriptorHeapCollection *DescriptorHeaps = nullptr;
    Resource::DepthStencilPool *DepthStencilPool = nullptr;
    Resource::RenderTargetPool *RenderTargetPool = nullptr;

    Input::InputManager *InputMgr = nullptr;

    Renderer::RaycastResult raycastResult;

    // 2026-08-10 清理：OctreeSystem 成员已删（空间索引走 Culling/SpatialHashGrid 门面）
    Renderer::LODSystem *LODSystem = nullptr;
    Renderer::VisibleRaycaster *VisibleRaycaster = nullptr;
    Renderer::RenderSlotCache *RenderSlotCache = nullptr; // §4.1b/c/d 缓存表（CRUD 驱动重建，Builder 每帧检查脏）

    // ── 便捷访问方法 ──
    bool IsValid() const;
    const char *GetInvalidReason() const;

    /// 获取项目配置引用
    const Core::ProjectConfig &GetProjectConfig() const;

    mutable const char *m_invalidReason = nullptr;

    UINT GetBackBufferIndex() const;
    ID3D12Resource *GetBackBuffer() const;
    uint64_t GetFenceValue(D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT);
    uint64_t GetCompletedFence() const;
    uint64_t GetNextFence() const;

    void FlushAllQueues();
    void FlushCopyQueue();
    void SubmitToCopyQueue(Renderer::CommandList &cmdList);

    // ── 命令系统便捷方法（单一声明）──
    template <D3D12_COMMAND_LIST_TYPE Type>
    typename Renderer::CommandAllocatorPool<Type>::Handle GetAllocatorHandle(uint64_t currentCompleted);

    template <D3D12_COMMAND_LIST_TYPE Type>
    typename ID3D12CommandAllocator *GetAllocator(const typename Renderer::CommandAllocatorPool<Type>::Handle &handle);

    template <D3D12_COMMAND_LIST_TYPE Type>
    typename Renderer::CommandListPool<Type>::Handle AcquireCommandListHandle(ID3D12CommandAllocator *allocator);

    template <D3D12_COMMAND_LIST_TYPE Type>
    Renderer::CommandList GetCommandList(const typename Renderer::CommandListPool<Type>::Handle &handle);

    template <D3D12_COMMAND_LIST_TYPE Type>
    void ReleaseCommandList(const typename Renderer::CommandListPool<Type>::Handle &handle);

    template <D3D12_COMMAND_LIST_TYPE Type>
    void ReleaseAllocator(const typename Renderer::CommandAllocatorPool<Type>::Handle &handle, uint64_t fenceValue);

    uint64_t GetNextSequence();

    // ── 路径解析 ──
    /// 将虚拟路径（如 "Content/Textures/xxx.dds"）解析为物理绝对路径（虚拟根 = 项目根，见 Core/Vfs.h）
    std::wstring ResolvePath(const std::wstring &relativePath) const;
};

} // namespace Boot
} // namespace DX12Engine

// 注意：模板实现已经在 GameContext.cpp 中通过显式实例化完成
// 不需要 .inl 文件，因为所有使用的类型都已经显式实例化了
