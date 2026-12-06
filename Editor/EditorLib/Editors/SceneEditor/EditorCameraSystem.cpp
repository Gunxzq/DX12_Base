#include "EditorCameraSystem.h"
#include "ECS/Core/Components.h"
#include "ECS/Core/Components/Name.h"
#include "ECS/Core/Components/Transform.h"
#include "EditorViewportInputActions.h"
#include "Platform/Input/InputManager.h"
#include "Platform/Input/InputSystem.h"
#include "Platform/Windows/Window.h"
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Renderer/World/Scene/CameraManager.h"
#include "Renderer/World/WorldController.h"
#include "Scheduler/FrameDriver.h"
#include "ThirdParty/imgui/imgui.h"

using namespace DX12Engine;
using namespace DX12Engine::ECS;
using namespace DX12Engine::Input; // 引擎输入系统类型（InputSystem / ActionCallbackId）
using namespace EditorUI;
using namespace DirectX;

// ========================================================================
// 初始化/销毁
// ========================================================================

void EditorCameraSystem::Initialize(Boot::GameContext *context) {
    if (m_initialized || !context)
        return;

    m_context = context;
    m_context->Logging->Info("[EditorCameraSystem] Initializing...");

    RegisterInputCallbacks();

    m_initialized = true;
    m_context->Logging->Info("[EditorCameraSystem] Initialized");
}

void EditorCameraSystem::Shutdown() {
    if (!m_initialized)
        return;
    UnregisterInputCallbacks();
    m_initialized = false;
}

// ========================================================================
// 输入回调注册
// ========================================================================

void EditorCameraSystem::RegisterInputCallbacks() {
    m_inputSystem = m_context->InputMgr ? m_context->InputMgr->GetInputSystem() : nullptr;
    if (!m_inputSystem) {
        m_context->Logging->Warn("[EditorCameraSystem] No InputSystem available for callback registration");
        return;
    }

    // Move: WASD 移动相机，WhileHeld 持续触发（requires Mouse_Right 在 input config 中处理）
    m_callbackIds[0] = m_inputSystem->BindCallback(
        ActionId_Move,
        [this](const InputActionState &state) {
            if (!m_viewportHovered)
                return;

            // 仅 RMB 自由视角模式下移动相机（input config 的 modifier 做第一层过滤，这里做第二层保障）
            if (!m_inputSystem->IsActionHeld(ActionId_OrbitCamera))
                return;

            float deltaTime = m_context->MainTimer->GetDeltaTime();
            float x, y;
            state.GetAxis2D(x, y);

            float currentSpeed = m_moveSpeed * deltaTime;
            // Shift 加速（Sprint 已配置 requires Mouse_Right，仅在 RMB 自由视角下生效）
            if (m_inputSystem->IsActionHeld(ActionId_Sprint))
                currentSpeed *= m_sprintMultiplier;

            // W/S: Walk（前后移动，沿 Forward 方向）
            if (y > 0.001f)
                Walk(currentSpeed);
            else if (y < -0.001f)
                Walk(-currentSpeed);

            // A/D: Strafe（左右移动，沿 Right 方向）
            if (x > 0.001f)
                Strafe(currentSpeed);
            else if (x < -0.001f)
                Strafe(-currentSpeed);
        },
        TriggerBehavior::WhileHeld);

    // Look: 鼠标旋转相机（仅在 OrbitCamera 按住时生效）
    m_callbackIds[1] = m_inputSystem->BindCallback(
        ActionId_Look,
        [this](const InputActionState &state) {
            if (!m_viewportHovered)
                return;

            // 只有 OrbitCamera 按住时，Look 才触发旋转
            bool canRotate = m_inputSystem->IsActionHeld(ActionId_OrbitCamera);
            if (!canRotate)
                return;

            float x, y;
            state.GetAxis2D(x, y);

            // 龙书风格：每个像素对应 0.25 度
            float dx = XMConvertToRadians(0.25f * x);
            float dy = XMConvertToRadians(0.25f * y);

            // 预览轨道模式（2026-12-04）：右键拖拽 = 绕目标旋转（不改相机位置本身，重算球面机位）
            if (m_orbitMode) {
                m_orbitYaw -= dx;
                m_orbitPitch = std::clamp(m_orbitPitch + dy, -1.45f, 1.45f);
                ApplyOrbit();
                return;
            }

            Pitch(dy);
            RotateY(dx);
        },
        TriggerBehavior::Axis2D);

    // OrbitCamera: 右键拖拽，标记启用轨道旋转（Look 回调中判断）
    m_callbackIds[2] = m_inputSystem->BindCallback(
        ActionId_OrbitCamera,
        [this](const InputActionState & /*state*/) {
            // OrbitCamera 的 Held 状态由 Look 回调读取
            // 不需要额外操作
        },
        TriggerBehavior::WhileHeld);

    // Zoom: 鼠标滚轮调整移动速度
    m_callbackIds[3] = m_inputSystem->BindCallback(
        ActionId_Zoom,
        [this](const InputActionState &state) {
            if (!m_viewportHovered)
                return;

            float x, y;
            state.GetAxis2D(x, y);
            // 预览轨道模式（2026-12-04）：滚轮 = 拉近/推远（改轨道距离），不改移动速度
            if (m_orbitMode) {
                if (y != 0.0f) {
                    m_orbitDistance = std::clamp(m_orbitDistance * (1.0f - y * 0.1f), 0.5f, 200.0f);
                    m_orbitUserZoomed = true; // 用户缩放优先，后续聚焦不覆盖
                    ApplyOrbit();
                }
                return;
            }
            if (y != 0.0f) {
                m_moveSpeed *= (1.0f + y * 0.1f);
                m_moveSpeed = std::clamp(m_moveSpeed, 1.0f, 5000.0f);
            }
        },
        TriggerBehavior::Axis2D);

    // Pan: 左键拖拽平移相机（仅在 Cursor+View 模式下生效）
    // 注意：Pan 绑定为数字键（Mouse_Left），位移数据从 Look 轴读取
    m_callbackIds[4] = m_inputSystem->BindCallback(
        ActionId_Pan,
        [this](const InputActionState & /*state*/) {
            if (!m_viewportHovered)
                return;

            // 仅 Cursor+View 模式下 Pan 生效
            if (m_getCurrentTool && m_getCurrentTool() != ViewportTool::Cursor)
                return;
            if (m_getCursorMode && m_getCursorMode() != CursorMode::View)
                return;

            // 从 Look 动作读取鼠标位移（Pan 本身是数字键，无轴数据）
            FVector2D lookInput = m_inputSystem->GetActionAxis2D(ActionId_Look);

            // 应用灵敏度缩放（原始鼠标 delta 过大，需要大幅衰减）
            float panSpeed = m_panSpeed * m_context->MainTimer->GetDeltaTime() * 0.1f;
            Strafe(-lookInput.X * panSpeed); // 水平：左右 → X 轴
            Walk(lookInput.Y * panSpeed);    // 垂直：上下 → Z 轴（左手坐标系，保持 XZ 水平面）
        },
        TriggerBehavior::WhileHeld);

    // Select: 左键点击选中实体（仅在 Cursor+Select 模式下生效）
    m_callbackIds[5] = m_inputSystem->BindCallback(
        ActionId_Select,
        [this](const InputActionState &state) {
            if (!m_viewportHovered)
                return;

            // 仅 Cursor+Select 模式下 Select 生效
            if (m_getCurrentTool && m_getCurrentTool() != ViewportTool::Cursor)
                return;
            if (m_getCursorMode && m_getCursorMode() != CursorMode::Select)
                return;

            // 使用可见集做射线检测
            if (!m_context->VisibleRaycaster || !m_context->SceneMgr || !m_getCandidates)
                return;

            const auto *candidates = m_getCandidates();
            // m_context->Logging->Info("[Select] candidates size={}", candidates ? candidates->Size() : 0);
            if (!candidates || candidates->IsEmpty())
                return;

            auto *registry = m_context->SceneMgr->GetRegistry();
            if (!registry)
                return;

            // 屏幕坐标 → 世界射线（使用视口相对坐标而非窗口绝对坐标）
            float vpW = m_viewportMax.x - m_viewportMin.x;
            float vpH = m_viewportMax.y - m_viewportMin.y;
            if (vpW <= 0.0f || vpH <= 0.0f)
                return;

            auto &window = *m_context->Window;
            float mx = static_cast<float>(window.GetMouseX()) - m_viewportMin.x;
            float my = static_cast<float>(window.GetMouseY()) - m_viewportMin.y;

            // 2026-11-01：不再依赖 GameContext 的跨系统缓存，拾取射线即时取主相机的衍生视图
            m_context->VisibleRaycaster->UpdateCameraData(
                m_context->CameraMgr->GetPredictedCamera(m_context->MainTimer->GetDeltaTime()));
            FRay ray = m_context->VisibleRaycaster->ScreenToRay(mx, my, static_cast<uint32_t>(vpW),
                                                                static_cast<uint32_t>(vpH));

            // 在可见集上做射线检测
            auto result = m_context->VisibleRaycaster->RaycastOnSet(ray, *candidates, registry);

            // m_context->Logging->Info("[Select] raycast hits={}", result.hits.size());

            if (result.HasAny()) {
                const auto &hit = result.GetClosest();
                // m_context->Logging->Info("[Select] hit entity={}, dist={}", static_cast<uint64_t>(hit.entity),
                // hit.distance); 获取 persistentId 并回调设置选中
                auto *nameComp = registry->TryGetComponent<NameComponent>(hit.entity);
                if (nameComp && m_selectEntity) {
                    m_selectEntity(nameComp->persistentId);
                }
            }
        },
        TriggerBehavior::OnPressed);

    // FocusSelection: F 键聚焦到选中实体（不依赖视口悬停，Outliner 上下文也可用）
    m_callbackIds[6] = m_inputSystem->BindCallback(
        ActionId_FocusSelection,
        [this](const InputActionState & /*state*/) {
            if (!m_getSelectedEntity)
                return;

            auto selected = m_getSelectedEntity();
            if (selected == INVALID_ENTITY)
                return;

            FocusOnEntity(selected, 10.0f);
        },
        TriggerBehavior::OnPressed);

    // MoveUp: Space 垂直上升（requires Mouse_Right 在 input config 中处理）
    m_callbackIds[7] = m_inputSystem->BindCallback(
        ActionId_MoveUp,
        [this](const InputActionState &) {
            if (!m_viewportHovered)
                return;

            // 仅 RMB 自由视角模式下垂直升降
            if (!m_inputSystem->IsActionHeld(ActionId_OrbitCamera))
                return;

            float deltaTime = m_context->MainTimer->GetDeltaTime();
            float vertSpeed = m_verticalSpeed * deltaTime;
            if (m_inputSystem->IsActionHeld(ActionId_Sprint))
                vertSpeed *= m_sprintMultiplier;
            XMVECTOR pos = XMLoadFloat3(&m_context->CameraMgr->GetMainCamera().Position);
            pos += XMVectorSet(0.0f, vertSpeed, 0.0f, 0.0f);
            XMStoreFloat3(&m_context->CameraMgr->GetMainCamera().Position, pos);
        },
        TriggerBehavior::WhileHeld);

    // MoveDown: LeftCtrl 垂直下降（requires Mouse_Right 在 input config 中处理）
    m_callbackIds[7] = m_inputSystem->BindCallback(
        ActionId_MoveDown,
        [this](const InputActionState &) {
            if (!m_viewportHovered)
                return;

            // 仅 RMB 自由视角模式下垂直升降
            if (!m_inputSystem->IsActionHeld(ActionId_OrbitCamera))
                return;

            float deltaTime = m_context->MainTimer->GetDeltaTime();
            float vertSpeed = m_verticalSpeed * deltaTime;
            if (m_inputSystem->IsActionHeld(ActionId_Sprint))
                vertSpeed *= m_sprintMultiplier;
            XMVECTOR pos = XMLoadFloat3(&m_context->CameraMgr->GetMainCamera().Position);
            pos -= XMVectorSet(0.0f, vertSpeed, 0.0f, 0.0f);
            XMStoreFloat3(&m_context->CameraMgr->GetMainCamera().Position, pos);
        },
        TriggerBehavior::WhileHeld);
}

void EditorCameraSystem::UnregisterInputCallbacks() {
    if (!m_inputSystem)
        return;

    for (auto id : m_callbackIds) {
        if (id != 0)
            m_inputSystem->UnbindCallback(id);
    }
    std::memset(m_callbackIds, 0, sizeof(m_callbackIds));
}

// ========================================================================
// PassConstants 更新（每帧由 Immediate 回调调用）
// ========================================================================

void EditorCameraSystem::UpdatePassConstants() {
    if (!m_context || !m_context->CameraMgr || !m_context->FrameResourceManager)
        return;

    // 更新相机 AspectRatio（视口尺寸变化时）
    if (m_viewportWidth > 0 && m_viewportHeight > 0) {
        auto &camera = m_context->CameraMgr->GetMainCamera();
        camera.AspectRatio = static_cast<float>(m_viewportWidth) / static_cast<float>(m_viewportHeight);
    }

    m_context->CameraMgr->UpdateMainCamera();

    const auto &camera = m_context->CameraMgr->GetMainCamera();
    auto &passConstants = m_context->FrameResourceManager->GetPassConstants();

    XMStoreFloat4x4(&passConstants.View, camera.ViewMatrix);
    XMStoreFloat4x4(&passConstants.Proj, camera.ProjMatrix);
    XMStoreFloat4x4(&passConstants.ViewProj, camera.ViewProjMatrix);
    XMStoreFloat4x4(&passConstants.InvView, camera.InverseView);
    XMStoreFloat4x4(&passConstants.InvProj, camera.InverseProj);
    XMStoreFloat4x4(&passConstants.InvViewProj, camera.InverseViewProj);
    XMStoreFloat4x4(&passConstants.PrevViewProj, camera.PrevViewProjMatrix);

    passConstants.CameraPos = camera.Position;
    passConstants.TotalTime = static_cast<float>(m_context->MainTimer->GetGameTime());
    passConstants.DeltaTime = m_context->MainTimer->GetDeltaTime();
    passConstants.NearPlane = camera.NearPlane;
    passConstants.FarPlane = camera.FarPlane;
    passConstants.AspectRatio = camera.AspectRatio;
    passConstants.FrameCount = m_context->FrameDriver->GetFrameStats().frameNumber;
    // 抖动相位源：TAA 的 Halton 相位与将来的 SSR 随机采样共用该样本索引（幂等，多处赋值无副作用）
    if (m_context->CameraMgr)
        m_context->CameraMgr->SetSampleIndex(passConstants.FrameCount);
}

// ========================================================================
// 聚焦到选中实体
// ========================================================================

void EditorCameraSystem::SetOrbitTarget(const DirectX::XMFLOAT3 &target, float distance) {
    m_orbitTarget = target;
    m_orbitDistance = std::clamp(distance, 0.5f, 500.0f);
    ApplyOrbit();
}

// 轨道相机（龙书风格）：位置 = 目标 − 朝向 × 距离；朝向由 yaw/pitch 决定，始终看向目标
void EditorCameraSystem::ApplyOrbit() {
    if (!m_context || !m_context->CameraMgr)
        return;
    auto &camera = m_context->CameraMgr->GetMainCamera();
    const float cp = cosf(m_orbitPitch);
    DirectX::XMVECTOR dir = DirectX::XMVectorSet(sinf(m_orbitYaw) * cp, sinf(m_orbitPitch), cosf(m_orbitYaw) * cp, 0.0f);
    dir = DirectX::XMVector3Normalize(dir);
    DirectX::XMVECTOR target = DirectX::XMLoadFloat3(&m_orbitTarget);
    DirectX::XMVECTOR pos = target - dir * m_orbitDistance;
    DirectX::XMStoreFloat3(&camera.Position, pos);
    DirectX::XMStoreFloat3(&camera.Forward, dir);
    m_context->CameraMgr->UpdateMainCamera();
}

void EditorCameraSystem::FocusOnEntity(ECS::Entity entity, float defaultDistance) {
    if (!m_context || !m_context->CameraMgr || !m_sceneEditor)
        return;

    auto &camera = m_context->CameraMgr->GetMainCamera();
    auto handle = static_cast<uint64_t>(entity);

    auto *tc = m_sceneEditor->GetComponent<ECS::TransformComponent>(handle);
    if (!tc) {
        if (m_context->Logging)
            m_context->Logging->Warn("[CameraSystem] FocusOnEntity: 找不到实体 {} 的 Transform（聚焦跳过，相机未对准）",
                                     handle);
        return;
    }

    XMVECTOR targetPos = XMLoadFloat3(&tc->position);
    XMVECTOR forward = XMLoadFloat3(&camera.Forward);

    // 自适应聚焦距离：根据实体包围盒大小计算，使实体在视口中居中且有适当边距
    float distance = defaultDistance;
    float focusRadius = 0.0f; // 诊断用：世界空间包围球半径（0 = 未取到包围盒）
    auto *meshComp = m_sceneEditor->GetComponent<ECS::MeshComponent>(handle);
    if (meshComp) {
        // 计算世界空间包围球半径（考虑 transform scale 最大轴）
        float maxScale = std::max({tc->scale.x, tc->scale.y, tc->scale.z});
        float radius = 0.0f;
        const auto &bounds = meshComp->localBounds;
        std::visit(
            [&](const auto &b) {
                using T = std::decay_t<decltype(b)>;
                if constexpr (std::is_same_v<T, Math::BoundingSphere>) {
                    radius = b.radius;
                } else if constexpr (std::is_same_v<T, Math::BoundingAABB>) {
                    radius = b.GetRadius();
                } else if constexpr (std::is_same_v<T, Math::BoundingOBB>) {
                    auto sphere = b.ToSphere();
                    radius = sphere.radius;
                } else if constexpr (std::is_same_v<T, Math::BoundingCapsule>) {
                    auto sphere = b.ToSphere();
                    radius = sphere.radius;
                }
            },
            bounds);

        if (radius > 0.0f) {
            float worldRadius = radius * maxScale;
            focusRadius = worldRadius;
            // 取景（2026-12-04 用户反馈：原来太远）→ 直接用包围球半径的固定倍数，收紧上限
            distance = std::clamp(worldRadius * 2.2f, 0.8f, 50.0f);
        }
    }

    XMVECTOR newPos = targetPos - forward * distance;

    // 轨道相机（预览）：记住目标/距离，位置由 yaw/pitch 重算；场景模式沿用原机位
    m_orbitTarget = {targetPos.m128_f32[0], targetPos.m128_f32[1], targetPos.m128_f32[2]};
    // 用户已经滚轮缩放过 → 保留其距离，不再被每次聚焦重置（右旋转/缩放结果不被覆盖）
    if (!m_orbitUserZoomed)
        m_orbitDistance = std::clamp(distance, 0.5f, 50.0f);
    if (m_orbitMode) {
        ApplyOrbit();
    } else {
        XMStoreFloat3(&camera.Position, newPos);
        m_context->CameraMgr->UpdateMainCamera();
    }

    if (m_context->Logging)
        m_context->Logging->Info("[CameraSystem] FocusOnEntity: handle={} target=({:.2f},{:.2f},{:.2f}) "
                                 "pos=({:.2f},{:.2f},{:.2f}) dist={:.2f} radius={:.2f}",
                                 handle, targetPos.m128_f32[0], targetPos.m128_f32[1], targetPos.m128_f32[2],
                                 camera.Position.x, camera.Position.y, camera.Position.z, distance, focusRadius);
}

// ========================================================================
// 龙书风格相机操作
// ========================================================================

void EditorCameraSystem::Pitch(float angle) {
    auto &camera = m_context->CameraMgr->GetMainCamera();

    XMMATRIX R = XMMatrixRotationAxis(XMLoadFloat3(&camera.Right), angle);

    XMStoreFloat3(&camera.Up, XMVector3TransformNormal(XMLoadFloat3(&camera.Up), R));
    XMStoreFloat3(&camera.Forward, XMVector3TransformNormal(XMLoadFloat3(&camera.Forward), R));
}

void EditorCameraSystem::RotateY(float angle) {
    auto &camera = m_context->CameraMgr->GetMainCamera();

    XMMATRIX R = XMMatrixRotationY(angle);

    XMStoreFloat3(&camera.Right, XMVector3TransformNormal(XMLoadFloat3(&camera.Right), R));
    XMStoreFloat3(&camera.Up, XMVector3TransformNormal(XMLoadFloat3(&camera.Up), R));
    XMStoreFloat3(&camera.Forward, XMVector3TransformNormal(XMLoadFloat3(&camera.Forward), R));
}

void EditorCameraSystem::Strafe(float d) {
    if (m_orbitMode)
        return; // 预览轨道相机：位置由 (yaw,pitch,distance) 决定，禁止平移改写机位
    auto &camera = m_context->CameraMgr->GetMainCamera();

    XMVECTOR s = XMVectorReplicate(d);
    XMVECTOR r = XMLoadFloat3(&camera.Right);
    XMVECTOR p = XMLoadFloat3(&camera.Position);
    XMStoreFloat3(&camera.Position, XMVectorMultiplyAdd(s, r, p));
}

void EditorCameraSystem::Walk(float d) {
    if (m_orbitMode)
        return; // 预览轨道相机：位置由 (yaw,pitch,distance) 决定，禁止前后移动改写机位
    auto &camera = m_context->CameraMgr->GetMainCamera();

    XMVECTOR s = XMVectorReplicate(d);
    XMVECTOR l = XMLoadFloat3(&camera.Forward);
    XMVECTOR p = XMLoadFloat3(&camera.Position);
    XMStoreFloat3(&camera.Position, XMVectorMultiplyAdd(s, l, p));
}