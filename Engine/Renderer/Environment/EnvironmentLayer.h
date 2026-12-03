#pragma once

struct ID3D12Device;

namespace DX12Engine::Renderer {
class FogManager;
class WeatherManager;
class WaterManager;

// ============================================================================
// 大气环境层（Environment Layer，2026-12-03）
//
// **这是"层"，不是管理器**：
//   · 只做命名与聚合入口 —— 不持有状态、不持有 GPU 资源、不做 CB 上传、**不合并 CB**；
//   · 成员各自保留自己的更新频率（雾=每帧；天气=状态机变化时；水=每帧波浪上传）；
//   · 上层（SceneManager / Editor / Game）经本层访问，而不是各自直接 include 三个管理器；
//   · 天气渐变、雨天关 CSM 这类**状态机与消费者开关**不属于本层（后续独立话题）。
// ============================================================================
namespace Environment {

/// 大气环境参数集合（**快照/视图，不拥有状态**）
///   仅做"一次性取值"的便捷聚合：每类参数仍由各自管理器拥有与更新。
///   渲染消费方按需取用；不因此产生第二份真相源。
struct AtmosphereParams {
    float fogDensity = 0.0f;      // 当前（平滑后）雾密度
    float maxViewDistance = 0.0f; // 雾完全遮蔽距离 = 剔除截断距离（0 = 关闭）
    float wetness = 0.0f;         // 地表湿润度 0..1
    float lightningFlash = 1.0f;  // 闪电倍率（1.0 = 无闪电）
    float rainIntensity = 0.0f;   // 雨强度 0..1（0 = 无雨）
};

class EnvironmentLayer {
public:
    static EnvironmentLayer &Get();

    // ── 成员访问（各自单例，层不复制其状态）──
    FogManager &Fog();
    WeatherManager &Weather();
    WaterManager &Water();

    /// 大气环境参数快照（每类参数的当前值）
    AtmosphereParams GetParams() const;

    /// **层负责初始化/关闭内部模块**（2026-12-03 定案）：
    ///   · FogManager   → `Initialize(device)`（每帧上传用的 UPLOAD 环缓冲）
    ///   · WaterManager → `Initialize(device)`（波浪常量环缓冲）
    ///   · WeatherManager → 纯数据，无需初始化
    /// 幂等：重复调用安全；上层（Editor/Game/SceneManager）只调本层，不再逐个初始化成员。
    void Initialize(ID3D12Device *device);
    void Shutdown();
    bool IsInitialized() const { return m_initialized; }

private:
    bool m_initialized = false;
};

} // namespace Environment
} // namespace DX12Engine::Renderer
