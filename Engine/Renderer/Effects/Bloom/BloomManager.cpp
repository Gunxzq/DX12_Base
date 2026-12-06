#include "BloomManager.h"

#include "Common/d3dUtil.h"
#include "Logger/Logger.h"
#include "Renderer/RHI/Command/CommandList/CommandList.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Utils/ShaderUtils.h"
#include <algorithm>
#include "Common/d3dx12.h"

using namespace DX12Engine::Renderer; // 本文件仍使用 Renderer 侧类型（设备上下文/命令列表等）

namespace DX12Engine::World {

namespace {

inline uint32_t MipSize(uint32_t base, uint32_t level) {
    const uint32_t v = base >> level;
    return v > 0 ? v : 1u;
}

inline uint32_t GroupsFor(uint32_t size) { return (size + 7u) / 8u; }

void UavBarrier(ID3D12GraphicsCommandList *cmd, ID3D12Resource *res) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    cmd->ResourceBarrier(1, &b);
}

} // namespace

BloomManager &BloomManager::GetInstance() {
    static BloomManager instance;
    return instance;
}

bool BloomManager::Initialize(D3D12DeviceContext *context, Resource::DescriptorHeapCollection *heaps,
                              Resource::HeapTag heapTag) {
    if (m_initialized)
        return true;
    if (!context || !heaps) {
        Logger::Logger::GetInstance()->Error("[Bloom] Initialize: context/heaps 为空");
        return false;
    }
    m_context = context;
    m_heaps = heaps;
    m_heapTag = heapTag;

    if (!CreatePipelines()) {
        Logger::Logger::GetInstance()->Error("[Bloom] 管线创建失败");
        Shutdown();
        return false;
    }

    m_initialized = true;
    Logger::Logger::GetInstance()->Info("[Bloom] initialized: threshold={} knee={} intensity={} upWeight={}",
                                        m_params.threshold, m_params.softKnee, m_params.intensity,
                                        m_params.upsampleWeight);
    return true;
}

bool BloomManager::CreatePipelines() {
    auto *device = m_context->GetDevice();
    if (!device)
        return false;

    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;
#if defined(_DEBUG)
    flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif

    // 三段统一布局：[0]=根常量(8 dwords)，[1]=SRV/UAV 源表（bright 用 t0，其余用 u1），[2]=UAV 目标表(u0)
    auto buildRootSig = [&](bool srcIsSrv, ID3D12RootSignature **out) -> bool {
        CD3DX12_DESCRIPTOR_RANGE srcRange;
        srcRange.Init(srcIsSrv ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1,
                      srcIsSrv ? 0 : 1);
        CD3DX12_DESCRIPTOR_RANGE dstRange;
        dstRange.Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0);

        CD3DX12_ROOT_PARAMETER params[3];
        params[0].InitAsConstants(8, 0, 0, D3D12_SHADER_VISIBILITY_ALL);
        params[1].InitAsDescriptorTable(1, &srcRange, D3D12_SHADER_VISIBILITY_ALL);
        params[2].InitAsDescriptorTable(1, &dstRange, D3D12_SHADER_VISIBILITY_ALL);

        CD3DX12_ROOT_SIGNATURE_DESC desc;
        desc.Init(3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE);

        Microsoft::WRL::ComPtr<ID3DBlob> serialized, errors;
        HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors);
        if (FAILED(hr)) {
            if (errors)
                Logger::Logger::GetInstance()->Error("[Bloom] SerializeRootSignature 失败:\n{}",
                                                     static_cast<const char *>(errors->GetBufferPointer()));
            return false;
        }
        hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                         IID_PPV_ARGS(out));
        return SUCCEEDED(hr);
    };

    auto buildPso = [&](ID3D12RootSignature *rootSig, const char *entry, ID3D12PipelineState **out) -> bool {
        Microsoft::WRL::ComPtr<ID3DBlob> cs, errors;
        HRESULT hr = CompileShaderFromFile(L"Shaders/Bloom.hlsl", entry, "cs_5_0", flags, cs, &errors);
        if (FAILED(hr)) {
            if (errors)
                Logger::Logger::GetInstance()->Error("[Bloom] 编译 {} 失败:\n{}", entry,
                                                     static_cast<const char *>(errors->GetBufferPointer()));
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
        pso.pRootSignature = rootSig;
        pso.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        hr = device->CreateComputePipelineState(&pso, IID_PPV_ARGS(out));
        if (FAILED(hr))
            Logger::Logger::GetInstance()->Error("[Bloom] 创建 PSO({}) 失败 hr=0x{:X}", entry,
                                                 static_cast<unsigned>(hr));
        return SUCCEEDED(hr);
    };

    if (!buildRootSig(true, &m_brightRootSig)) // 源 = sceneColor SRV(t0)
        return false;
    if (!buildPso(m_brightRootSig.Get(), "BrightPass", &m_brightPso))
        return false;

    if (!buildRootSig(false, &m_downRootSig)) // 源 = 上一级 mip UAV(u1)
        return false;
    if (!buildPso(m_downRootSig.Get(), "Downsample", &m_downPso))
        return false;

    if (!buildRootSig(false, &m_upRootSig)) // 源 = 粗一级 mip UAV(u1)
        return false;
    if (!buildPso(m_upRootSig.Get(), "Upsample", &m_upPso))
        return false;

    return true;
}

// `PipelineWarmup.md` §三（2026-12-06）：尺寸就绪时**只建链、不写入**（预热用）。
//   Execute 内部的 EnsureChain 保留作幂等兜底（尺寸变化仍会在当帧重建）。
bool BloomManager::Prepare(uint32_t width, uint32_t height) {
    if (!m_initialized)
        return false;
    return EnsureChain(width, height);
}

bool BloomManager::EnsureChain(uint32_t width, uint32_t height) {
    const uint32_t chainW = std::max(1u, width / 2u); // 半分辨率起点
    const uint32_t chainH = std::max(1u, height / 2u);
    if (m_chain && m_width == chainW && m_height == chainH)
        return true; // 尺寸未变，复用

    ReleaseChain();
    if (!m_heaps)
        return false;

    auto *device = m_context->GetDevice();
    uint32_t mipCount = 1;
    {
        uint32_t w = chainW, h = chainH;
        while (mipCount < kMaxMips && (w > 1 || h > 1)) {
            w = std::max(1u, w >> 1);
            h = std::max(1u, h >> 1);
            ++mipCount;
        }
    }

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = chainW;
    desc.Height = chainH;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = static_cast<UINT16>(mipCount);
    desc.Format = kFormat;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_DEFAULT);
    HRESULT hr = device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                 nullptr, IID_PPV_ARGS(&m_chain));
    if (FAILED(hr) || !m_chain) {
        Logger::Logger::GetInstance()->Error("[Bloom] 链创建失败 {}x{} mips={} hr=0x{:X}", chainW, chainH, mipCount,
                                             static_cast<unsigned>(hr));
        return false;
    }
    m_chain->SetName(L"Bloom_Chain");
    m_width = chainW;
    m_height = chainH;
    m_mipCount = mipCount;

    // SRV：mip0（Tonemap 的 t2）
    m_srvSlot = m_heaps->Allocate(m_heapTag, Resource::PartitionType::Texture);
    if (m_srvSlot == UINT32_MAX)
        return false;
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
        srv.Format = kFormat;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MostDetailedMip = 0;
        srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(
            m_chain.Get(), &srv,
            m_heaps->GetPartitionCpuHandle(Resource::PartitionType::Texture, m_srvSlot, m_heapTag));
        m_srv = m_heaps->GetPartitionGpuHandle(Resource::PartitionType::Texture, m_srvSlot, m_heapTag);
    }

    // UAV：每级一个
    for (uint32_t i = 0; i < mipCount; ++i) {
        m_uavSlots[i] = m_heaps->Allocate(m_heapTag, Resource::PartitionType::Texture);
        if (m_uavSlots[i] == UINT32_MAX)
            return false;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
        uav.Format = kFormat;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uav.Texture2D.MipSlice = i;
        uav.Texture2D.PlaneSlice = 0;
        device->CreateUnorderedAccessView(
            m_chain.Get(), nullptr, &uav,
            m_heaps->GetPartitionCpuHandle(Resource::PartitionType::Texture, m_uavSlots[i], m_heapTag));
        m_uavs[i] = m_heaps->GetPartitionGpuHandle(Resource::PartitionType::Texture, m_uavSlots[i], m_heapTag);
    }

    Logger::Logger::GetInstance()->Info("[Bloom] chain created {}x{} mips={}", chainW, chainH, mipCount);
    return m_srv.ptr != 0;
}

void BloomManager::ReleaseChain() {
    if (m_heaps) {
        if (m_srvSlot != UINT32_MAX)
            m_heaps->Free(m_heapTag, Resource::PartitionType::Texture, m_srvSlot, 0);
        for (uint32_t i = 0; i < kMaxMips; ++i) {
            if (m_uavSlots[i] != UINT32_MAX)
                m_heaps->Free(m_heapTag, Resource::PartitionType::Texture, m_uavSlots[i], 0);
            m_uavSlots[i] = UINT32_MAX;
            m_uavs[i] = {};
        }
    }
    m_srvSlot = UINT32_MAX;
    m_srv = {};
    m_chain.Reset();
    m_mipCount = 0;
    m_width = m_height = 0;
}

void BloomManager::Execute(Renderer::CommandList &cmdList, D3D12_GPU_DESCRIPTOR_HANDLE sceneColorSRV, uint32_t width,
                           uint32_t height) {
    // 守卫诊断：每个原因只报一次，便于区分"系统存在但没有 Dispatch"的具体拦截点
    if (!m_initialized) {
        if (!m_warnedNotInitialized) {
            m_warnedNotInitialized = true;
            Logger::Logger::GetInstance()->Warn(
                "[Bloom] Execute 跳过：管理器未初始化（PSO/根签名创建失败？见初始化日志）");
        }
        return;
    }
    if (width == 0 || height == 0) {
        if (!m_warnedInvalidSize) {
            m_warnedInvalidSize = true;
            Logger::Logger::GetInstance()->Warn("[Bloom] Execute 跳过：视口尺寸非法 {}x{}", width, height);
        }
        return;
    }
    if (sceneColorSRV.ptr == 0) {
        if (!m_warnedSrvNull) {
            m_warnedSrvNull = true;
            Logger::Logger::GetInstance()->Warn("[Bloom] Execute 跳过：sceneColor SRV 为空");
        }
        return;
    }
    ID3D12GraphicsCommandList *cmd = cmdList.Get();
    if (!cmd)
        return;
    if (!EnsureChain(width, height)) {
        if (!m_warnedChainFailed) {
            m_warnedChainFailed = true;
            Logger::Logger::GetInstance()->Warn("[Bloom] Execute 跳过：bloom 链创建失败（描述符不足或资源创建失败）");
        }
        return;
    }

    ID3D12DescriptorHeap *heap = m_heaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, m_heapTag);
    if (!heap) {
        if (!m_warnedHeapNull) {
            m_warnedHeapNull = true;
            Logger::Logger::GetInstance()->Warn("[Bloom] Execute 跳过：取不到 CBV_SRV_UAV 堆（heapTag 不匹配？）");
        }
        return;
    }
    cmd->SetDescriptorHeaps(1, &heap);

    // 整条链一次进入 UAV（所有 mip 都会在链内被写/读），结束后一次恢复 COMMON（规则 10）
    auto toUav = CD3DX12_RESOURCE_BARRIER::Transition(m_chain.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cmd->ResourceBarrier(1, &toUav);

    // ── ① BrightPass：sceneColor → mip0 ──
    {
        const uint32_t mw = MipSize(m_width, 0), mh = MipSize(m_height, 0);
        cmd->SetComputeRootSignature(m_brightRootSig.Get());
        cmd->SetPipelineState(m_brightPso.Get());
        const uint32_t c[8] = {width, height, mw, mh, 0u, 0u, 0u, 0u};
        cmd->SetComputeRoot32BitConstants(0, 8, c, 0);
        // 阈值/软膝是 float，单独再写一次后两个 dword
        const float f[2] = {m_params.threshold, m_params.softKnee};
        cmd->SetComputeRoot32BitConstants(0, 2, f, 4);
        cmd->SetComputeRootDescriptorTable(1, sceneColorSRV);
        cmd->SetComputeRootDescriptorTable(2, m_uavs[0]);
        cmd->Dispatch(GroupsFor(mw), GroupsFor(mh), 1);
        UavBarrier(cmd, m_chain.Get());
    }

    // ── ② 逐级降采样：mip i → mip i+1 ──
    for (uint32_t i = 1; i < m_mipCount; ++i) {
        const uint32_t sw = MipSize(m_width, i - 1), sh = MipSize(m_height, i - 1);
        const uint32_t dw = MipSize(m_width, i), dh = MipSize(m_height, i);
        cmd->SetComputeRootSignature(m_downRootSig.Get());
        cmd->SetPipelineState(m_downPso.Get());
        const uint32_t c[8] = {sw, sh, dw, dh, 0u, 0u, 0u, 0u};
        cmd->SetComputeRoot32BitConstants(0, 8, c, 0);
        cmd->SetComputeRootDescriptorTable(1,
                                           m_uavs[i - 1]); // 2026-12-02 更正：降采样 param 1 在着色器里是 **UAV**（GBV
                                                           // 日志方向：堆 SRV/寄存器 UAV 说明上一轮改反了）
        cmd->SetComputeRootDescriptorTable(2, m_uavs[i]);
        cmd->Dispatch(GroupsFor(dw), GroupsFor(dh), 1);
        UavBarrier(cmd, m_chain.Get());
    }

    // ── ③ 上采样累加：粗层 → 细层（从最粗往最细）──
    for (int32_t i = static_cast<int32_t>(m_mipCount) - 2; i >= 0; --i) {
        const uint32_t sw = MipSize(m_width, static_cast<uint32_t>(i) + 1u);
        const uint32_t sh = MipSize(m_height, static_cast<uint32_t>(i) + 1u);
        const uint32_t dw = MipSize(m_width, static_cast<uint32_t>(i));
        const uint32_t dh = MipSize(m_height, static_cast<uint32_t>(i));
        cmd->SetComputeRootSignature(m_upRootSig.Get());
        cmd->SetPipelineState(m_upPso.Get());
        const uint32_t c[4] = {sw, sh, dw, dh};
        cmd->SetComputeRoot32BitConstants(0, 4, c, 0);
        const float w = m_params.upsampleWeight;
        cmd->SetComputeRoot32BitConstants(0, 1, &w, 4);
        cmd->SetComputeRootDescriptorTable(
            1, m_uavs[static_cast<uint32_t>(i) + 1u]); // 2026-12-02 更正：上采样 param 1 同为 UAV
        cmd->SetComputeRootDescriptorTable(2, m_uavs[static_cast<uint32_t>(i)]);
        cmd->Dispatch(GroupsFor(dw), GroupsFor(dh), 1);
        UavBarrier(cmd, m_chain.Get());
    }

    auto toCommon = CD3DX12_RESOURCE_BARRIER::Transition(m_chain.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                         D3D12_RESOURCE_STATE_COMMON);
    cmd->ResourceBarrier(1, &toCommon);
}

void BloomManager::Shutdown() {
    ReleaseChain();
    m_brightPso.Reset();
    m_brightRootSig.Reset();
    m_downPso.Reset();
    m_downRootSig.Reset();
    m_upPso.Reset();
    m_upRootSig.Reset();
    m_initialized = false;
    m_context = nullptr;
    m_heaps = nullptr;
}

} // namespace DX12Engine::World
