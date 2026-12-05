#pragma once

namespace DX12Engine::Renderer {

// ============================================================================
// WeatherManager — 天气参数唯一来源（2026-12-03）
//
// 定位与 `FogManager` 对齐（但不需要常量上传）：**纯数据持有者**。
//   · 场景加载：`SceneTaskOrchestrator` 把 `sceneEnvironment.weather` 灌进来；
//   · 每帧消费：`EditorRainRenderSystem` 拉 `GetRainParams()` → `RainRenderer::SetParams`；
//   · 保存场景：`EditorSceneManager::ExportToDescription` 从 `GetRainParams()` 回写 JSON。
//
// 为什么不用 SceneManager 存：`SceneConstructData::sceneEnvironment` 在构建完成后没有运行时
// 查询入口（实测无消费方），放在渲染侧单例既能被渲染系统直接读，也不引入 Engine→Editor 依赖。
//
// 后续扩展（snow / dust / wetness）都加这里的字段，不要再往 RainRenderer 里塞一份副本。
// ============================================================================
class WeatherManager {
public:
    static WeatherManager &GetInstance();

    /// 雨参数（与 `sceneEnvironment.weather.rain` 逐字段一致，见 SceneDescription.h 的 RainDesc）
    struct RainParams {
        bool enabled = true;        // 是否下雨
        float intensity = 0.6f;     // 0..1 实例比例（性能开关）
        float fallSpeed = 18.0f;    // 下落速度 m/s
        float boxHeight = 24.0f;    // 竖直回绕范围 m
        float boxHalfWidth = 22.0f; // 水平半宽 m
        float windAngle = 0.35f;    // 风倾角 rad
        float streakLength = 1.6f;  // 雨丝长度 m
        float streakWidth = 0.035f; // 雨丝宽度 m
        float opacity = 0.35f;      // 不透明度
        float fadeNDC = 0.02f;      // soft particle 深度淡出范围（NDC）
    };

    void SetRainParams(const RainParams &params) { m_rain = params; }
    const RainParams &GetRainParams() const { return m_rain; }
    RainParams &GetMutableRainParams() { return m_rain; }

    /// 地表湿润度 0..1（2026-12-03）：与雨独立（雨停后路面仍湿）。
    ///   消费方：`FogManager::SetSurfaceWetness` → 雾常量 `CameraPos.w` → `lighting.hlsl` 里按
    ///   世界法线朝上的表面降 roughness / 压暗 albedo（屏幕空间"湿地面"效果，零额外 pass）。
    void SetWetness(float wetness) { m_wetness = wetness < 0.0f ? 0.0f : (wetness > 1.0f ? 1.0f : wetness); }
    float GetWetness() const { return m_wetness; }

    // ── 闪电（2026-12-03）：纯 CPU 状态机，驱方向光强度倍率（LightManager 重建灯光常量时生效）──
    struct LightningParams {
        bool enabled = true;         // 默认开：间隔很长（8~18s），只偶尔闪一下
        float minInterval = 8.0f;    // 最短间隔 s
        float maxInterval = 18.0f;   // 最长间隔 s
        float flashDuration = 0.18f; // 单次闪光持续 s
        float intensityMul = 2.2f;   // 方向光峰值倍率（1.0 = 不闪）
        float coolTint = 1.1f;       // 蓝通道额外系数（>1 偏冷）
    };
    const LightningParams &GetLightningParams() const { return m_lightning; }
    LightningParams &GetMutableLightningParams() { return m_lightning; }

    /// 镜头雨效（2026-12-03 P2-1）：镜头水滴 + 湿镜头暗角。
    ///   **数据主权在本管理器**：`RainRenderer` 每帧从这里拉取（与 rain 参数同一模式），
    ///   于是这些参数可进场景文件 `sceneEnvironment.weather.lens`，不再只能改代码常量。
    struct LensParams {
        bool enabled = true;
        uint32_t count = 28;    // 水滴数量
        float size = 0.055f;    // NDC 半径
        float opacity = 0.55f;  // 不透明度
        float vignette = 0.55f; // 湿镜头暗角/通光下降强度（0 = 关闭）
    };
    void SetLensParams(const LensParams &p) { m_lens = p; }
    const LensParams &GetLensParams() const { return m_lens; }
    LensParams &GetMutableLensParams() { return m_lens; }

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

    RainParams m_rain;
    float m_wetness = 0.6f; // 地表湿润度 0..1（与雨开关独立：雨停后路面仍湿）

    LightningParams m_lightning;
    LensParams m_lens;                   // 镜头雨效（水滴 + 湿镜头暗角）
    float m_puddleThreshold = 0.52f;     // 积水阈值（写入雾常量 SurfaceParams.z）
    float m_lightningTimer = 0.0f;      // 距上次闪电的累计时间
    float m_nextStrike = 12.0f;         // 下次触发的时间点
    float m_flashRemaining = 0.0f;      // 当前闪光剩余时长
    float m_lightningFactor = 1.0f;     // 方向光强度倍率（1.0 = 无闪光）
    uint32_t m_rngState = 0x9E3779B9u;  // 简单 LCG，用于随机间隔
};

} // namespace DX12Engine::Renderer
