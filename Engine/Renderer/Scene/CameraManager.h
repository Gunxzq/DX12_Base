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

private:
    void CalculateMatrices(Camera &camera);

    Camera m_mainCamera;
    std::unordered_map<std::string, Camera> m_auxiliaryCameras;
    Boot::GameContext *m_gameContext = nullptr;
};

} // namespace Renderer
} // namespace DX12Engine