#pragma once

#include "CullData.h"
#include "CullingResourceManager.h"
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Renderer/RHI/Command/CommandList/CommandList.h"
#include "Renderer/RHI/Command/CommandManager.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include <DirectXMath.h>
#include <cstdint>
#include <d3d12.h>
#include <wrl/client.h>

namespace DX12Engine {
namespace CullingLayer {

// 剔除资源上下文
struct CullingPassContext {
    // === 全局常量 ===
    D3D12_GPU_VIRTUAL_ADDRESS cullParamsAddr = 0;

    // === 阶段一 / 二 / 三共享的 SRV ===
    D3D12_GPU_DESCRIPTOR_HANDLE cullDataSRV = {};
    D3D12_GPU_DESCRIPTOR_HANDLE hzbSRV = {};
    D3D12_GPU_DESCRIPTOR_HANDLE cullSegSRV = {};
    D3D12_GPU_DESCRIPTOR_HANDLE batchSegSRV = {};
    D3D12_GPU_DESCRIPTOR_HANDLE viewFrustumsSRV = {};

    // === 阶段一 / 二 / 三共享的 UAV ===
    D3D12_GPU_DESCRIPTOR_HANDLE groupCountsUAV = {};
    D3D12_GPU_DESCRIPTOR_HANDLE visibleListUAV = {};
    D3D12_GPU_DESCRIPTOR_HANDLE visibleCountUAV = {};
    D3D12_GPU_DESCRIPTOR_HANDLE groupOffsetsUAV = {};
    D3D12_GPU_DESCRIPTOR_HANDLE groupAtomicUAV = {};
    D3D12_GPU_DESCRIPTOR_HANDLE drawCommandsUAV = {};
    D3D12_GPU_DESCRIPTOR_HANDLE compactInstanceDataUAV = {};

    // === 用于 UAV Barrier / Copy 的底层资源指针 ===
    ID3D12Resource *groupCountsRes = nullptr;
    ID3D12Resource *visibleListRes = nullptr;
    ID3D12Resource *visibleCountRes = nullptr;
    ID3D12Resource *groupOffsetsRes = nullptr;
    ID3D12Resource *groupAtomicRes = nullptr;
    ID3D12Resource *compactInstanceDataRes = nullptr;

    /// 紧凑列表本帧段地址（阶段三写入起点 = opaque pass t12 读取起点）。
    /// 2026-11-01：t12（gCompactInstanceList）此前被绑成源实例段（instanceSegmentAddr），
    /// 于是 VS 用「紧凑列表索引」去读「源数组」→ 位置错乱。必须绑这里。
    D3D12_GPU_VIRTUAL_ADDRESS compactInstanceDataAddr = 0;

    /// 诊断回读 staging（READBACK 堆）。EndFrame 把 visibleCount / groupCounts / groupOffsets
    /// 拷进来，下一帧（fence 完成后）由 CullingLayer::Upload Map 并打日志。
    ID3D12Resource *hzbRes = nullptr;
    ID3D12Resource *zeroCountsUploadRes = nullptr;

    // === 静态命令 Copy 源/目标 ===
    D3D12_GPU_VIRTUAL_ADDRESS drawCommandsUploadAddr = 0;
    ID3D12Resource *drawCommandsUploadRes = nullptr;

    D3D12_GPU_VIRTUAL_ADDRESS drawCommandsUAVAddr = 0;
    ID3D12Resource *drawCommandsUAVRes = nullptr;

    // === 计数 ===
    uint32_t cullDataCount = 0;
    uint32_t segmentCount = 0;
    uint32_t drawCommandsCount = 0;

    // === 2026-12-02 Step 2 多视口分段 ===
    // 命令/组计数/组偏移/组原子/紧凑实例都按「视口 × 批」划分：
    //   命令：gDrawCommands[v * batchCount + cmd]（每视口 batchCount 条）
    //   紧凑：gCompactInstanceList[v * cullDataCount + slot]（每视口 cullDataCount 条）
    uint32_t viewCount = 1;  // 本帧输出视口数（已按 CullingResourceManager::kMaxCullingViews 钳制）
    uint32_t batchCount = 0; // 每视口命令数（= drawCommandsCount）

    // 2026-12-02 M1（多视口层）：本次 dispatch 服务的视口身份。
    //   viewIndex = 0xFFFFFFFF 表示"全部视口"（旧行为）；M2 起每视口一次 dispatch 时为具体值。
    uint32_t viewIndex = 0xFFFFFFFFu;
    uint32_t viewBit = 0; // = 1u << viewIndex（viewIndex 为 0xFFFFFFFF 时保持 0）

    // === 阶段三 源实例数据 ===
    D3D12_GPU_VIRTUAL_ADDRESS instanceSegmentAddr = 0;
};

class CullingRenderer {
public:
    CullingRenderer() = default;
    ~CullingRenderer() = default;

    void Initialize(ID3D12Device *device, Resource::DescriptorHeapCollection *descHeaps, Resource::HeapTag heapTag);
    void Shutdown();

    /// 诊断（2026-11-01）：BeginFrame 是否已把 CBV_SRV_UAV 堆绑到命令列表。
    bool IsDescriptorHeapBound() const { return m_heapBound; }

    void BeginFrame(Renderer::CommandList &cmd, const CullingPassContext &ctx);
    void EndFrame(Renderer::CommandList &cmd, const CullingPassContext &ctx);

    void DispatchInstanceCulling(Renderer::CommandList &cmd, const CullingPassContext &ctx);
    void DispatchInstanceCullPrefixSum(Renderer::CommandList &cmd, const CullingPassContext &ctx);
    void DispatchInstanceCullCompact(Renderer::CommandList &cmd, const CullingPassContext &ctx);

private:
    void BeginCompactList(Renderer::CommandList &cmd, const CullingPassContext &ctx);
    void EndCompactList(Renderer::CommandList &cmd, const CullingPassContext &ctx);

    bool CreateCullingPSO();   // 阶段一：剔除 + 计数（原 CreateComputePipeline 内容）
    bool CreatePrefixSumPSO(); // 阶段二：前缀和（原 CreateCompactPipeline 内部阶段二部分）
    bool CreateCompactPSO();   // 阶段三：填充紧凑列表（原 CreateCompactPipeline 内部阶段三部分）

    bool CreateComputePSO(const std::wstring &shaderPath, const char *entryPoint, CD3DX12_ROOT_PARAMETER *params,
                          uint32_t paramCount, Microsoft::WRL::ComPtr<ID3D12RootSignature> &outRootSig,
                          Microsoft::WRL::ComPtr<ID3D12PipelineState> &outPSO);

    ID3D12Device *m_device = nullptr;
    Resource::DescriptorHeapCollection *m_descHeaps = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;

    /// 诊断（2026-11-01）：BeginFrame 是否已把 CBV_SRV_UAV 堆绑到命令列表。
    /// 命令列表每帧新建 → 堆必须每帧重绑；若始终为 false，根描述符表绑定必然报 #646。
    bool m_heapBound = false;

    bool m_initialized = false;

    // ── PSO / 根签名（执行层自管，对齐渲染器模式） ──
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_computeRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_computePSO;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_prefixSumRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_prefixSumPSO;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_compactRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_compactPSO;
};

} // namespace CullingLayer
} // namespace DX12Engine
