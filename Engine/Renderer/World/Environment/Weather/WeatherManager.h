#pragma once
#include "Asset/Definitions/EnvironmentDescs.h"
#include "Asset/Definitions/SerializationTypes.h" // Resource::WeatherDesc（整体覆盖入口的参数类型）

namespace DX12Engine::World {

class WeatherManager {
public:
    static WeatherManager &GetInstance();

    /// 整块覆盖（推荐入口）：`wetness < 0` = 未提供（哨兵）→ 保持现值不动
    void SetParams(const Resource::WeatherDesc &params) {
        if (params.wetness < 0.0f)
            return;
        SetRainParams(params.rain);
        SetWetness(params.wetness);
        GetMutableLightningParams() = params.lightning;
        SetLensParams(params.lens);
        SetPuddleThreshold(params.puddleThreshold);
    }

    /// 雨参数（数据主权 = `Resource::RainDesc`，即 `sceneEnvironment.weather.rain`；
    ///   本管理器直接持有，不再镜像一份 `RainParams`）
    void SetRainParams(const Resource::RainDesc &params) { m_rain = params; }
    const Resource::RainDesc &GetRainParams() const { return m_rain; }
    Resource::RainDesc &GetMutableRainParams() { return m_rain; }

    /// 地表湿润度 0..1（2026-12-03）：与雨独立（雨停后路面仍湿）。
    ///   消费方：`FogManager::SetSurfaceWetness` → 雾常量 `CameraPos.w` → `lighting.hlsl` 里按
    ///   世界法线朝上的表面降 roughness / 压暗 albedo（屏幕空间"湿地面"效果，零额外 pass）。
    void SetWetness(float wetness) { m_wetness = wetness < 0.0f ? 0.0f : (wetness > 1.0f ? 1.0f : wetness); }
    float GetWetness() const { return m_wetness; }

    // ── 闪电（2026-12-03）：纯 CPU 状态机，驱方向光强度倍率（LightManager 重建灯光常量时生效）──
    /// 闪电参数（数据主权 = `Resource::LightningDesc`；本管理器只持有 + 跑状态机）
    const Resource::LightningDesc &GetLightningParams() const { return m_lightning; }
    Resource::LightningDesc &GetMutableLightningParams() { return m_lightning; }

    /// 镜头雨效（2026-12-03 P2-1）：镜头水滴 + 湿镜头暗角。
    ///   **数据主权 = `Resource::LensDesc`**（与 rain 参数同一模式）：`RainRenderer` 每帧从这里拉取，
    ///   于是这些参数可进场景文件 `sceneEnvironment.weather.lens`，不再只能改代码常量。
    void SetLensParams(const Resource::LensDesc &p) { m_lens = p; }
    const Resource::LensDesc &GetLensParams() const { return m_lens; }
    Resource::LensDesc &GetMutableLensParams() { return m_lens; }

    /// 积水阈值（2026-12-03 P2-1）：湿地面噪声明暗交界，值越大积水越少。
    ///   消费方：`FogManager` 写入雾常量 `SurfaceParams.z` → `lighting.hlsl` 的 smoothstep 下界。
    void SetPuddleThreshold(float t) { m_puddleThreshold = t < 0.0f ? 0.0f : (t > 0.95f ? 0.95f : t); }
    float GetPuddleThreshold() const { return m_puddleThreshold; }

    /// 每帧推进闪电状态机，返回**方向光强度倍率**（1.0 = 无闪光；峰值 = intensityMul）
    float TickLightning(float deltaTime);
    float GetLightningFactor() const { return m_lightningFactor; }

private:
    WeatherManager() = default;
    WeatherManager(const WeatherManager &) = delete;
    WeatherManager &operator=(const WeatherManager &) = delete;

    Resource::RainDesc m_rain;
    float m_wetness = 0.6f; // 地表湿润度 0..1（与雨开关独立：雨停后路面仍湿）

    Resource::LightningDesc m_lightning;
    Resource::LensDesc m_lens;         // 镜头雨效（水滴 + 湿镜头暗角）
    float m_puddleThreshold = 0.52f;   // 积水阈值（写入雾常量 SurfaceParams.z）
    float m_lightningTimer = 0.0f;     // 距上次闪电的累计时间
    float m_nextStrike = 12.0f;        // 下次触发的时间点
    float m_flashRemaining = 0.0f;     // 当前闪光剩余时长
    float m_lightningFactor = 1.0f;    // 方向光强度倍率（1.0 = 无闪光）
    uint32_t m_rngState = 0x9E3779B9u; // 简单 LCG，用于随机间隔
};

} // namespace DX12Engine::World
