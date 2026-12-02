#pragma once
// ============================================================================
// AutoExposureManager — 自动曝光（全 GPU 三段式，2026-12-02）
//
// 链路（见 Shaders/AutoExposure.cs.hlsl）：
//   ① LuminanceDownsample : sceneColor(HDR) → 64×64 对数亮度图（UAV 直写，代价恒定）
//   ② LuminanceAverage    : 64×64 → 1×1 几何平均亮度（单 group + groupshared，SM5.0 安全）
//   ③ AdaptExposure       : 1×1 时域适应（ping-pong，暗→亮 / 亮→暗 速度解耦）
//
// 消费：Tonemap 采样 ③ 的 SRV（t1），按
//       exposure *= clamp(key / avgLuminance, minScale, maxScale)
// 叠乘在手动 exposure（已含 EV）之上 —— 手动仍是"艺术控制"，自动只做"眼睛适应"。
//
// 约束：
//   · UAV 走**根 UAV**（InitAsUnorderedAccessView），不占描述符；只有 SRV 需要描述符表
//   · 资源初始状态 COMMON，本模块自己做完 COMMON→UAV/PSR→COMMON 的对称屏障（规则 10）
//   · 全部小纹理（64×64 与 1×1），与窗口尺寸无关，Resize 不需要重建
// ============================================================================

#include "Common/d3dUtil.h"
#include "Resource/Core/DescriptorHeapCollection.h"

namespace DX12Engine::Renderer {

class D3D12DeviceContext;
class CommandList;

class AutoExposureManager {
public:
    static AutoExposureManager &GetInstance();

    AutoExposureManager(const AutoExposureManager &) = delete;
    AutoExposureManager &operator=(const AutoExposureManager &) = delete;

    bool Initialize(D3D12DeviceContext *context, Resource::DescriptorHeapCollection *heaps,
                    Resource::HeapTag heapTag, ID3D12GraphicsCommandList *cmd);
    void Shutdown();
    bool IsInitialized() const { return m_initialized; }

    /// 参数（来自 hdr.autoExposure；每帧可刷）
    struct Params {
        float key = 0.18f;         // 目标中灰亮度（越小整体越亮）
        float minScale = 0.5f;     // 自动倍率下限（默认 ±1EV 范围内工作）
        float maxScale = 2.0f;     // 自动倍率上限
        float speedBrighten = 1.0f; // 场景变暗→提亮（暗适应，慢）
        float speedDarken = 3.0f;   // 场景变亮→压暗（亮适应，快）
        float deadbandEV = 0.10f;   // 死区：|ΔEV| 小于它就不动（抑制每帧微调）
        float maxStepEV = 0.20f;    // 每帧最大变化（EV），防跳变
    };
    void SetParams(const Params &p) { m_params = p; }
    const Params &GetParams() const { return m_params; }

    /// 每帧调用（Tonemap 之前）：测量 + 适应。
    /// @param sceneColorSRV sceneColor(HDR) 的 GPU 描述符（t0）
    void Execute(CommandList &cmd, D3D12_GPU_DESCRIPTOR_HANDLE sceneColorSRV, uint32_t width, uint32_t height,
                 float deltaTime);

    /// 本帧自适应结果（1×1 R32_FLOAT 的 SRV）：Tonemap 的 t1
    D3D12_GPU_DESCRIPTOR_HANDLE GetAdaptedSRV() const { return m_adaptSrv[m_adaptIndex]; }
    /// 同上资源指针（供 Tonemap 系统做状态屏障）
    ID3D12Resource *GetAdaptedResource() const { return m_adaptTex[m_adaptIndex].Get(); }

private:
    AutoExposureManager() = default;
    ~AutoExposureManager() = default;

    bool CreateResources();
    bool CreatePipelines();
    void ReleaseResources();

    D3D12DeviceContext *m_context = nullptr;
    Resource::DescriptorHeapCollection *m_heaps = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;

    // ── 资源（尺寸固定，与窗口无关）──
    static constexpr uint32_t kLumSize = 64; // 亮度小图边长
    Microsoft::WRL::ComPtr<ID3D12Resource> m_lumTex;        // 64×64 R16_FLOAT（存对数亮度）
    Microsoft::WRL::ComPtr<ID3D12Resource> m_avgTex;        // 1×1 R32_FLOAT（几何平均亮度）
    Microsoft::WRL::ComPtr<ID3D12Resource> m_adaptTex[2];   // 1×1 R32_FLOAT（ping-pong 适应值）
    uint32_t m_adaptIndex = 0;

    // ── 描述符（SRV 供采样/消费；UAV 供 CS 写入——纹理 UAV 必须用描述符，根 UAV 仅支持 buffer）──
    uint32_t m_lumSrvSlot = UINT32_MAX;
    uint32_t m_avgSrvSlot = UINT32_MAX;
    uint32_t m_adaptSrvSlot[2] = {UINT32_MAX, UINT32_MAX};
    uint32_t m_lumUavSlot = UINT32_MAX;
    uint32_t m_avgUavSlot = UINT32_MAX;
    uint32_t m_adaptUavSlot[2] = {UINT32_MAX, UINT32_MAX};
    D3D12_GPU_DESCRIPTOR_HANDLE m_lumSrv = {};
    D3D12_GPU_DESCRIPTOR_HANDLE m_avgSrv = {};
    D3D12_GPU_DESCRIPTOR_HANDLE m_adaptSrv[2] = {{}, {}};
    D3D12_GPU_DESCRIPTOR_HANDLE m_lumUav = {};
    D3D12_GPU_DESCRIPTOR_HANDLE m_avgUav = {};
    D3D12_GPU_DESCRIPTOR_HANDLE m_adaptUav[2] = {{}, {}};

    // ── 管线 ──
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_downsampleRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_downsamplePso;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_averageRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_averagePso;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_adaptRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_adaptPso;

    Params m_params;
    bool m_initialized = false;
    bool m_firstFrame = true; // 首帧用"本帧测量值"当 prev，避免读未初始化内存
    double m_lastTimeSeconds = 0.0; // deltaTime<=0 时由内部 QPC 计算
};

} // namespace DX12Engine::Renderer
