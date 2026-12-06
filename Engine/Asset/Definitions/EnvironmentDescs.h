#pragma once

#include <cstdint>
#include <vector>

namespace DX12Engine::Resource {

// FogDesc — 雾配置（Docs/architecture/rendering/FogSystem.md）
//   语义：距离/高度**解析雾**的全局参数；运行时由 `FogManager` **直接持有**本结构
//   （不再有 `FogManager::Params` 镜像），每帧在上传点打包成 FogConstants。
//   · `maxViewDistance` 同时是**剔除截断距离**（CullParams.gMaxViewDistance，仅主视口）
//     → 必须 ≥ endDistance，否则物体会在"雾还没吃饱"时被剔除（硬 popping）；
//   · `color` 应与天空/远裁剪色对齐，"无限远"错觉才成立，才敢把可见距离压近。
struct FogDesc {
    bool enabled = false;
    std::vector<float> color = {0.55f, 0.60f, 0.68f}; // 雾色（线性 RGB）
    float density = 0.025f;                           // 基础密度 1/m
    float startDistance = 10.0f;                      // 雾起始距离 m
    float endDistance = 250.0f;                       // 雾终止距离 m（≈完全遮蔽）
    float heightBase = 0.0f;                          // 高度基准 y
    float heightFalloff = 0.05f;                      // 高度衰减 1/m
    float heightDensityScale = 1.0f;                  // 高度项权重
    float sunScatter = 0.6f;                          // 太阳前向散射强度
    float anisotropy = 0.6f;                          // HG 各向异性 g
    float maxViewDistance = 260.0f;                   // 最大可见距离（= 剔除截断距离）

    // ── 贴地水雾 / 第二层高度雾：原先是 FogManager 的代码常量，现并入数据 ──
    bool mistEnabled = false;        // 贴地水雾开关
    float mistHeight = 2.5f;         // 高度带厚度 m（地面往上）
    float mistDensity = 1.4f;        // 强度（0 = 关闭）
    float mistNoiseScale = 0.35f;    // 噪声世界尺度（越大越细碎）
    bool mistLayerEnabled = false;   // 第二层高度雾开关（2026-12-06 默认改为 false：未写 fog 段时不应可见）
    float mistLayerDensity = 0.05f;  // 层密度 1/m
    float mistLayerFalloff = 0.30f;  // 层衰减 1/m（越大越贴地）
    float mistLayerColorMix = 0.55f; // 层色偏移权重（0=同主雾色，1=偏冷灰蓝）
};

// ── 镜头雨效：水滴贴片 + 湿镜头暗角；数据主权在 WeatherManager（直接持有本结构）──
struct LensDesc {
    bool enabled = false;
    int count = 28;         // 水滴数量（绘制实例数；<=0 = 关闭）
    float size = 0.055f;    // NDC 半径
    float opacity = 0.55f;  // 不透明度
    float vignette = 0.55f; // 湿镜头暗角/通光下降强度（0 = 关闭）
};

// ── 雨参数；数据主权在 WeatherManager ──
struct RainDesc {
    bool enabled = false;       // 是否下雨（天气开关）
    float intensity = 0.6f;     // 0..1 实例比例（同时是性能开关）
    float fallSpeed = 18.0f;    // 下落速度 m/s
    float boxHeight = 24.0f;    // 竖直回绕范围 m
    float boxHalfWidth = 22.0f; // 水平半宽 m（覆盖相机周围）
    float windAngle = 0.35f;    // 风倾角 rad（0 = 垂直下落）
    float streakLength = 1.6f;  // 雨丝长度 m
    float streakWidth = 0.035f; // 雨丝宽度 m
    float opacity = 0.35f;      // 不透明度
    float fadeNDC = 0.02f;      // soft particle 深度淡出范围（NDC 深度差）
};

// ── 闪电参数：原先是 WeatherManager 的代码常量，现并入数据 ──
struct LightningDesc {
    bool enabled = false;
    float minInterval = 8.0f;    // 最短间隔 s
    float maxInterval = 18.0f;   // 最长间隔 s
    float flashDuration = 0.18f; // 单次闪光持续 s
    float intensityMul = 2.2f;   // 方向光峰值倍率（1.0 = 不闪）
    float coolTint = 1.1f;       // 蓝通道额外系数（>1 偏冷）
};

// 自动曝光
struct AutoExposureDesc {
    bool enabled = true;
    float key = 0.18f; // 目标中灰
    float minScale = 0.5f;
    float maxScale = 2.0f;
    float speedBrighten = 1.0f;
    float speedDarken = 3.0f;
    float deadbandEV = 0.1f;
    float maxStepEV = 0.2f;
};

// 泛光
struct BloomDesc {
    bool enabled = true;
    float threshold = 1.0f;
    float softKnee = 0.5f;
    float intensity = 0.35f;
    float upsampleWeight = 0.85f;
};

// HDR / 曝光 / 泛光（TAA / SSR / 质量档属引擎全局，不在数据里）
struct HdrDesc {
    float exposure = 0.6f;
    float ev = 1.0f;
    std::string tonemap = "ACES"; // ACES / Reinhard / Clamp
    float saturation = 1.20f;
    float contrast = 1.0f;
    bool srgbEncode = true;
    bool debugOverRange = false;
};
} // namespace DX12Engine::Resource
