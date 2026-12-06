#include "CameraManager.h"
#include "Boot/GameContext.h"
#include "Renderer/RHI/DepthConvention.h" // Reversed-Z 投影封装（禁止再直接调 XMMatrix*LH）
#include <DirectXMath.h>
#include <stdexcept>

using namespace DirectX;
using namespace DX12Engine::World;
using namespace DX12Engine::Renderer; // 迁移后仍需 Depth 等 Renderer 侧名字

namespace DX12Engine {
namespace World {

namespace {
/// Halton 低差异序列（TAA 亚像素抖动：index 从 1 开始，base 取 2/3）
inline float HaltonSeq(uint32_t index, uint32_t base) {
    float f = 1.0f;
    float r = 0.0f;
    uint32_t i = index;
    while (i > 0) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
        i /= base;
    }
    return r;
}
} // namespace

// ========================================================================
// 单例实现
// ========================================================================

CameraManager &CameraManager::GetInstance() {
    static CameraManager instance;
    return instance;
}

// ========================================================================
// 初始化与关闭
// ========================================================================

void CameraManager::Initialize(uint32_t initialWidth, uint32_t initialHeight) {
    if (initialHeight == 0) {
        initialHeight = 1; // 避免除以零
    }

    // 初始化主相机默认参数
    m_viewportWidth = initialWidth > 0 ? initialWidth : 1u;
    m_viewportHeight = initialHeight;
    m_mainCamera.Type = ProjectionType::Perspective;
    m_mainCamera.FOV = XMConvertToRadians(60.0f);
    m_mainCamera.AspectRatio = static_cast<float>(initialWidth) / static_cast<float>(initialHeight);
    m_mainCamera.NearPlane = 0.5f;
    m_mainCamera.FarPlane = 2500.0f;     // 渲染远平面上限（实际画图边界；Camera.h 默认同步——场景可调小）
    m_mainCamera.CullFarPlane = 4500.0f; // 剔除远平面上限（计算可见列表边界，> 渲染——边界安全防 pop-in）
    m_mainCamera.Position = XMFLOAT3(0.0f, 0.0f, 0.0f);

    // 初始计算一次矩阵
    CalculateMatrices(m_mainCamera);                               // 计算当前帧矩阵
    m_mainCamera.PrevViewProjMatrix = m_mainCamera.ViewProjMatrix; // 第一帧时与当前帧相同
}

void CameraManager::Shutdown() { m_auxiliaryCameras.clear(); }

// 预测相机（主相机的衍生视图，纯函数不缓存）
Camera CameraManager::GetPredictedCamera(float dt, float predictionFactor) const {
    Camera predicted = m_mainCamera; // 浅拷贝
    // 预测逻辑：应用速度插值
    float dtK = dt * predictionFactor;
    predicted.Position.x += m_mainCamera.Velocity.x * dtK;
    predicted.Position.y += m_mainCamera.Velocity.y * dtK;
    predicted.Position.z += m_mainCamera.Velocity.z * dtK;
    predicted.FOV = m_mainCamera.FOV * 1.05f;

    return predicted;
}

// ========================================================================
// 主相机管理
// ========================================================================

Camera &CameraManager::GetMainCamera() { return m_mainCamera; }

const Camera &CameraManager::GetMainCamera() const { return m_mainCamera; }

void CameraManager::UpdateMainCamera() {
    // 保存上一帧的 ViewProj 矩阵
    m_mainCamera.PrevViewProjMatrix = m_mainCamera.ViewProjMatrix;

    // 计算相机速度（用于下一帧的预测剔除）
    // Velocity = (Position - PrevPosition) / deltaTime
    float deltaTime = 1.0f / 60.0f; // 默认 60fps 兜底
    // 通过 GameContext 直接获取实际 deltaTime
    if (m_gameContext && m_gameContext->MainTimer) {
        deltaTime = m_gameContext->MainTimer->GetDeltaTime();
        if (deltaTime <= 0.0f)
            deltaTime = 1.0f / 60.0f;
    }

    XMVECTOR posVec = XMLoadFloat3(&m_mainCamera.Position);
    XMVECTOR prevPosVec = XMLoadFloat3(&m_mainCamera.PrevPosition);
    XMVECTOR velVec = (posVec - prevPosVec) / deltaTime;
    XMStoreFloat3(&m_mainCamera.Velocity, velVec);

    // 保存当前位置为上一帧位置
    m_mainCamera.PrevPosition = m_mainCamera.Position;

    CalculateMatrices(m_mainCamera);
}

// ========================================================================
// 辅助相机管理
// ========================================================================

bool CameraManager::CreateAuxiliaryCamera(const std::string &name, const Camera &templateData) {
    if (m_auxiliaryCameras.find(name) != m_auxiliaryCameras.end()) {
        return false; // 已存在
    }

    Camera cam = templateData;
    CalculateMatrices(cam); // 预计算初始矩阵
    m_auxiliaryCameras[name] = cam;
    return true;
}

bool CameraManager::DestroyAuxiliaryCamera(const std::string &name) {
    auto it = m_auxiliaryCameras.find(name);
    if (it == m_auxiliaryCameras.end()) {
        return false;
    }
    m_auxiliaryCameras.erase(it);
    return true;
}

Camera *CameraManager::GetAuxiliaryCamera(const std::string &name) {
    auto it = m_auxiliaryCameras.find(name);
    if (it == m_auxiliaryCameras.end()) {
        return nullptr;
    }
    return &it->second;
}

const Camera *CameraManager::GetAuxiliaryCamera(const std::string &name) const {
    auto it = m_auxiliaryCameras.find(name);
    if (it == m_auxiliaryCameras.end()) {
        return nullptr;
    }
    return &it->second;
}

// ========================================================================
// 全局状态同步
// ========================================================================

void CameraManager::OnResize(uint32_t width, uint32_t height) {
    if (height == 0)
        return;

    float aspectRatio = static_cast<float>(width) / static_cast<float>(height);
    m_viewportWidth = width > 0 ? width : 1u;
    m_viewportHeight = height;

    // 更新主相机
    m_mainCamera.AspectRatio = aspectRatio;
    CalculateMatrices(m_mainCamera);

    // 更新所有辅助相机
    for (auto &[name, cam] : m_auxiliaryCameras) {
        cam.AspectRatio = aspectRatio;
        CalculateMatrices(cam);
    }
}

// ========================================================================
// 内部方法：纯数学计算
// ========================================================================

void CameraManager::UpdateBasisFromRotation() {
    Camera &camera = m_mainCamera;
    float pitch = camera.Rotation.x;
    float yaw = camera.Rotation.y;

    // 从 Pitch/Yaw 计算 Forward 向量
    float sp = sinf(pitch), cp = cosf(pitch);
    float sy = sinf(yaw), cy = cosf(yaw);

    camera.Forward = XMFLOAT3(cp * sy, sp, cp * cy);
    camera.Right = XMFLOAT3(cy, 0.0f, -sy);

    // Up = cross(Right, Forward)
    XMVECTOR R = XMLoadFloat3(&camera.Right);
    XMVECTOR L = XMLoadFloat3(&camera.Forward);
    XMStoreFloat3(&camera.Up, XMVector3Normalize(XMVector3Cross(R, L)));
}

void CameraManager::CalculateMatrices(Camera &camera) {
    // 使用龙书风格：基于基向量 (Right, Up, Forward) 手动构建 View 矩阵
    // 基向量由输入层维护（Pitch/RotateY/Strafe/Walk），此处正交化并构建矩阵。
    XMVECTOR R = XMLoadFloat3(&camera.Right);
    XMVECTOR U = XMLoadFloat3(&camera.Up);
    XMVECTOR L = XMLoadFloat3(&camera.Forward);
    XMVECTOR P = XMLoadFloat3(&camera.Position);

    // 保持坐标轴正交且单位化（龙书 UpdateViewMatrix 逻辑）
    L = XMVector3Normalize(L);
    U = XMVector3Normalize(XMVector3Cross(L, R));
    R = XMVector3Cross(U, L);

    // 写回基向量
    XMStoreFloat3(&camera.Right, R);
    XMStoreFloat3(&camera.Up, U);
    XMStoreFloat3(&camera.Forward, L);

    // 计算平移分量
    float x = -XMVectorGetX(XMVector3Dot(P, R));
    float y = -XMVectorGetX(XMVector3Dot(P, U));
    float z = -XMVectorGetX(XMVector3Dot(P, L));

    // 手动填充 View 矩阵（与龙书完全一致）
    camera.ViewMatrix.r[0] = XMVectorSet(camera.Right.x, camera.Up.x, camera.Forward.x, 0.0f);
    camera.ViewMatrix.r[1] = XMVectorSet(camera.Right.y, camera.Up.y, camera.Forward.y, 0.0f);
    camera.ViewMatrix.r[2] = XMVectorSet(camera.Right.z, camera.Up.z, camera.Forward.z, 0.0f);
    camera.ViewMatrix.r[3] = XMVectorSet(x, y, z, 1.0f);

    // 计算投影矩阵（Reversed-Z：统一走 DepthConvention，禁止直接调 XMMatrix*LH）
    if (camera.Type == ProjectionType::Perspective) {
        camera.ProjMatrix = Depth::PerspectiveFovLH(camera.FOV, camera.AspectRatio, camera.NearPlane, camera.FarPlane);
    } else {
        float orthoWidth = camera.OrthoSize * camera.AspectRatio;
        camera.ProjMatrix = Depth::OrthographicLH(orthoWidth, camera.OrthoSize, camera.NearPlane, camera.FarPlane);
    }

    // ── TAA 抖动（2026-12-02）──
    // 保留未抖动投影（重投影/TAA 用），再对渲染用的投影做 Halton(2,3) 亚像素平移。
    // 相位来自**全局样本索引**（FrameCount），不随矩阵重算推进：
    //   · 同一帧多次 CalculateMatrices（resize/输入更新）得到同一抖动；
    //   · 将来的随机采样 SSR 用同一个 gFrameCount 取相位 → 两者时域对齐。
    camera.ProjectionUnjittered = camera.ProjMatrix;

    const uint32_t phase = m_sampleIndex & 7u;            // 0..7
    const uint32_t prevPhase = (m_sampleIndex + 7u) & 7u; // 上一帧相位（index-1）
    const float invW = 2.0f / static_cast<float>(m_viewportWidth > 1 ? m_viewportWidth : 1);
    const float invH = 2.0f / static_cast<float>(m_viewportHeight > 1 ? m_viewportHeight : 1);
    // Halton 值在 [0,1) → 减 0.5 得到 ±0.5 像素偏移，再换算到 NDC
    const float px = HaltonSeq(phase + 1u, 2u) - 0.5f;
    const float py = HaltonSeq(phase + 1u, 3u) - 0.5f;
    const float ndcX = px * invW;
    const float ndcY = py * invH;
    camera.JitterX = ndcX;
    camera.JitterY = ndcY;
    camera.PrevJitterX = (HaltonSeq(prevPhase + 1u, 2u) - 0.5f) * invW;
    camera.PrevJitterY = (HaltonSeq(prevPhase + 1u, 3u) - 0.5f) * invH;
    const float projX = XMVectorGetX(camera.ProjMatrix.r[2]) + ndcX;
    const float projY = XMVectorGetY(camera.ProjMatrix.r[2]) + ndcY;
    camera.ProjMatrix.r[2] = XMVectorSetX(camera.ProjMatrix.r[2], projX);
    camera.ProjMatrix.r[2] = XMVectorSetY(camera.ProjMatrix.r[2], projY);

    // 计算 ViewProj 和逆矩阵（逆矩阵用**抖动后**的，保证与写入深度/GBuffer 的投影一致）
    const XMMATRIX prevUnjitteredViewProj = camera.ViewProjUnjittered;
    camera.ViewProjMatrix = camera.ViewMatrix * camera.ProjMatrix;
    camera.ViewProjUnjittered = camera.ViewMatrix * camera.ProjectionUnjittered;
    camera.PrevViewProjUnjittered = prevUnjitteredViewProj; // 上一帧未抖动（TAA 重投影用）
    camera.InverseView = XMMatrixInverse(nullptr, camera.ViewMatrix);
    camera.InverseProj = XMMatrixInverse(nullptr, camera.ProjMatrix);
    camera.InverseViewProj = XMMatrixInverse(nullptr, camera.ViewProjMatrix);
}

} // namespace World
} // namespace DX12Engine