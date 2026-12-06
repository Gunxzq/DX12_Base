#pragma once

#include "Asset/Definitions/SceneDescription.h"
#include "ECS/Core/Entity.h"
#include "ECS/World.h"
#include "Renderer/World/Construct/ConstructData.h" // World::WorldEnvironmentData（世界环境内存模型）
#include "Resource/Core/GpuHandlePool.h"
#include "Resource/Struct/GeometryHandle.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace DX12Engine {

namespace Boot {
class GameContext;
}

namespace Renderer {
class RenderSlotCache;    // §4.1b/c/d 渲染槽位缓存（前向声明，指针成员）
class D3D12DeviceContext; // 环境落地入参（HDR/曝光/泛光）
} // namespace Renderer

namespace World {

// ========================================================================
// 世界生命周期状态
// ========================================================================

enum class WorldState {
    // 无 World 状态不存在：Bootstrap 在启动时创建并绑定默认 World，
    //   控制器初态即"已绑定、无实体"；实体 CRUD 驱动 Empty ↔ Active。
    Empty,     // 已绑定 World，但当前无实体（默认初态）
    Loading,   // 正在异步加载
    Active,    // 实体已构造，完全运行中
    Unloading, // 正在卸载
};

// ========================================================================
// 2026-12-05 Step 4c：`SceneTransition`（Immediate / Additive）已删除。
//   "叠加加载"在 ECS-first 模型里就是「只 spawn 不 despawn」，应由流送系统（cell 注入/卸载）
//   或编辑器操作表达，不该是引擎级枚举；该枚举全工程 0 调用者。
//   见 Docs/architecture/scene/SceneDataAndController.md §11.1#4。
// ========================================================================

// ========================================================================
// 世界事件类型（通过 MessageDispatcher 分发）
// ========================================================================

/// 实体变更事件（通过 MessageDispatcher 异步分发）
struct EntityChangeEvent {
    enum Type { Added, Removed, ComponentChanged, TransformChanged };
    Type type;
    uint64_t entity; // EntityHandle
};

/// 世界生命周期事件（通过 MessageDispatcher 异步分发）
struct WorldLifecycleEvent {
    WorldState oldState;
    WorldState newState;
    std::string worldName;
};

// ========================================================================
// 世界控制器（**控制器**，非数据所有者）
//
// 设计原则（2026-12-05 数据/控制分离定案）：
//   - `ECS::World` 是实体绝对源头；控制器不持有 Registry，只持 World 指针与世界环境数据
//   - **数据是真相**：`WorldEnvironmentData`（天空盒/环境光/雾/天气/HDR）住在这里，渲染侧服务只是缓存
//   - **控制器只更新数据**：环境赋值/下发/捕获走 `SetEnvironment` / `ApplyEnvironment` /
//   `CaptureEnvironmentFromServices`
//   - **不做序列化**（原「世界序列化器」自称已废止，§11.1#5）：`SceneDescription ↔ 数据`
//     由 `SceneLoader`（读）/ `SceneTaskOrchestrator`（构建期读）/ `SceneEditor::ExportToDescription`（写）承担
//   - 实体 CRUD 由消费者直接对 World 调用（见 Step 4a）；控制器只提供 `NotifyWorldChanged()` 副作用出口
// ========================================================================

class WorldController {
public:
    /// 进程级唯一实例（C6：引擎 CORE 侧单例）
    ///   Bootstrap 在启动时 GetInstance().Initialize(&world)；任意消费方（渲染系统 / 编辑器 / Game）
    ///   直接取同一实例，不再各自 new。**幂等**：重复 Initialize 只重绑 World/环境，不重建实例。
    static WorldController &GetInstance();

    WorldController() = default;
    virtual ~WorldController();

    WorldController(const WorldController &) = delete;
    WorldController &operator=(const WorldController &) = delete;

    // ====================================================================
    // 初始化/销毁
    // ====================================================================

    /// 初始化：绑定 World + 世界环境（内部完成赋值并下发到各子系统）
    ///   `environment` 可省略：默认用 `MakeDefaultEnvironment()`（全量引擎默认值）。
    virtual void Initialize(ECS::World *world,
                            const World::WorldEnvironmentData &environment = MakeDefaultEnvironment());

    /// 重新绑定 World（2026-12-05 Step 4b 保留说明）。
    ///   **保留原因**：它是 World **生命周期**的重绑口，唯一调用者是 World 销毁路径
    ///   （`SceneEditor::DestroySceneWorld`：被销毁的 World 正绑在控制器上时，先切到活跃会话的 World
    ///   或 nullptr，避免多处每帧 `GetRegistry()` 变成空指针访问）。
    ///   **不是**"每会话独立 World 的切换开关"——切换走会话换绑（`SessionRegistry::Activate`）。
    void SetWorld(ECS::World *world, const World::WorldEnvironmentData &environment);

    /// 销毁，清理所有实体
    virtual void Shutdown();

    // ====================================================================
    // World 访问
    // ====================================================================

    /// 获取绑定的 World 实例
    ECS::World *GetWorld() const { return m_world; }

    // ====================================================================
    // ⚠️ 2026-12-05 Step 4a：实体 CRUD **不再**由控制器转发
    //   `ECS::World` 是 ECS 绝对源头，消费者直接 `worldCtl->GetWorld()->CreateEntity()` /
    //   `DestroyEntity()` / `RemoveAllEntities()`。控制器只保留一个副作用出口
    //   `NotifyWorldChanged()`（渲染槽位缓存失效）—— 原「转发时顺带 MarkDirty」的显式化。
    //   见 Docs/architecture/scene/SceneDataAndController.md §十六 Step 4a。
    // ====================================================================

    /// 创建空实体（委托给 World，返回 uint64_t handle）
    uint64_t CreateEntity();

    /// 批量创建空实体
    std::vector<uint64_t> CreateEntities(uint32_t count);

    /// 移除实体（委托给 World）
    void RemoveEntity(uint64_t entity);

    /// 移除所有实体（世界全量切换时使用）
    void RemoveAllEntities();

    /// 设置渲染槽位缓存（§4.1b/c/d，CRUD 时 MarkDirty；Bootstrap 装配）
    void SetRenderSlotCache(Renderer::RenderSlotCache *cache) { m_renderSlotCache = cache; }

    /// 渲染槽位缓存失效出口：消费者绕过 `CreateEntity/RemoveEntity` 直接操作 `ECS::World` 时显式调用
    void NotifyWorldChanged();

    /// 获取实体组件（通过 World 访问）
    template <typename T> T *GetComponent(uint64_t entity) {
        return m_world ? m_world->GetComponent<T>(static_cast<ECS::Entity>(entity)) : nullptr;
    }

    // ====================================================================
    // 世界环境（内存模型 = WorldEnvironmentData：参数 + 服务层资源句柄）
    //
    //   数据是唯一真相；渲染侧服务（Fog / Weather / Skybox / HDR /
    //   AutoExposure / Bloom / Water）只是缓存 + 上传器，由这里的入口统一下发。
    //   · SetEnvironment / ApplyEnvironment：整块赋值后**立即下发**（幂等）
    //   · ResetEnvironmentToDefaults：无来源（角色预览）时的全量默认值兜底
    //   · CaptureEnvironmentFromServices：仅切走/导出前把服务现场收回数据
    //   见 Docs/architecture/scene/WorldDataLayering.md I9 / I10。
    // ====================================================================

    /// 整块替换环境数据并立即下发到各子系统（幂等）
    void SetEnvironment(const World::WorldEnvironmentData &environment);

    /// 重新把当前数据下发到各子系统（就地改数据后调用；幂等，全量推送）
    void ApplyEnvironment();

    /// 复位为引擎默认值（无天空盒 + 默认环境光/雾/天气/HDR/曝光/泛光）并下发
    void ResetEnvironmentToDefaults();

    /// 服务 → 数据：把服务现场捕获回数据块（仅切走/导出前调用）
    void CaptureEnvironmentFromServices();

    const World::WorldEnvironmentData &GetEnvironment() const { return m_environment; }
    World::WorldEnvironmentData &GetMutableEnvironment() { return m_environment; }
    // ====================================================================
    // 世界生命周期
    // ====================================================================

    WorldState GetState() const { return m_state; }
    const std::string &GetCurrentWorldName() const { return m_worldName; }

    // 2026-12-05 Step 4c：`PrepareSceneSwitch` 已删除（0 调用者）。
    //   它做的是「清全部实体 + 改状态」，正是 4a 删掉的全量转发；世界切换走会话换绑 + 数据应用。

    // ====================================================================
    // 2026-12-05 Step 4b：`GetAtmosphereLayer()` 已删除（全工程 0 调用者，纯单例转发）。
    //   需要 Fog / Weather / Water 时直接对应管理器单例（`FogManager::GetInstance()` 等）。
    // ====================================================================

    /// 获取内部 Registry 指针（供 Builder 系统获取 ECS 上下文）
    /// 委托给 World::GetRegistry()
    ///   **Step 4b 保留说明**：它不是"控制"接口而是数据访问器（World 的 Registry），
    ///   全工程 31 处消费者（渲染系统/构建器/面板）；删除只增加调用点噪声，不带来分层收益。
    ECS::Registry *GetRegistry() const { return m_world ? m_world->GetRegistry() : nullptr; }

protected:
    // ====================================================================
    // 内部 System 访问（不对外暴露）
    // ====================================================================

    /// 内部 System 通过此方法访问完整的 ECS 能力
    ECS::Registry *GetRegistryForInternalUse() { return m_world ? m_world->GetRegistry() : nullptr; }

    // 子类可访问的状态
    WorldState m_state = WorldState::Empty;
    std::string m_worldName;

    // World 引用（非拥有，由 Bootstrap 创建并传入）
    ECS::World *m_world = nullptr;

    // 渲染槽位缓存（§4.1b/c/d：实体 CRUD 时 MarkDirty，非拥有，Bootstrap 装配）
    Renderer::RenderSlotCache *m_renderSlotCache = nullptr;

    // 世界环境（内存模型：参数 + 服务层资源句柄；唯一真相，服务侧只是缓存）
    World::WorldEnvironmentData m_environment;

    // 注：2026-12-05 Step 3 移除了 `std::unique_ptr<RenderScene> m_renderScene` ——
    //   RenderScene 只是"管理器指针 + 共享基础设施"的转发壳，与 GameContext 重复且指向进程单例；
    //   其职责已三分归位：基础设施 → 上下文，管理器 → 服务（单例），世界卸载清理 → 控制器（服务无状态后不再需要）。
};

// ========================================================================
// 世界环境下发 —— 数据与渲染侧服务之间的**唯一**双向入口
//
// 单向数据流原则：`WorldEnvironmentData`（内存模型）是唯一真相，
//   渲染侧服务（Fog / Weather / Skybox / HDR / AutoExposure / Bloom / Water）只是**缓存 + 上传器**。
//   · `ApplyEnvironment`：参数 → 服务（雾/天气/环境光/HDR/曝光/泛光；全量推送、幂等）
//   · `ApplyEnvironmentSkybox`：天空盒资源常异步就绪，单独入口（句柄无效即清空）+ 水面环境反射贴图
//   · `CaptureEnvironmentFromServices`：服务 → 数据（**仅**在切走/导出前捕获现场）
// 详见 Docs/architecture/scene/WorldDataLayering.md §六 / I9 / I10。
// ========================================================================

/// 数据 → 服务：雾 / 天气（雨·湿润度·闪电·镜头雨效·积水阈值）/ 环境光 / HDR·曝光·泛光
void ApplyEnvironment(const World::WorldEnvironmentData &environment);

/// 数据 → 服务：仅天空盒（句柄取自数据；无天空盒或句柄无效则清空）+ 水面环境反射贴图
void ApplyEnvironmentSkybox(const World::WorldEnvironmentData &environment);

/// 服务 → 数据：把当前服务现场捕获回数据块（参数部分；天空盒句柄保持数据现值）
void CaptureEnvironmentFromServices(World::WorldEnvironmentData &environment);

} // namespace World
} // namespace DX12Engine