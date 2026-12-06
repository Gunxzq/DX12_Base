#pragma once

// 环境类纯数据（FogDesc / RainDesc / ... / HdrDesc / AutoExposureDesc / BloomDesc）——无 json 依赖
#include "Asset/Definitions/EnvironmentDescs.h"
#include <cmath> // std::exp2（有效曝光）
#include <cstdint>
#include <string>

namespace DX12Engine::World {

// ============================================================================
// tonemap 算子：数据侧是**字符串**（可读、可写进场景文件），渲染侧是 **uint32 常量**
//   · 转换只此一处，禁止调用点各自 if-else；
//   · 与 `Tonemap.hlsl` 的算子编号一一对应（0=ACES 1=Reinhard 2=Clamp）。
// ============================================================================
inline uint32_t TonemapOpFromString(const std::string &name) {
    if (name == "Reinhard")
        return 1;
    if (name == "Clamp")
        return 2;
    return 0; // ACES
}

inline std::string TonemapStringFromOp(uint32_t op) {
    if (op == 1)
        return "Reinhard";
    if (op == 2)
        return "Clamp";
    return "ACES";
}

// ============================================================================
// HdrManager — HDR / 色调映射参数唯一来源（2026-12-05）
//
// 定位：HDR 是**场景文件的效果**（`sceneEnvironment.hdr`），不是设备状态 →
//   **不挂在 `D3D12DeviceContext` 上**（那里曾有一份 22 个 `mHdr*` 散装字段的副本，
//   与场景数据互为镜像，改一处漏一处，2026-12-05 收敛删除）。
//
// 职责（刻意很小）：
//   · 持有 `Resource::HdrDesc`（数据主权）；
//   · 提供派生量 `GetEffectiveExposure()`（= exposure × 2^ev，Tonemap 消费）；
//   · 提供 tonemap 算子字符串 ↔ 常量的转换入口。
//   **不做**：GPU 资源、CB 上传、逐帧 tick、自动曝光/泛光（那两者是独立效果，
//   各有自己的管理器和着色器，见 `AutoExposureManager` / `BloomManager`）。
//
// 单向数据流（对齐 FogManager / WeatherManager）：
//   `WorldController::SetEnvironment` / `ApplyEnvironment` 灌入 ← 数据；切走/导出前
//   `CaptureSceneEnvironmentFromServices` 收回 ← 本管理器。
//
// 实现为 header-only：无状态机、无 GPU 资源、无构建产物，不值得单独 TUs。
// ============================================================================
class HdrManager {
public:
    static HdrManager &GetInstance() {
        static HdrManager instance;
        return instance;
    }

    HdrManager(const HdrManager &) = delete;
    HdrManager &operator=(const HdrManager &) = delete;

    /// 覆盖模式：`exposure < 0` = 未提供（哨兵）→ 保持现值不动
    void SetParams(const Resource::HdrDesc &params) {
        if (params.exposure < 0.0f)
            return;
        m_params = params;
    }
    const Resource::HdrDesc &GetParams() const { return m_params; }
    Resource::HdrDesc &GetMutableParams() { return m_params; }

    /// 有效曝光：`exposure × 2^ev`（Tonemap pass 直接用这个值，不再自己算）
    float GetEffectiveExposure() const { return m_params.exposure * std::exp2(m_params.ev); }

    /// tonemap 算子（渲染侧常量形式）；写入即同步 `m_params.tonemap`
    uint32_t GetTonemapOperator() const { return TonemapOpFromString(m_params.tonemap); }
    void SetTonemapOperator(uint32_t op) { m_params.tonemap = TonemapStringFromOp(op); }

private:
    HdrManager() = default;
    ~HdrManager() = default;

    Resource::HdrDesc m_params;
};

} // namespace DX12Engine::World
