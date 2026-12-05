#include "FogManager.h"
#include "Logger/Logger.h" // [FogDiag] 节流诊断
#include <algorithm>
#include <cmath> // std::exp（② 密度/视距的时间平滑）

namespace DX12Engine::Renderer {

FogManager &FogManager::GetInstance() {
    static FogManager instance;
    return instance;
}

bool FogManager::Initialize(ID3D12Device *device) {
    if (m_initialized)
        return true;
    if (!device)
        return false;
    // 64KB：每帧 1 个 256B 槽 → 256 槽。配合 Update() 里的 Reclaim(completedFence)，
    //   正常情况下占用恒定在 1~3 个槽；容量只是"回收滞后"的缓冲带（见 Update 注释）。
    if (!m_ring.Initialize(device, 64 * 1024, L"FogManager_Constants")) {
        return false;
    }
    m_initialized = true;
    return true;
}

void FogManager::Shutdown() {
    if (!m_initialized)
        return;
    m_ring.Shutdown();
    m_initialized = false;
    m_cbAddress = 0;
}

void FogManager::Update(uint64_t submitFence, uint64_t completedFence) {
    if (!m_initialized)
        return;

    // **必须先回收**：环里的槽要等 GPU 执行完才能复用。漏掉这一步环会被写满，
    //   之后每帧 AllocateUpload 返回 0 → m_cbAddress=0 → 着色器读到全 0 → 雾整体失效
    //   （2026-12-03 实测：4KB 环 16 帧耗尽，日志刷 "[RingBuffer] Allocate 回绕空间不足"）。
    m_ring.Reclaim(completedFence);

    const Params &p = m_params;

    // ── ② 时间平滑（2026-12-03）：Params = 目标值，这里指数逼近出"当前值" ──
    //   时间常数 1.2s（约 3~5 秒完成 95% 过渡）；首次初始化直接对齐目标，避免开局从 0 处飘上来。
    //   收益双份：①观感上是"乌云一点点压下来"而不是瞬间切雾；②剔除截断距离同步缓变 → 无硬跳。
    {
        constexpr float kSmoothTau = 1.2f;
        const float k = (m_lastDeltaTime > 0.0f) ? (1.0f - std::exp(-m_lastDeltaTime / kSmoothTau)) : 1.0f;
        if (!m_smoothingInit) {
            m_currentDensity = p.density;
            m_currentMaxViewDistance = p.maxViewDistance;
            m_smoothingInit = true;
        } else {
            m_currentDensity += (p.density - m_currentDensity) * k;
            m_currentMaxViewDistance += (p.maxViewDistance - m_currentMaxViewDistance) * k;
        }
    }

    m_constants.ColorDensity = {p.color.x, p.color.y, p.color.z, m_currentDensity};
    m_constants.Distances = {p.startDistance, p.endDistance, p.heightBase, p.heightFalloff};
    // w = 最大可见距离（**平滑后的当前值**）：同时作为剔除截断距离（CullParams.gMaxViewDistance）
    m_constants.HeightParams = {p.heightDensityScale, p.sunScatter, p.anisotropy,
                                (p.enabled ? m_currentMaxViewDistance : 0.0f)};
    m_constants.SunColor = {m_sunColor.x, m_sunColor.y, m_sunColor.z, p.enabled ? 1.0f : 0.0f};
    m_constants.CameraPos = {m_cameraPos.x, m_cameraPos.y, m_cameraPos.z, 0.0f};
    m_constants.SunDirection = {m_sunDir.x, m_sunDir.y, m_sunDir.z, 0.0f};
    // 大气表面参数（2026-12-03 显式字段，取代此前把湿润度/闪电倍率塞进 CameraPos.w / SunDirection.w 的借通道）
    m_constants.SurfaceParams = {m_surfaceWetness, m_lightningFlash, m_puddleThreshold, 0.0f};
    // 贴地水雾：y = 0 表示关闭（着色器据此早退）；w = 噪声滚动时间
    m_constants.MistParams = {m_params.mistHeight, m_params.mistEnabled ? m_params.mistDensity : 0.0f,
                              m_params.mistNoiseScale, m_time};
    // 第二层高度雾：w = 0 表示关闭；z = 层色偏移权重
    m_constants.MistLayerParams = {m_params.mistLayerDensity, m_params.mistLayerFalloff, m_params.mistLayerColorMix,
                                   m_params.mistLayerEnabled ? 1.0f : 0.0f};

    m_cbAddress = m_ring.AllocateUpload(&m_constants, static_cast<uint32_t>(sizeof(FogConstants)), submitFence, 256);

    // 诊断（节流 120 帧）：雾"看不见"时先看这一行——cbAddr=0 说明常量没上传成功
    //   （着色器读到全 0 → gFog.SunColor.w=0 → ApplyAnalyticFog 直接早退，等于无雾）。
    static uint32_t s_fogDiag = 0;
    if ((++s_fogDiag % 120) == 1) {
        Logger::Logger::GetInstance()->Info(
            "[FogDiag] enabled={} density={:.3f}(目标{:.3f}) start={:.1f} end={:.1f} maxView={:.1f}(目标{:.1f}) | "
            "cam=({:.1f},{:.1f},{:.1f}) sun=({:.2f},{:.2f},{:.2f}) cbAddr=0x{:X}",
            p.enabled ? 1 : 0, m_currentDensity, p.density, p.startDistance, p.endDistance, m_currentMaxViewDistance,
            p.maxViewDistance, m_cameraPos.x, m_cameraPos.y, m_cameraPos.z, m_sunDir.x, m_sunDir.y, m_sunDir.z,
            static_cast<unsigned long long>(m_cbAddress));
    }
}

} // namespace DX12Engine::Renderer
