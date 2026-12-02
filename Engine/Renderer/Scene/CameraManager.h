#pragma once

#include "Camera.h"
#include <DirectXMath.h>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace DX12Engine {
namespace Boot {
class GameContext;
}
namespace Renderer {

class D3D12DeviceContext;

class CameraManager {

public:
    static CameraManager &GetInstance();

    CameraManager() = default;
    ~CameraManager() = default;

    CameraManager(const CameraManager &) = delete;
    CameraManager &operator=(const CameraManager &) = delete;

    void Initialize(uint32_t initialWidth, uint32_t initialHeight);
    void Shutdown();

    /// 设置 GameContext 引用（用于直接访问 MainTimer 等）
    void SetGameContext(Boot::GameContext *ctx) { m_gameContext = ctx; }

    // ========================================================================
    // 预测相机
    // ========================================================================

    /// 剔除延迟补偿的默认预测系数（外推距离 = Velocity × dt × 此系数）
    /// 2026-11-01 收敛：此前分散在 CameraManager(1.3) / EditorEngineSystems(2.0) / 构建器(未定义)
    static constexpr float kDefaultPredictionFactor = 2.0f;

    /// 主相机的【衍生视图】：按速度外推 + FOV 轻微外扩。
    /// 仅供剔除/粗筛等保守化用途——渲染必须用主相机原样，否则画面会“拖拽”。
    /// 纯函数、不缓存：任何消费方都能即时取到准确值，不存在跨系统共享可变状态的时序问题。
    Camera GetPredictedCamera(float dt, float predictionFactor = kDefaultPredictionFactor) const;

    // =========================================================================
    // 主相机管理 (Main Camera)
    // =========================================================================

    Camera &GetMainCamera();
    const Camera &GetMainCamera() const;
    void UpdateMainCamera();

    /// 从 Rotation (Pitch, Yaw) 更新 Right/Up/Forward 基向量
    void UpdateBasisFromRotation();

    // =========================================================================
    // 辅助相机管理 (Auxiliary Cameras)
    // =========================================================================
    bool CreateAuxiliaryCamera(const std::string &name, const Camera &templateData);
    bool DestroyAuxiliaryCamera(const std::string &name);
    Camera *GetAuxiliaryCamera(const std::string &name);
    const Camera *GetAuxiliaryCamera(const std::string &name) const;

    // =========================================================================
    // 全局状态同步
    // =========================================================================
    void OnResize(uint32_t width, uint32_t height);

    /// 抖动 NDC 换算用的**渲染分辨率**（像素→NDC）。必须跟随 viewport 而不是窗口，
    /// 否则 ImGui 面板尺寸 ≠ 窗口尺寸时抖动幅度错误（TAA 采样偏移与画面不符）。
    /// 注意：这里**不重算矩阵**（不推进 Halton 相位），只更新换算基准。
    void SetJitterViewportSize(uint32_t width, uint32_t height) {
        m_viewportWidth = width > 0 ? width : 1u;
        m_viewportHeight = height > 0 ? height : 1u;
    }

    /// 统一抖动相位源（2026-12-02）：TAA 的 Halton 相位与（将来的）随机采样型 SSR 共用这个**样本索引**，
    /// 保证两者时域序列对齐。由 Editor 每帧用 `FrameCount` 喂入——**不由矩阵重算推进**
    /// （否则同一帧多次 CalculateMatrices 会把相位推快，与 SSR 的 gFrameCount 错位）。
    void SetSampleIndex(uint32_t index) { m_sampleIndex = index; }
    uint32_t GetSampleIndex() const { return m_sampleIndex; }

private:
    void CalculateMatrices(Camera &camera);

    Camera m_mainCamera;
    std::unordered_map<std::string, Camera> m_auxiliaryCameras;
    Boot::GameContext *m_gameContext = nullptr;
    // TAA 抖动所需：视口尺寸（像素→NDC 换算）与统一样本相位
    uint32_t m_viewportWidth = 1280;
    uint32_t m_viewportHeight = 720;
    uint32_t m_sampleIndex = 0; // = FrameCount（抖动相位源，TAA 与 SSR 共享）
};

} // namespace Renderer
} // namespace DX12Engine