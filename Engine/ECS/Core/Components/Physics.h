#pragma once

#include <DirectXMath.h>
#include <cstdint>

// ========================================================================
// 物理组件（2026-12-03 物理接入首段：spike）
//
// 设计取向：
//   · **纯数据**，不含 Jolt 类型（Jolt 头不扩散到 ECS 层，保持编译隔离）；
//   · 碰撞体形状先只做 Box / Sphere（骨架够用；Convex 后续按需接入 —— Jolt 的
//     `ConvexHullBuilder` 已在 `Math/BoundingVolume.cpp` 用过）；
//   · 运动类型用显式枚举，避免"bool isStatic"这种二义；
//   · `layer` 语义与 `PhysicsWorld` 的对象层一致：0 = 静态/不可动，1 = 可动。
//
// 数据流（单向）：ECS 组件 → PhysicsWorld 建体/更新；物理算完 → 只写回
// `TransformComponent.position/rotation`（scale 由场景持有，物理不碰）。
// ========================================================================

namespace DX12Engine::ECS {

/// 刚体运动类型
enum class BodyMotion : uint8_t {
    Static = 0,    ///< 不动（地形/建筑）：零代价，可参与碰撞
    Kinematic = 1, ///< 脚本驱动位置（角色、电梯）：被推不受力
    Dynamic = 2,   ///< 受力/受重力（可推箱子）
};

/// 碰撞体形状（spike 只做两种）
enum class ColliderShape : uint8_t {
    Box = 0,    ///< 盒：halfExtents（局部轴对齐）
    Sphere = 1, ///< 球：radius
};

/// ======== 刚体 ========
struct RigidBodyComponent {
    BodyMotion motion = BodyMotion::Dynamic;
    float mass = 1.0f;            ///< kg（Static/Kinematic 忽略）
    float friction = 0.4f;        ///< 摩擦系数
    float restitution = 0.0f;     ///< 弹性
    float linearDamping = 0.05f;  ///< 线性阻尼
    float angularDamping = 0.05f; ///< 角阻尼
    bool allowSleeping = true;    ///< 允许休眠（性能）
    bool useGravity = true;       ///< 动态体是否受重力
    uint32_t layer = 1;           ///< 对象层：0 = 静态层，1 = 可动层
    /// 重建标记（2026-12-03，编辑器属性卡改参数时置位）：PhysicsWorld 检测到脏 → 销毁并按当前字段重建刚体。
    bool dirty = false;
};

/// ======== 碰撞体 ========
struct ColliderComponent {
    ColliderShape shape = ColliderShape::Box;
    DirectX::XMFLOAT3 halfExtents = {0.5f, 0.5f, 0.5f}; ///< Box 半尺寸（米）
    float radius = 0.5f;                                ///< Sphere 半径（米）
    DirectX::XMFLOAT3 localOffset = {0.0f, 0.0f, 0.0f}; ///< 相对 Transform 的局部偏移
    uint32_t layer = 0;                                 ///< 对象层：0 = 静态层，1 = 可动层
    bool isTrigger = false;                             ///< 预留：触发体（不产生碰撞响应）
    /// 重建标记（2026-12-03）：形状/尺寸改动后置位 → PhysicsWorld 重建该实体刚体，改动才真正生效。
    bool dirty = false;
};

} // namespace DX12Engine::ECS
