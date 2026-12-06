#pragma once

#include "Asset/Definitions/EnvironmentDescs.h"
#include "Common/d3dUtil.h"
#include "Resource/Core/DescriptorHeapCollection.h"
namespace DX12Engine::Renderer {
class D3D12DeviceContext;
class CommandList;
} // namespace DX12Engine::Renderer

namespace DX12Engine::World {

class AutoExposureManager {
public:
    static AutoExposureManager &GetInstance();

    AutoExposureManager(const AutoExposureManager &) = delete;
    AutoExposureManager &operator=(const AutoExposureManager &) = delete;

    bool Initialize(Renderer::D3D12DeviceContext *context, Resource::DescriptorHeapCollection *heaps,
                    Resource::HeapTag heapTag, ID3D12GraphicsCommandList *cmd);
    void Shutdown();
    bool IsInitialized() const { return m_initialized; }

    /// 覆盖模式：`key < 0` = 未提供（哨兵）→ 保持现值不动
    void SetParams(const Resource::AutoExposureDesc &p) {
        if (p.key < 0.0f)
            return;
        m_params = p;
    }
    const Resource::AutoExposureDesc &GetParams() const { return m_params; }

    /// 每帧调用（Tonemap 之前）：测量 + 适应。
    /// @param sceneColorSRV sceneColor(HDR) 的 GPU 描述符（t0）
    void Execute(Renderer::CommandList &cmd, D3D12_GPU_DESCRIPTOR_HANDLE sceneColorSRV, uint32_t width, uint32_t height,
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

    Renderer::D3D12DeviceContext *m_context = nullptr;
    Resource::DescriptorHeapCollection *m_heaps = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;

    // ── 资源（尺寸固定，与窗口无关）──
    static constexpr uint32_t kLumSize = 64;              // 亮度小图边长
    Microsoft::WRL::ComPtr<ID3D12Resource> m_lumTex;      // 64×64 R16_FLOAT（存对数亮度）
    Microsoft::WRL::ComPtr<ID3D12Resource> m_avgTex;      // 1×1 R32_FLOAT（几何平均亮度）
    Microsoft::WRL::ComPtr<ID3D12Resource> m_adaptTex[2]; // 1×1 R32_FLOAT（ping-pong 适应值）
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

    Resource::AutoExposureDesc m_params;
    bool m_initialized = false;
    bool m_firstFrame = true;       // 首帧用"本帧测量值"当 prev，避免读未初始化内存
    double m_lastTimeSeconds = 0.0; // deltaTime<=0 时由内部 QPC 计算
};

} // namespace DX12Engine::World
