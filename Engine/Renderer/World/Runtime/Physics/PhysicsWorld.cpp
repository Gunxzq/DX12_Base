#include "PhysicsWorld.h"

#include "ECS/Core/Components/Misc.h" // StaticComponent（写回后让静态烘焙缓存失效）
#include "ECS/Core/Components/Physics.h"
#include "ECS/Core/Components/Transform.h"
#include "ECS/Core/Registry.h"

// Jolt 头只出现在实现里（PIMPL 隔离；Jolt/Jolt.h 必须最先包含）
#include <Jolt/Jolt.h>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayerInterfaceTable.h>
#include <Jolt/Physics/Collision/BroadPhase/ObjectVsBroadPhaseLayerFilterTable.h>
#include <Jolt/Physics/Collision/ObjectLayerPairFilterTable.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/PhysicsSettings.h> // cMaxPhysicsJobs / cMaxPhysicsBarriers
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/RegisterTypes.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Physics {
namespace {

// 对象层：0 = 静态/不可动，1 = 可动；两层都映射到各自 broadphase 层，碰撞对由过滤表决定
constexpr JPH::ObjectLayer kLayerStatic = 0;
constexpr JPH::ObjectLayer kLayerMoving = 1;
constexpr JPH::uint kNumObjectLayers = 2;
constexpr JPH::uint kNumBroadPhaseLayers = 2;
constexpr JPH::BroadPhaseLayer kBroadPhaseStatic{0};
constexpr JPH::BroadPhaseLayer kBroadPhaseMoving{1};

constexpr float kFixedStep = 1.0f / 60.0f;
constexpr int kMaxSubSteps = 4;
constexpr float kMaxFrameDelta = 0.25f;

inline JPH::RVec3 ToJolt(const DirectX::XMFLOAT3 &v) { return JPH::RVec3(v.x, v.y, v.z); }
inline JPH::Quat ToJoltQuat(const DirectX::XMFLOAT4 &q) { return JPH::Quat(q.x, q.y, q.z, q.w); }

/// Jolt 的 Trace 回调（`JPH::Trace` 默认是空指针，Jolt 一旦报内部告警/断言就会走它 → 必须接上，
/// 否则空指针调用直接崩）。这里直接用 stderr，避免把引擎日志系统拉进物理模块。
void JoltTraceImpl(const char *inFMT, ...) {
    va_list list;
    va_start(list, inFMT);
    char buffer[1024];
    vsnprintf(buffer, sizeof(buffer), inFMT, list);
    va_end(list);
    fprintf(stderr, "[Jolt] %s\n", buffer);
}

} // namespace

struct PhysicsWorld::Impl {
    bool initialized = false;

    JPH::TempAllocatorImpl *tempAllocator = nullptr;
    JPH::JobSystemThreadPool *jobSystem = nullptr;

    std::unique_ptr<JPH::BroadPhaseLayerInterfaceTable> bpLayerInterface;
    std::unique_ptr<JPH::ObjectLayerPairFilterTable> objectLayerPairFilter;
    std::unique_ptr<JPH::ObjectVsBroadPhaseLayerFilterTable> objectVsBpLayerFilter;
    std::unique_ptr<JPH::PhysicsSystem> system;

    std::vector<JPH::ShapeRefC> shapes; ///< 形状保活（BodyCreationSettings 也会持 Ref，这里显式持有便于排查）
    std::unordered_map<ECS::Entity, JPH::BodyID> bodies;
    std::vector<ECS::Entity> order; ///< 稳定遍历顺序（调试/同步用）

    float accumulator = 0.0f;
    uint64_t stepCount = 0;
    /// 仿真开关（编辑器视口工具栏"暂停/继续"）。**默认暂停**（2026-12-03 用户定案：
    ///   进编辑器先摆位、按播放才开始模拟，与大型引擎的 Simulate 默认关闭一致）：
    ///   暂停时 Step 不推进、SyncToECS 不回写，SyncFromECS 反而把 ECS 位置推给所有已建体。
    bool simulationEnabled = false;
};

PhysicsWorld &PhysicsWorld::Get() {
    static PhysicsWorld instance;
    return instance;
}

PhysicsWorld::PhysicsWorld() : m_impl(std::make_unique<Impl>()) {}

PhysicsWorld::~PhysicsWorld() { Shutdown(); }

bool PhysicsWorld::Initialize(uint32_t maxBodies) {
    auto &d = *m_impl;
    if (d.initialized)
        return true;

    JPH::RegisterDefaultAllocator();
    JPH::Trace = JoltTraceImpl; // 必须接上，否则 Jolt 报内部告警时是空指针调用
    // Jolt 5.5：Factory 实例是驼峰命名的静态成员 `sInstance`（旧写法 `s_instance` 已不存在）
    JPH::Factory::sInstance = new JPH::Factory();
    JPH::RegisterTypes();

    d.tempAllocator = new JPH::TempAllocatorImpl(16u * 1024u * 1024u);
    d.jobSystem = new JPH::JobSystemThreadPool(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers, 2);

    d.bpLayerInterface = std::make_unique<JPH::BroadPhaseLayerInterfaceTable>(kNumObjectLayers, kNumBroadPhaseLayers);
    d.bpLayerInterface->MapObjectToBroadPhaseLayer(kLayerStatic, kBroadPhaseStatic);
    d.bpLayerInterface->MapObjectToBroadPhaseLayer(kLayerMoving, kBroadPhaseMoving);

    d.objectLayerPairFilter = std::make_unique<JPH::ObjectLayerPairFilterTable>(kNumObjectLayers);
    d.objectLayerPairFilter->EnableCollision(kLayerStatic, kLayerMoving); // 静态 ↔ 动态
    d.objectLayerPairFilter->EnableCollision(kLayerMoving, kLayerMoving); // 动态 ↔ 动态

    d.objectVsBpLayerFilter = std::make_unique<JPH::ObjectVsBroadPhaseLayerFilterTable>(
        *d.bpLayerInterface, kNumBroadPhaseLayers, *d.objectLayerPairFilter, kNumObjectLayers);

    d.system = std::make_unique<JPH::PhysicsSystem>();
    d.system->Init(maxBodies, /*numBodyMutexes*/ 0, /*maxBodyPairs*/ maxBodies,
                   /*maxContactConstraints*/ 2048u, *d.bpLayerInterface, *d.objectVsBpLayerFilter,
                   *d.objectLayerPairFilter);
    d.system->SetGravity(JPH::Vec3(0.0f, -9.81f, 0.0f));

    d.initialized = true;
    return true;
}

void PhysicsWorld::Shutdown() {
    auto &d = *m_impl;
    if (!d.initialized)
        return;

    if (d.system) {
        auto &bi = d.system->GetBodyInterface();
        for (auto &kv : d.bodies) {
            if (!kv.second.IsInvalid())
                bi.DestroyBody(kv.second);
        }
    }
    d.bodies.clear();
    d.order.clear();
    d.shapes.clear();
    d.system.reset();
    d.objectVsBpLayerFilter.reset();
    d.objectLayerPairFilter.reset();
    d.bpLayerInterface.reset();

    delete d.jobSystem;
    d.jobSystem = nullptr;
    delete d.tempAllocator;
    d.tempAllocator = nullptr;

    JPH::UnregisterTypes();
    delete JPH::Factory::sInstance;
    JPH::Factory::sInstance = nullptr;
    // 注意：Jolt 5.5 **没有** UnregisterDefaultAllocator（旧版有）；RegisterDefaultAllocator 是可重复调用的
    //       （`Jolt/Core/Memory.h:35`），因此这里不需要成对注销。

    d.initialized = false;
    d.accumulator = 0.0f;
    d.stepCount = 0;
}

bool PhysicsWorld::IsReady() const { return m_impl->initialized; }

void PhysicsWorld::SetSimulationEnabled(bool enabled) { m_impl->simulationEnabled = enabled; }

bool PhysicsWorld::IsSimulationEnabled() const { return m_impl->simulationEnabled; }

int PhysicsWorld::Step(float deltaTime) {
    auto &d = *m_impl;
    if (!d.initialized)
        return 0;

    // 仿真暂停（编辑器视口工具栏"暂停"）：不推进，也不累积 dt（避免恢复时一次性补几百步）
    if (!d.simulationEnabled) {
        d.accumulator = 0.0f;
        return 0;
    }

    // dt 防御：负值/超大（加载卡顿）时不追补，避免"越补越慢"的死循环
    if (deltaTime < 0.0f)
        deltaTime = 0.0f;
    if (deltaTime > kMaxFrameDelta)
        deltaTime = kMaxFrameDelta;

    d.accumulator += deltaTime;

    int steps = 0;
    while (d.accumulator >= kFixedStep && steps < kMaxSubSteps) {
        d.system->Update(kFixedStep, /*collisionSteps*/ 1, d.tempAllocator, d.jobSystem);
        d.accumulator -= kFixedStep;
        ++d.stepCount;
        ++steps;
    }
    // 追不上就丢弃积压（宁可慢一点，也不要雪崩式补步）
    if (steps == kMaxSubSteps)
        d.accumulator = 0.0f;
    return steps;
}

int PhysicsWorld::SyncFromECS(ECS::Registry &registry) {
    auto &d = *m_impl;
    if (!d.initialized)
        return 0;

    auto &bi = d.system->GetBodyInterface();
    int created = 0;

    // ── 编辑后重建（2026-12-03）：属性卡改参数 → 组件置 dirty → 这里先销毁旧体 ──
    //   先预扫描再统一删除（避免在下面遍历 d.order 时改动容器）；被删掉的实体在同一帧会走
    //   "首次出现"分支、按当前字段重建刚体 → 属性卡的改动**下一帧即生效**。
    if (!d.order.empty()) {
        std::vector<ECS::Entity> staleBodies;
        for (auto entity : d.order) {
            auto *rbEdit = registry.TryGetComponent<ECS::RigidBodyComponent>(entity);
            auto *colEdit = registry.TryGetComponent<ECS::ColliderComponent>(entity);
            if (!(rbEdit && rbEdit->dirty) && !(colEdit && colEdit->dirty))
                continue;
            if (rbEdit)
                rbEdit->dirty = false;
            if (colEdit)
                colEdit->dirty = false;
            staleBodies.push_back(entity);
        }
        for (auto entity : staleBodies) {
            auto it = d.bodies.find(entity);
            if (it != d.bodies.end()) {
                if (!it->second.IsInvalid()) {
                    bi.RemoveBody(it->second);
                    bi.DestroyBody(it->second);
                }
                d.bodies.erase(it);
            }
            d.order.erase(std::remove(d.order.begin(), d.order.end(), entity), d.order.end());
        }
    }

    auto view = registry.view<ECS::TransformComponent, ECS::ColliderComponent>();
    for (auto entity : view) {
        const auto &tf = view.get<ECS::TransformComponent>(entity);
        const auto &col = view.get<ECS::ColliderComponent>(entity);
        const auto *rb = registry.TryGetComponent<ECS::RigidBodyComponent>(entity);

        const bool dynamic = rb && rb->motion == ECS::BodyMotion::Dynamic;
        const bool kinematic = rb && rb->motion == ECS::BodyMotion::Kinematic;

        const JPH::RVec3 pos(tf.position.x + col.localOffset.x, tf.position.y + col.localOffset.y,
                             tf.position.z + col.localOffset.z);
        const JPH::Quat rot = ToJoltQuat(tf.rotation);

        auto it = d.bodies.find(entity);
        if (it == d.bodies.end()) {
            // ── 首次出现：建体（形状按 Collider 生成）──
            JPH::ShapeRefC shape;
            if (col.shape == ECS::ColliderShape::Sphere) {
                shape = new JPH::SphereShape((std::max)(col.radius, 0.01f));
            } else {
                JPH::Vec3 he((std::max)(col.halfExtents.x, 0.01f), (std::max)(col.halfExtents.y, 0.01f),
                             (std::max)(col.halfExtents.z, 0.01f));
                shape = new JPH::BoxShape(he, 0.02f);
            }
            if (shape.GetPtr() == nullptr)
                continue;

            const JPH::EMotionType motion = dynamic
                                                ? JPH::EMotionType::Dynamic
                                                : (kinematic ? JPH::EMotionType::Kinematic : JPH::EMotionType::Static);
            const JPH::ObjectLayer layer = (motion == JPH::EMotionType::Static) ? kLayerStatic : kLayerMoving;

            JPH::BodyCreationSettings settings(shape.GetPtr(), pos, rot, motion, layer);
            if (rb) {
                settings.mFriction = rb->friction;
                settings.mRestitution = rb->restitution;
                settings.mLinearDamping = rb->linearDamping;
                settings.mAngularDamping = rb->angularDamping;
                settings.mAllowSleeping = rb->allowSleeping;
                if (!rb->useGravity)
                    settings.mGravityFactor = 0.0f;
                if (dynamic && rb->mass > 0.0f) {
                    settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
                    settings.mMassPropertiesOverride.mMass = rb->mass;
                }
            }

            const JPH::BodyID id =
                bi.CreateAndAddBody(settings, dynamic ? JPH::EActivation::Activate : JPH::EActivation::DontActivate);
            if (id.IsInvalid())
                continue;

            d.shapes.push_back(shape);
            d.bodies.emplace(entity, id);
            d.order.push_back(entity);
            ++created;
        } else if (kinematic || !d.simulationEnabled) {
            // ── Kinematic：ECS 是权威，位置/旋转由场景推送（不读回）──
            // ── 仿真暂停时同理：把 ECS 的 Transform 推给**所有已建体**（含 Dynamic），
            //    这样"暂停 → 手拖到新位置 → 继续"从新位置开始（对齐大型引擎 simulate 开关语义）──
            bi.SetPositionAndRotation(it->second, pos, rot, JPH::EActivation::Activate);
        }
    }
    return created;
}

int PhysicsWorld::SyncToECS(ECS::Registry &registry, std::vector<ECS::Entity> *outMovedEntities) {
    auto &d = *m_impl;
    if (!d.initialized)
        return 0;

    // 仿真暂停时**不回写**：手拖实体后不会被物理的旧位置覆盖（ECS 保持权威）
    if (!d.simulationEnabled)
        return 0;

    int written = 0;
    auto &bi = d.system->GetBodyInterface();
    for (auto entity : d.order) {
        const auto *rb = registry.TryGetComponent<ECS::RigidBodyComponent>(entity);
        if (!rb || rb->motion != ECS::BodyMotion::Dynamic)
            continue; // 只有动态体由物理驱动
        auto *tf = registry.TryGetComponent<ECS::TransformComponent>(entity);
        if (!tf)
            continue;
        auto it = d.bodies.find(entity);
        if (it == d.bodies.end() || it->second.IsInvalid())
            continue;

        const JPH::RVec3 p = bi.GetPosition(it->second);
        const JPH::Quat q = bi.GetRotation(it->second);
        const float px = static_cast<float>(p.GetX());
        const float py = static_cast<float>(p.GetY());
        const float pz = static_cast<float>(p.GetZ());

        // 防御 1：非有限值绝不写进 ECS —— NaN/Inf 会让整条实例链（矩阵/包围盒/剔除）失效，
        //   外部表现就是"物体闪烁/忽隐忽现"。出现即跳过并只告警一次。
        if (!std::isfinite(px) || !std::isfinite(py) || !std::isfinite(pz) || !std::isfinite(q.GetX()) ||
            !std::isfinite(q.GetY()) || !std::isfinite(q.GetZ()) || !std::isfinite(q.GetW())) {
            static bool s_warnedNonFinite = false;
            if (!s_warnedNonFinite) {
                s_warnedNonFinite = true;
                fprintf(stderr, "[PhysicsWorld] 非有限刚体位姿，已跳过写回（后续同类告警静默）\n");
            }
            continue;
        }

        // 防御 2：位姿没变就不写 —— 静止/休眠体逐帧写入会驱动下游"每帧重算包围盒/重传实例"，
        //   是"物体看起来在抖/闪"的常见来源。阈值按 1e-5 米/1e-5 四元数分量。
        const bool unchanged = std::abs(tf->position.x - px) < 1e-5f && std::abs(tf->position.y - py) < 1e-5f &&
                               std::abs(tf->position.z - pz) < 1e-5f && std::abs(tf->rotation.x - q.GetX()) < 1e-5f &&
                               std::abs(tf->rotation.y - q.GetY()) < 1e-5f &&
                               std::abs(tf->rotation.z - q.GetZ()) < 1e-5f &&
                               std::abs(tf->rotation.w - q.GetW()) < 1e-5f;
        if (unchanged)
            continue;

        // 注意：建体时碰撞体带 localOffset，这里只写回刚体中心（spike 简化，偏移在 Collider 侧保留）
        tf->position = {px, py, pz};
        tf->rotation = {q.GetX(), q.GetY(), q.GetZ(), q.GetW()};

        // 动了就必须让"静态烘焙缓存"失效：否则剔除/实例侧会继续用旧 cachedWorld / cachedWorldBounds，
        // 表现就是物体在"新位置/旧位置"之间逐帧来回（RenderDoc 里 1 帧有 1 帧无）。
        if (auto *sc = registry.TryGetComponent<ECS::StaticComponent>(entity)) {
            sc->worldDirty = true;
            sc->hasCachedWorldBounds = false;
        }
        if (outMovedEntities)
            outMovedEntities->push_back(entity);
        ++written;
    }
    return written;
}

void PhysicsWorld::CollectDebugLines(ECS::Registry &registry, std::vector<DirectX::XMFLOAT3> &outLines) const {
    const auto &d = *m_impl;
    if (!d.initialized)
        return;

    auto view = registry.view<ECS::TransformComponent, ECS::ColliderComponent>();
    for (auto entity : view) {
        const auto &tf = view.get<ECS::TransformComponent>(entity);
        const auto &col = view.get<ECS::ColliderComponent>(entity);
        const DirectX::XMFLOAT3 center = {tf.position.x + col.localOffset.x, tf.position.y + col.localOffset.y,
                                          tf.position.z + col.localOffset.z};
        const DirectX::XMVECTOR q = DirectX::XMLoadFloat4(&tf.rotation);
        const DirectX::XMMATRIX rotM = DirectX::XMMatrixRotationQuaternion(q);

        if (col.shape == ECS::ColliderShape::Sphere) {
            const float r = (std::max)(col.radius, 0.01f);
            constexpr int kSeg = 16;
            for (int axis = 0; axis < 3; ++axis) {
                for (int i = 0; i < kSeg; ++i) {
                    const float a0 = DirectX::XM_2PI * static_cast<float>(i) / kSeg;
                    const float a1 = DirectX::XM_2PI * static_cast<float>(i + 1) / kSeg;
                    for (int k = 0; k < 2; ++k) {
                        const float a = (k == 0) ? a0 : a1;
                        DirectX::XMFLOAT3 p = {0.0f, 0.0f, 0.0f};
                        if (axis == 0) {
                            p = {0.0f, std::cos(a) * r, std::sin(a) * r};
                        } else if (axis == 1) {
                            p = {std::cos(a) * r, 0.0f, std::sin(a) * r};
                        } else {
                            p = {std::cos(a) * r, std::sin(a) * r, 0.0f};
                        }
                        DirectX::XMFLOAT3 rotated;
                        DirectX::XMStoreFloat3(&rotated,
                                               DirectX::XMVector3TransformCoord(DirectX::XMLoadFloat3(&p), rotM));
                        outLines.push_back({center.x + rotated.x, center.y + rotated.y, center.z + rotated.z});
                    }
                }
            }
            continue;
        }

        // Box：8 角点 + 12 条棱
        const DirectX::XMFLOAT3 he = col.halfExtents;
        const float xs[2] = {-he.x, he.x};
        const float ys[2] = {-he.y, he.y};
        const float zs[2] = {-he.z, he.z};
        DirectX::XMFLOAT3 corners[8];
        int ci = 0;
        for (int ix = 0; ix < 2; ++ix)
            for (int iy = 0; iy < 2; ++iy)
                for (int iz = 0; iz < 2; ++iz) {
                    DirectX::XMFLOAT3 local = {xs[ix], ys[iy], zs[iz]};
                    DirectX::XMFLOAT3 rotated;
                    DirectX::XMStoreFloat3(&rotated,
                                           DirectX::XMVector3TransformCoord(DirectX::XMLoadFloat3(&local), rotM));
                    corners[ci++] = {center.x + rotated.x, center.y + rotated.y, center.z + rotated.z};
                }
        static constexpr int kEdges[12][2] = {{0, 1}, {1, 3}, {3, 2}, {2, 0}, {4, 5}, {5, 7},
                                              {7, 6}, {6, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
        for (const auto &e : kEdges) {
            outLines.push_back(corners[e[0]]);
            outLines.push_back(corners[e[1]]);
        }
    }
}

uint32_t PhysicsWorld::GetBodyCount() const { return static_cast<uint32_t>(m_impl->bodies.size()); }

uint64_t PhysicsWorld::GetStepCount() const { return m_impl->stepCount; }

} // namespace DX12Engine::Physics
