#pragma once

#include "Common/Common.h"

#include <nlohmann/json.hpp>

namespace DX12Engine {
namespace Boot {

// ========================================================================
// 辅助转换函数
// ========================================================================

inline DXGI_FORMAT StringToDxgiFormat(const std::string &formatStr) {
    if (formatStr == "R8G8B8A8_UNORM")
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (formatStr == "R16G16B16A16_FLOAT")
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (formatStr == "D24_UNORM_S8_UINT")
        return DXGI_FORMAT_D24_UNORM_S8_UINT;
    if (formatStr == "D32_FLOAT")
        return DXGI_FORMAT_D32_FLOAT;
    if (formatStr == "D32_FLOAT_S8X24_UINT")
        return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    if (formatStr == "R10G10B10A2_UNORM")
        return DXGI_FORMAT_R10G10B10A2_UNORM;

    ErrorReporter::Fatal("Unknown DXGI Format string: %s, defaulting to UNKNOWN", formatStr.c_str());
    return DXGI_FORMAT_UNKNOWN;
}

inline D3D_FEATURE_LEVEL FloatToFeatureLevel(float level) {
    if (level >= 12.2f)
        return D3D_FEATURE_LEVEL_12_2;
    if (level >= 12.1f)
        return D3D_FEATURE_LEVEL_12_1;
    if (level >= 12.0f)
        return D3D_FEATURE_LEVEL_12_0;
    if (level >= 11.1f)
        return D3D_FEATURE_LEVEL_11_1;
    return D3D_FEATURE_LEVEL_11_0;
}

// ========================================================================
// 设备配置结构体
// ========================================================================

struct DeviceConfig {
    float minFeatureLevel = 11.0f;
    bool enableDebugLayer = true;
    bool enableGPUBasedValidation = false; // 控制 GBV 调试层，会显著影响性能
    bool warpFallback = true;

    D3D_FEATURE_LEVEL FeatureLevelEnum = D3D_FEATURE_LEVEL_11_0;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(DeviceConfig, minFeatureLevel, enableDebugLayer, enableGPUBasedValidation,
                                   warpFallback)

    void PostLoad() { FeatureLevelEnum = FloatToFeatureLevel(minFeatureLevel); }
};

// ========================================================================
// 交换链配置结构体
// ========================================================================

struct SwapChainConfig {
    uint32_t bufferCount = 2;
    uint32_t refreshRateNumerator = 60;
    uint32_t refreshRateDenominator = 1;
    std::string swapEffect = "FLIP_DISCARD";
    std::vector<std::string> flags;
    bool windowed = true;
    bool enableVsync = true; // 2026-08-10：Present(syncInterval)——false 时 Present(0,0) 打破 Vsync 60 锁（帧率上限）

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(SwapChainConfig, bufferCount, refreshRateNumerator, refreshRateDenominator,
                                   swapEffect, flags, windowed, enableVsync)
};

// ========================================================================
// MSAA 配置结构体
// ========================================================================

struct MSAAConfig {
    bool enabled = false;
    uint32_t sampleCount = 4;
    bool qualityLevelAutoDetect = true;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(MSAAConfig, enabled, sampleCount, qualityLevelAutoDetect)
};

// ========================================================================
// 格式配置结构体
// ========================================================================

struct FormatConfig {
    std::string backBufferFormat = "R8G8B8A8_UNORM";
    std::string depthStencilFormat = "D24_UNORM_S8_UINT";

    // 运行时使用的转换值
    DXGI_FORMAT BackBufferFormatEnum = DXGI_FORMAT_R8G8B8A8_UNORM;
    DXGI_FORMAT DepthStencilFormatEnum = DXGI_FORMAT_D24_UNORM_S8_UINT;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(FormatConfig, backBufferFormat, depthStencilFormat)

    void PostLoad() {
        BackBufferFormatEnum = StringToDxgiFormat(backBufferFormat);
        DepthStencilFormatEnum = StringToDxgiFormat(depthStencilFormat);
    }
};

// ========================================================================
// 视口配置结构体
// ========================================================================

struct ViewportConfig {
    float minDepth = 0.0f;
    float maxDepth = 1.0f;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(ViewportConfig, minDepth, maxDepth)
};

// ========================================================================
// HDR 配置结构体（2026-12-02）
// 用 R16G16B16A16_FLOAT，由 Tonemap pass 转 LDR 后显示
// 曝光（exposure）与色调映射算子（tonemap）供 Tonemap pass 消费；关闭时两者被忽略。
// ========================================================================

struct HdrConfig {

    float exposure = 1.0f;        // 曝光系数（1.0 = 不额外增益）
    std::string tonemap = "ACES"; // 色调映射算子：ACES（拟合版）/ Reinhard / Clamp
    float saturation = 1.0f;      // 饱和度补偿（ACES 会压饱和；1.0 = 不变）
    float contrast = 1.0f;        // 显示空间对比度（1.0 = 不变）
    bool srgbEncode = true;       // tonemap 后做 LinearToSRGB（LDR 靶为 UNORM 时必须开）
    bool debugOverRange = false;  // 过曝可视化：曝光后 >1 标红、>4 标黄（排查 HDR 动态范围，默认关）
    float ev = 0.0f;              // EV 补偿：有效曝光 = exposure × 2^ev（+1 = 亮一档，对齐大引擎 EV 语义）

    // ── 自动曝光（2026-12-02）：叠乘在手动 exposure 之上，做"眼睛适应" ──
    //   exposure *= clamp(key / 平均亮度, minScale, maxScale)
    bool autoExposure = false;      // 关闭 = 纯手动（历史行为）
    float autoKey = 0.18f;          // 目标中灰亮度（越小整体越亮）
    float autoMinScale = 0.5f;      // 自动倍率下限（防过曝）
    float autoMaxScale = 2.0f;      // 自动倍率上限（防过暗）
    float autoSpeedBrighten = 1.0f; // 场景变暗→提亮（暗适应，慢）
    float autoSpeedDarken = 3.0f;   // 场景变亮→压暗（亮适应，快）
    float autoDeadbandEV = 0.10f;   // 死区：|ΔEV| 小于它就不动（抑制每帧微调）
    float autoMaxStepEV = 0.20f;    // 每帧最大变化（EV），防跳变

    // ── Bloom（2026-12-02）：HDR 高光的泛光，叠在 tonemap 之前 ──
    bool bloom = false;                // 关闭 = 不生成链、Tonemap 不采样 t2
    float bloomThreshold = 1.0f;       // 亮度阈值（HDR 单位；天空 2~5 时 1.0 合适）
    float bloomSoftKnee = 0.5f;        // 软膝宽度（避免阈值硬边）
    float bloomIntensity = 0.35f;      // 合成权重
    float bloomUpsampleWeight = 0.85f; // 逐级累加权重（光晕强度）

    // 运行时算子枚举（由 tonemap 字符串推导）：0 = ACES 拟合；1 = Reinhard；2 = 仅 clamp（调试对照）
    int TonemapOperatorEnum = 0;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(HdrConfig, exposure, tonemap, saturation, contrast, srgbEncode, debugOverRange, ev,
                                   autoExposure, autoKey, autoMinScale, autoMaxScale, autoSpeedBrighten,
                                   autoSpeedDarken, autoDeadbandEV, autoMaxStepEV, bloom, bloomThreshold, bloomSoftKnee,
                                   bloomIntensity, bloomUpsampleWeight)

    void PostLoad() {
        if (tonemap == "Reinhard" || tonemap == "reinhard")
            TonemapOperatorEnum = 1;
        else if (tonemap == "Clamp" || tonemap == "clamp" || tonemap == "None" || tonemap == "none")
            TonemapOperatorEnum = 2;
        else
            TonemapOperatorEnum = 0; // ACES（默认）
    }
};

// ========================================================================
// TAA 配置（2026-12-02）：关闭时投影不抖动、系统不注册
// ========================================================================

struct TaaConfig {
    float blendWeight = 0.10f;     // 当前帧权重（越小累积越强，0.05~0.25）
    float sharpen = 0.30f;         // 细节恢复强度（0 = 关闭；0.2~0.5 常用，抵消累积发糊）
    float varianceGamma = 1.0f;    // YCoCg 方差裁剪系数（0 = 纯 min/max 框；1.0 常用）
    float normalThreshold = 0.90f; // 法线点积阈值（P2）：< 该值视为失配、丢弃历史（0.85~0.95）

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(TaaConfig, blendWeight, sharpen, varianceGamma, normalThreshold)
};

// ========================================================================
// 顶层渲染器配置结构体
// ========================================================================

/**
 * @brief 完整渲染器配置
 * 对应 JSON 中的 "renderer" 对象
 */
struct RendererConfig {
    DeviceConfig device;
    SwapChainConfig swapChain;
    MSAAConfig msaa;
    FormatConfig formats;
    ViewportConfig viewport;
    HdrConfig hdr;
    TaaConfig taa;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(RendererConfig, device, swapChain, msaa, formats, viewport, hdr, taa)

    void PostLoad() {
        device.PostLoad();
        formats.PostLoad();
        hdr.PostLoad();
    }
};

} // namespace Boot
} // namespace DX12Engine