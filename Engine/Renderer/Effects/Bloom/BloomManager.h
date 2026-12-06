#pragma once
// ============================================================================
// BloomManager — HDR Bloom（2026-12-02）
//
// 链路（见 Shaders/Bloom.hlsl，全部 compute，半分辨率 mip 链）：
//   ① BrightPass : sceneColor(HDR) → mip0（软阈值预滤）
//   ② Downsample : mip i → mip i+1（逐级 2×2）
//   ③ Upsample   : 粗层 → 细层（tent 累加，从最粗往最细）
// 消费：Tonemap 采样 mip0（t2），`hdr += bloom * intensity`，随后一起走色调映射。
//
// 约束：
//   · 链尺寸 = viewport/2（最多 kMaxMips 级）→ **依赖窗口尺寸，Resize 时重建**
//   · 层间用 UAV 直接读写（与 SsrMip 一致），整条链前后做 COMMON↔UAV 对称屏障（规则 10）
//   · 纹理 UAV 必须用描述符（根 UAV 只支持 buffer）
// ============================================================================

#include "Asset/Definitions/EnvironmentDescs.h"
#include "Common/d3dUtil.h"
#include "Resource/Core/DescriptorHeapCollection.h"

namespace DX12Engine::Renderer {
class D3D12DeviceContext;
class CommandList;
} // namespace DX12Engine::Renderer

namespace DX12Engine::World {

class BloomManager {
public:
    static BloomManager &GetInstance();

    BloomManager(const BloomManager &) = delete;
    BloomManager &operator=(const BloomManager &) = delete;

    bool Initialize(Renderer::D3D12DeviceContext *context, Resource::DescriptorHeapCollection *heaps, Resource::HeapTag heapTag);
    void Shutdown();
    bool IsInitialized() const { return m_initialized; }

    /// 覆盖模式：`intensity < 0` = 未提供（哨兵）→ 保持现值不动
    void SetParams(const Resource::BloomDesc &p) {
        if (p.intensity < 0.0f)
            return;
        m_params = p;
    }
    const Resource::BloomDesc &GetParams() const { return m_params; }

    /// 每帧调用（Tonemap 之前）：重建尺寸（若变化）+ 生成 bloom 链
    void Execute(Renderer::CommandList &cmdList, D3D12_GPU_DESCRIPTOR_HANDLE sceneColorSRV, uint32_t width, uint32_t height);

    /// 尺寸就绪时**只建不写**（预热用，`PipelineWarmup.md` §三）：
    ///   建/重建 bloom 链（资源 + 描述符槽），**不产生任何像素写入**；内容仍在首次 `Execute` 时生成。
    ///   与 `Execute` 内部的 `EnsureChain` 幂等 —— 由视口在尺寸落定时调用，把"链创建"从首次绘制提前。
    bool Prepare(uint32_t width, uint32_t height);

    /// bloom mip0 的 SRV（Tonemap 的 t2）
    D3D12_GPU_DESCRIPTOR_HANDLE GetBloomSRV() const { return m_srv; }
    /// 同上资源指针（供 Tonemap 系统做状态屏障）
    ID3D12Resource *GetBloomResource() const { return m_chain.Get(); }
    uint32_t GetMipCount() const { return m_mipCount; }

private:
    BloomManager() = default;
    ~BloomManager() = default;

    bool EnsureChain(uint32_t width, uint32_t height);
    bool CreatePipelines();
    void ReleaseChain();

    Renderer::D3D12DeviceContext *m_context = nullptr;
    Resource::DescriptorHeapCollection *m_heaps = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;

    static constexpr uint32_t kMaxMips = 5;
    static constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_chain; // 半分辨率 mip 链（kMaxMips 级）
    uint32_t m_mipCount = 0;
    uint32_t m_width = 0; // 链 mip0 尺寸（= viewport/2）
    uint32_t m_height = 0;

    uint32_t m_uavSlots[kMaxMips] = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
    D3D12_GPU_DESCRIPTOR_HANDLE m_uavs[kMaxMips] = {};

    uint32_t m_srvSlot = UINT32_MAX;
    D3D12_GPU_DESCRIPTOR_HANDLE m_srv = {};

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_brightRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_brightPso;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_downRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_downPso;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_upRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_upPso;

    Resource::BloomDesc m_params;
    bool m_initialized = false;
    // 守卫诊断（每个原因只报一次，避免刷屏）：用于区分"系统存在但没有命令"的具体拦截点
    bool m_warnedNotInitialized = false;
    bool m_warnedInvalidSize = false;
    bool m_warnedSrvNull = false;
    bool m_warnedHeapNull = false;
    bool m_warnedChainFailed = false;
};

} // namespace DX12Engine::World
