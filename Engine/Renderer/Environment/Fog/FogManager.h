#pragma once

#include "Renderer/FrameResources/RingBuffer.h"
#include "Renderer/FrameResources/Struct/FrameResourceTypes.h" // FogConstants
#include <DirectXMath.h>
#include <cstdint>
#include <d3d12.h>

namespace DX12Engine::Renderer {

// ============================================================================
// FogManager — 雾参数唯一入口（2026-12-03）
//
// 职责：
//   · 持有**一套**雾参数（解析雾 / 未来 Froxel 体积雾共用，切档只换算法不换观感）；
//   · 每帧把 FogConstants 上传到 UPLOAD 环缓冲，暴露 `GetCBAddress()` 供 lighting/sky/water
//     的根签名 b3（`cbFog`）绑定；
//   · 对外提供 `GetMaxViewDistance()`——**雾的"完全遮蔽距离"同时就是剔除截断距离**
//     （下游：CullParams.gMaxViewDistance → GPU 剔除阶段一；ShadowRenderItemBuilder 的全局距离裁剪）。
//     这是"雾效给剔除系统带来实际收益"的接口：雾吞掉多远，绘制列表就砍到多远。
//
// 约定：`enabled == false` 或 `maxViewDistance <= 0` 时，`GetMaxViewDistance()` 返回 0，
//       剔除侧把 0 视为"不启用截断"（保持原有行为，不会误砍）。
// ============================================================================
class FogManager {
public:
    static FogManager &GetInstance();

    bool Initialize(ID3D12Device *device);
    void Shutdown();
    bool IsInitialized() const { return m_initialized; }

    /// 每帧调用并上传帧常量。
    ///   submitFence    = 本次提交的 fence（写入 m_pending 记账）
    ///   completedFence = 已完成的 fence（**必须先 Reclaim**，否则环会被未回收分配占满 →
    ///                    AllocateUpload 失败 → GetCBAddress() 返回 0 → 着色器读到全 0 → 雾整体失效。
    ///                    2026-12-03 实测：4KB 环每帧 256B 对齐写 1 个槽，16 帧即耗尽，日志刷
    ///                    "[RingBuffer] Allocate 回绕空间不足"）。
    void Update(uint64_t submitFence, uint64_t completedFence);

    D3D12_GPU_VIRTUAL_ADDRESS GetCBAddress() const { return m_cbAddress; }

    // ── 参数（解析雾 / 体积雾共用）──
    struct Params {
        DirectX::XMFLOAT3 color = {0.55f, 0.60f, 0.68f}; // 雾色（线性，应与天空/远裁剪对齐）
        float density = 0.025f;                          // 基础密度 1/m
        float startDistance = 10.0f;                     // 雾起始距离 m（City 尺度下 30 太靠后才能看到）
        float endDistance = 250.0f;                      // 雾终止距离 m（≈完全遮蔽）
        float heightBase = 0.0f;                         // 高度基准 y
        float heightFalloff = 0.05f;                     // 高度衰减 1/m
        float heightDensityScale = 1.0f;                 // 高度项权重（0..1 混合）
        float sunScatter = 0.6f;                         // 太阳前向散射强度
        float anisotropy = 0.6f;                         // HG 各向异性 g（>0 前向）
        /// 最大可见距离（m）。**同时用于剔除截断**：>0 时 CullParams.gMaxViewDistance 取该值。
        /// **必须 ≥ endDistance**——否则物体会在"雾还没吃饱"时被截断，出现硬 popping。
        float maxViewDistance = 260.0f;
        bool enabled = true;

        // ── 第二层高度雾（2026-12-03）：衰减更快、更浓 → "地面浓、高处清晰"的分层 ──
        bool mistLayerEnabled = true;
        float mistLayerDensity = 0.05f;   // 层密度 1/m
        float mistLayerFalloff = 0.30f;   // 层衰减 1/m（越大越贴地）
        float mistLayerColorMix = 0.55f;  // 层色偏移权重（0=同主雾色，1=偏冷灰蓝）

        // ── 贴地水雾（ground mist，2026-12-03）：近地高度带 + 程序化噪声滚动，零额外 pass ──
        bool mistEnabled = true;
        float mistHeight = 2.5f;      // 高度带厚度 m（地面往上）
        float mistDensity = 1.4f;     // 强度（0 = 关闭）
        float mistNoiseScale = 0.35f; // 噪声世界尺度（越大越细碎）
    };

    void SetParams(const Params &params) { m_params = params; }
    const Params &GetParams() const { return m_params; }
    Params &GetMutableParams() { return m_params; }

    /// 太阳（指向光源的方向 + 颜色），供太阳前向散射与天空/雾色对齐使用
    void SetSun(const DirectX::XMFLOAT3 &dirToLight, const DirectX::XMFLOAT3 &color) {
        m_sunDir = dirToLight;
        m_sunColor = color;
    }
    void SetCameraPos(const DirectX::XMFLOAT3 &pos) { m_cameraPos = pos; }
    /// 贴地水雾的噪声滚动时间（秒）；由编辑器每帧累加。
    ///   2026-12-03：同时记录本帧 deltaTime，供**密度/视距的时间平滑**（②）使用。
    void AddTime(float deltaTime) {
        m_time += deltaTime;
        m_lastDeltaTime = deltaTime;
    }

    /// 剔除用的截断距离；0 = 不启用（雾关闭或未设距离）
    ///   2026-12-03：返回**平滑后的当前值**（不是 `Params` 里的目标值）——天气/参数切换时
    ///   截断距离缓变，远端 popping 也跟着缓入缓出（②时间平滑的一半收益在这里）。
    float GetMaxViewDistance() const { return m_params.enabled ? m_currentMaxViewDistance : 0.0f; }
    /// 平滑后的当前密度（着色器用的是这个，不是 Params 里的目标值）
    float GetCurrentDensity() const { return m_currentDensity; }

    /// 地表湿润度 0..1（2026-12-03）：写入雾常量的**显式字段** `SurfaceParams.x`（此前的 CameraPos.w 借通道已废弃）。
    ///   消化方：`lighting.hlsl`（湿地面 / 积水 / 涟漪）。
    void SetSurfaceWetness(float wetness) {
        m_surfaceWetness = wetness < 0.0f ? 0.0f : (wetness > 1.0f ? 1.0f : wetness);
    }
    float GetSurfaceWetness() const { return m_surfaceWetness; }

    /// 积水阈值（2026-12-03 P2-1）：写入雾常量 `SurfaceParams.z`，供 `lighting.hlsl` 的
    ///   `smoothstep(gFog.SurfaceParams.z, gFog.SurfaceParams.z + 0.12, noise)` 使用（越大积水越少）。
    ///   数据主权在 `WeatherManager`（随场景 `sceneEnvironment.weather.puddleThreshold` 保存）。
    void SetPuddleThreshold(float t) {
        m_puddleThreshold = t < 0.0f ? 0.0f : (t > 0.95f ? 0.95f : t);
    }
    float GetPuddleThreshold() const { return m_puddleThreshold; }

    /// 闪电闪光倍率（2026-12-03）：写入 `SurfaceParams.y`（>1 时雾色/太阳散射短暂提亮）。
    ///   由 `WeatherManager::TickLightning` 提供。
    void SetLightningFlash(float factor) {
        m_lightningFlash = factor < 1.0f ? 1.0f : factor;
    }
    float GetLightningFlash() const { return m_lightningFlash; }

private:
    FogManager() = default;
    ~FogManager() = default;
    FogManager(const FogManager &) = delete;
    FogManager &operator=(const FogManager &) = delete;

    RingBuffer m_ring;
    FogConstants m_constants{};
    D3D12_GPU_VIRTUAL_ADDRESS m_cbAddress = 0;
    bool m_initialized = false;

    Params m_params;
    DirectX::XMFLOAT3 m_sunDir = {0.0f, -1.0f, 0.0f};
    DirectX::XMFLOAT3 m_sunColor = {1.0f, 0.98f, 0.95f};
    DirectX::XMFLOAT3 m_cameraPos = {0.0f, 0.0f, 0.0f};
    float m_surfaceWetness = 0.0f; // 地表湿润度（SurfaceParams.x，供 lighting.hlsl 用）
    float m_puddleThreshold = 0.52f; // 积水阈值（SurfaceParams.z）
    float m_lightningFlash = 1.0f; // 闪电闪光倍率（写入 SunDirection.w，供雾色/散射提亮）
    float m_time = 0.0f;           // 贴地水雾的噪声滚动时间（秒）
    float m_lastDeltaTime = 0.0f;  // 上一帧 dt（时间平滑用）

    // ── ② 时间平滑（2026-12-03）：Params 是"目标值"，这两个是缓变后的"当前值" ──
    //   天气/场景切换时密度与可见距离在 ~1.2s 时间常数内逼近目标，
    //   剔除截断距离（GetMaxViewDistance）也跟着缓变 → 远端 popping 不再是硬切。
    float m_currentDensity = 0.025f;
    float m_currentMaxViewDistance = 260.0f;
    bool m_smoothingInit = false;
};

} // namespace DX12Engine::Renderer
