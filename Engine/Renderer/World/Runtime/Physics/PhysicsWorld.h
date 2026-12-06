#pragma once

#include "ECS/Core/Entity.h"
#include <DirectXMath.h>
#include <cstdint>
#include <memory>
#include <vector>

// ========================================================================
// PhysicsWorld — Jolt 物理世界封装（2026-12-03 物理接入首段 spike）
//
// 设计要点：
//   · **Jolt 类型不出现在本头文件**（PIMPL）：ECS 层与编辑器只看到 DirectX 类型，
//     Jolt 头只在 .cpp 里出现 → 编译隔离、可随时替换后端；
//   · **固定步长在内部**：`Step(deltaTime)` 自己累加、按 1/60 最多补 4 步，
//     渲染帧可变、物理步固定（避免高速物体穿透与帧率耦合）；
//   · **单向数据流**：`SyncFromECS` 建体/更新 kinematic（ECS → 物理）；
//     `SyncToECS` 只把动态体的 position/rotation 写回 `TransformComponent`
//     （scale 仍由场景持有，物理不碰）；
//   · 单例 `Get()`：当前基线是单场景（多 Tab 方向已搁置），与引擎其他单例管理器一致。
//
// 还没做的（刻意留到下一段，避免一次铺太大）：
//   · 角色控制器（Jolt `CharacterVirtual`）、触发体回调、关节/软体；
//   · 碰撞体形状只支持 Box / Sphere（凸包后续接 `ConvexHullBuilder`，Math 层已在用）；
//   · 质量属性走形状密度（未做 per-body mass 覆盖）。
// ========================================================================

namespace DX12Engine::ECS {
class Registry;
}

namespace DX12Engine::Physics {

class PhysicsWorld {
public:
    static PhysicsWorld &Get();

    /// 创建 Jolt 世界（重复调用幂等）。maxBodies 给足余量后可在线扩容需重建。
    bool Initialize(uint32_t maxBodies = 8192);
    void Shutdown();
    bool IsReady() const;

    /// 固定步长推进：内部累加 dt，按 1/60 前进（最多补 4 步）；返回实际执行的步数。
    /// 说明：调用点每帧调一次即可（dt 用 MainTimer 的 delta）。
    /// **仿真暂停时（`SetSimulationEnabled(false)`）直接返回 0，不推进、也不补步。**
    int Step(float deltaTime);

    /// 仿真开关（编辑器视口工具栏的"暂停/继续"）。**默认关闭 = 暂停**（用户 2026-12-03 定案：
    ///   进编辑器先摆位，按播放才开始模拟，与大型引擎 Simulate 默认关闭一致）：
    ///   · 关闭时 `Step` 不推进、`SyncToECS` 不回写 —— 手拖实体不会被物理拽回去；
    ///   · 同时 `SyncFromECS` 会把 ECS 的 Transform 推给**所有已建体**（含 Dynamic），
    ///     于是"暂停 → 摆到新位置 → 继续"从新位置开始（对齐大型引擎的 simulate 开关语义）。
    void SetSimulationEnabled(bool enabled);
    bool IsSimulationEnabled() const;

    /// ECS → 物理：为新出现的 `ColliderComponent` 建体；对 Kinematic 体同步位置/旋转。
    /// 返回本帧新建的体数量（用于日志/调试）。
    int SyncFromECS(ECS::Registry &registry);

    /// 物理 → ECS：把 Dynamic 体的位置/旋转写回 `TransformComponent`（Static/Kinematic 跳过）。
    /// **返回值 = 本帧真正改写过的实体数**（位姿未变/非有限值都跳过）——
    /// 调用方据此决定是否把剔除/空间索引置脏（物理移动过的实体，其剔除包围盒必须重算）。
    /// `outMovedEntities`（可选）：收集本帧被改写的实体，供上层做"成员出入"感知（O(移动数)）。
    int SyncToECS(ECS::Registry &registry, std::vector<ECS::Entity> *outMovedEntities = nullptr);

    /// 调试线：按 Collider 形状输出世界空间线段（x/y/z 成对，供 WireframeManager 用）。
    /// 近似：盒按 transform 旋转后的 12 条棱；球按 3 个正交大圆。
    void CollectDebugLines(ECS::Registry &registry, std::vector<DirectX::XMFLOAT3> &outLines) const;

    /// 已跟踪的体数量（调试/监控用）
    uint32_t GetBodyCount() const;

    /// 已完成物理步的总数（调试/监控用）
    uint64_t GetStepCount() const;

    PhysicsWorld();
    ~PhysicsWorld();
    PhysicsWorld(const PhysicsWorld &) = delete;
    PhysicsWorld &operator=(const PhysicsWorld &) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace DX12Engine::Physics
