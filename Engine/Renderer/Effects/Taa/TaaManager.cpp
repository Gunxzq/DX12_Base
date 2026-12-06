#include "TaaManager.h"

#include "Common/d3dUtil.h"
#include "Logger/Logger.h"
#include "Renderer/RHI/Command/CommandList/CommandList.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Utils/ShaderUtils.h"
#include <algorithm>
#include <cstring>
#include "Common/d3dx12.h"

namespace DX12Engine::Renderer {

namespace {
inline uint32_t GroupsFor(uint32_t size) { return (size + 7u) / 8u; }
} // namespace

TaaManager &TaaManager::GetInstance() {
    static TaaManager instance;
    return instance;
}

bool TaaManager::Initialize(D3D12DeviceContext *context, Resource::DescriptorHeapCollection *heaps,
                            Resource::HeapTag heapTag) {
    if (m_initialized)
        return true;
    if (!context || !heaps) {
        Logger::Logger::GetInstance()->Error("[TAA] Initialize: context/heaps 为空");
        return false;
    }
    m_context = context;
    m_heaps = heaps;
    m_heapTag = heapTag;

    if (!CreatePipeline()) {
        Logger::Logger::GetInstance()->Error("[TAA] 管线创建失败");
        Shutdown();
        return false;
    }

    m_initialized = true;
    Logger::Logger::GetInstance()->Info(
        "[TAA] initialized: blendWeight={} depthTol={} sharpen={} varianceGamma={} normalTol={}", m_params.blendWeight,
        m_params.depthTol, m_params.sharpen, m_params.varianceGamma, m_params.normalTol);
    return true;
}

bool TaaManager::CreatePipeline() {
    auto *device = m_context->GetDevice();
    if (!device)
        return false;

    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;
#if defined(_DEBUG)
    flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif

    // 根签名：[0]=48 root constants
    //   SRV: t0 当前色 / t1 历史色 / t2 当前深度 / t3 当前法线 / t4 历史深度 / t5 历史法线
    //   UAV: u0 输出色 / u1 输出深度 / u2 输出法线
    {
        CD3DX12_DESCRIPTOR_RANGE srvs[9];
        srvs[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
        srvs[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1);
        srvs[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2);
        srvs[3].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3);
        srvs[4].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 4);
        srvs[5].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 5);
        srvs[6].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 6); // 材质（粗糙度，判断"反光像素"）
        srvs[7].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 7); // SSR 命中掩码（alpha）
        srvs[8].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 8); // 速度缓冲（P3）
        CD3DX12_DESCRIPTOR_RANGE uavs[3];
        uavs[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0);
        uavs[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1);
        uavs[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 2);

        CD3DX12_ROOT_PARAMETER params[13];
        params[0].InitAsConstants(52, 0, 0, D3D12_SHADER_VISIBILITY_ALL);
        for (int i = 0; i < 9; ++i)
            params[1 + i].InitAsDescriptorTable(1, &srvs[i], D3D12_SHADER_VISIBILITY_ALL);
        for (int i = 0; i < 3; ++i)
            params[10 + i].InitAsDescriptorTable(1, &uavs[i], D3D12_SHADER_VISIBILITY_ALL);

        // 规则 6：着色器用到 gSamplerLinearClamp(s0)，根签名必须声明
        CD3DX12_STATIC_SAMPLER_DESC sampler(0, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                            D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);

        CD3DX12_ROOT_SIGNATURE_DESC desc;
        desc.Init(13, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE);

        Microsoft::WRL::ComPtr<ID3DBlob> serialized, errors;
        HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors);
        if (FAILED(hr)) {
            if (errors)
                Logger::Logger::GetInstance()->Error("[TAA] SerializeRootSignature 失败:\n{}",
                                                     static_cast<const char *>(errors->GetBufferPointer()));
            return false;
        }
        hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                         IID_PPV_ARGS(&m_rootSig));
        if (FAILED(hr))
            return false;
    }

    Microsoft::WRL::ComPtr<ID3DBlob> cs, errors;
    HRESULT hr = CompileShaderFromFile(L"Shaders/Taa.cs.hlsl", "CSMain", "cs_5_0", flags, cs, &errors);
    if (FAILED(hr)) {
        if (errors)
            Logger::Logger::GetInstance()->Error("[TAA] 编译 CSMain 失败:\n{}",
                                                 static_cast<const char *>(errors->GetBufferPointer()));
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
    pso.pRootSignature = m_rootSig.Get();
    pso.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    hr = device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_pso));
    if (FAILED(hr)) {
        Logger::Logger::GetInstance()->Error("[TAA] CreateComputePipelineState 失败 hr=0x{:X}",
                                             static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

// `PipelineWarmup.md` §三（2026-12-06）：尺寸就绪时**只建历史纹理、不写内容**（预热用）。
//   EnsureHistory 新建时即置 `m_historyValid=false` → 首帧 Execute 走无历史分支（当前帧直出）。
bool TaaManager::Prepare(uint32_t width, uint32_t height) {
    if (!m_initialized)
        return false;
    return EnsureHistory(width, height);
}

bool TaaManager::EnsureHistory(uint32_t width, uint32_t height) {
    // 2026-12-02 #921 修复：先尝试释放"退役时刻之后的完成 fence 已推进"的旧历史纹理
    ReleaseRetiredIfSafe();

    if (m_history[0] && m_width == width && m_height == height)
        return true; // 同尺寸不重建（原有行为保留）

    // 尺寸变化才重建：旧资源**退役**（描述符槽立即回收、资源延迟释放），
    // 不能像原来那样 ReleaseHistory() 直接 Reset —— 已录制/已提交的命令列表仍引用它们 → #921
    RetireCurrentHistory();
    if (!m_heaps)
        return false;

    auto *device = m_context->GetDevice();

    auto createTex = [&](DXGI_FORMAT fmt, const wchar_t *name, Microsoft::WRL::ComPtr<ID3D12Resource> &out) -> bool {
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = fmt;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_DEFAULT);
        // 注意：out 是 ComPtr 引用，用 GetAddressOf() 得到 ID3D12Resource**，IID_PPV_ARGS 才能正确展开
        HRESULT hr =
            device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                            nullptr, IID_PPV_ARGS(out.GetAddressOf()));
        if (FAILED(hr) || !out) {
            Logger::Logger::GetInstance()->Error("[TAA] 纹理创建失败 {}x{} fmt={} hr=0x{:X}", width, height,
                                                 static_cast<int>(fmt), static_cast<unsigned>(hr));
            return false;
        }
        out->SetName(name);
        return true;
    };

    auto makeSrv = [&](ID3D12Resource *res, DXGI_FORMAT fmt, uint32_t &slot,
                       D3D12_GPU_DESCRIPTOR_HANDLE &handle) -> bool {
        slot = m_heaps->Allocate(m_heapTag, Resource::PartitionType::Texture);
        if (slot == UINT32_MAX)
            return false;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
        srv.Format = fmt;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(
            res, &srv, m_heaps->GetPartitionCpuHandle(Resource::PartitionType::Texture, slot, m_heapTag));
        handle = m_heaps->GetPartitionGpuHandle(Resource::PartitionType::Texture, slot, m_heapTag);
        return handle.ptr != 0;
    };

    auto makeUav = [&](ID3D12Resource *res, DXGI_FORMAT fmt, uint32_t &slot,
                       D3D12_GPU_DESCRIPTOR_HANDLE &handle) -> bool {
        slot = m_heaps->Allocate(m_heapTag, Resource::PartitionType::Texture);
        if (slot == UINT32_MAX)
            return false;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
        uav.Format = fmt;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uav.Texture2D.MipSlice = 0;
        device->CreateUnorderedAccessView(
            res, nullptr, &uav, m_heaps->GetPartitionCpuHandle(Resource::PartitionType::Texture, slot, m_heapTag));
        handle = m_heaps->GetPartitionGpuHandle(Resource::PartitionType::Texture, slot, m_heapTag);
        return handle.ptr != 0;
    };

    for (int i = 0; i < 2; ++i) {
        // 颜色历史
        if (!createTex(kFormat, i == 0 ? L"TAA_History0" : L"TAA_History1", m_history[i]))
            return false;
        if (!makeSrv(m_history[i].Get(), kFormat, m_srvSlot[i], m_srv[i]))
            return false;
        if (!makeUav(m_history[i].Get(), kFormat, m_uavSlot[i], m_uav[i]))
            return false;
        // 深度历史（P2：深度视差剔除）
        if (!createTex(kDepthFormat, i == 0 ? L"TAA_Depth0" : L"TAA_Depth1", m_depthHistory[i]))
            return false;
        if (!makeSrv(m_depthHistory[i].Get(), kDepthFormat, m_depthSrvSlot[i], m_depthSrv[i]))
            return false;
        if (!makeUav(m_depthHistory[i].Get(), kDepthFormat, m_depthUavSlot[i], m_depthUav[i]))
            return false;
        // 法线历史（P2：法线点积剔除）
        if (!createTex(kNormalFormat, i == 0 ? L"TAA_Normal0" : L"TAA_Normal1", m_normalHistory[i]))
            return false;
        if (!makeSrv(m_normalHistory[i].Get(), kNormalFormat, m_normalSrvSlot[i], m_normalSrv[i]))
            return false;
        if (!makeUav(m_normalHistory[i].Get(), kNormalFormat, m_normalUavSlot[i], m_normalUav[i]))
            return false;
    }

    m_width = width;
    m_height = height;
    m_writeIndex = 0;
    m_historyValid = false; // 刚重建：首帧丢弃历史
    Logger::Logger::GetInstance()->Info("[TAA] history created {}x{} (color/depth/normal ping-pong)", width, height);
    return true;
}

// 2026-12-02 #921 修复：把当前历史纹理"退役"——
//   描述符槽立即回收（本次调用马上会重新分配），资源本身**不 Reset**（命令列表可能仍引用），
//   移入 m_retired 并记录退役时刻的完成 fence；由 ReleaseRetiredIfSafe 在 fence 推进后释放。
void TaaManager::RetireCurrentHistory() {
    if (m_heaps) {
        for (int i = 0; i < 2; ++i) {
            auto freeSlot = [&](uint32_t &slot) {
                if (slot != UINT32_MAX)
                    m_heaps->Free(m_heapTag, Resource::PartitionType::Texture, slot, 0);
                slot = UINT32_MAX;
            };
            freeSlot(m_srvSlot[i]);
            freeSlot(m_uavSlot[i]);
            freeSlot(m_depthSrvSlot[i]);
            freeSlot(m_depthUavSlot[i]);
            freeSlot(m_normalSrvSlot[i]);
            freeSlot(m_normalUavSlot[i]);
            m_srv[i] = m_uav[i] = m_depthSrv[i] = m_depthUav[i] = m_normalSrv[i] = m_normalUav[i] = {};
        }
    }

    for (int i = 0; i < 2; ++i) {
        if (m_history[i])
            m_retired.push_back(std::move(m_history[i]));
        if (m_depthHistory[i])
            m_retired.push_back(std::move(m_depthHistory[i]));
        if (m_normalHistory[i])
            m_retired.push_back(std::move(m_normalHistory[i]));
    }
    if (!m_retired.empty() && m_context) {
        m_retiredFence = m_context->GetCommandManager().GetCompletedFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
        m_hasRetired = true;
    }

    m_width = m_height = 0;
    m_writeIndex = 0;
    m_historyValid = false;
}

void TaaManager::ReleaseRetiredIfSafe() {
    if (!m_hasRetired || m_retired.empty() || !m_context)
        return;
    // 退役之后必须至少有**一帧真正完成**（完成 fence 越过退役点），旧资源才可安全释放。
    const uint64_t completed = m_context->GetCommandManager().GetCompletedFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
    if (completed <= m_retiredFence)
        return;
    m_retired.clear();
    m_hasRetired = false;
}

void TaaManager::ReleaseHistory() {
    if (m_heaps) {
        for (int i = 0; i < 2; ++i) {
            auto freeSlot = [&](uint32_t &slot) {
                if (slot != UINT32_MAX)
                    m_heaps->Free(m_heapTag, Resource::PartitionType::Texture, slot, 0);
                slot = UINT32_MAX;
            };
            freeSlot(m_srvSlot[i]);
            freeSlot(m_uavSlot[i]);
            freeSlot(m_depthSrvSlot[i]);
            freeSlot(m_depthUavSlot[i]);
            freeSlot(m_normalSrvSlot[i]);
            freeSlot(m_normalUavSlot[i]);
            m_srv[i] = m_uav[i] = m_depthSrv[i] = m_depthUav[i] = m_normalSrv[i] = m_normalUav[i] = {};
        }
    }
    m_history[0].Reset();
    m_history[1].Reset();
    m_depthHistory[0].Reset();
    m_depthHistory[1].Reset();
    m_normalHistory[0].Reset();
    m_normalHistory[1].Reset();
    m_width = m_height = 0;
    m_writeIndex = 0;
    m_historyValid = false;
    // 2026-12-02 #921 修复配套：关停路径彻底释放退役列表（此处设备已等待空闲）
    m_retired.clear();
    m_hasRetired = false;
    m_retiredFence = 0;
}

void TaaManager::Execute(CommandList &cmdList, D3D12_GPU_DESCRIPTOR_HANDLE currentColorSRV,
                         D3D12_GPU_DESCRIPTOR_HANDLE depthSRV, D3D12_GPU_DESCRIPTOR_HANDLE currentNormalSRV,
                         D3D12_GPU_DESCRIPTOR_HANDLE materialSRV, D3D12_GPU_DESCRIPTOR_HANDLE ssrMaskSRV,
                         D3D12_GPU_DESCRIPTOR_HANDLE velocitySRV, uint32_t width, uint32_t height,
                         const float invViewProjRowMajor[16], const float prevViewProjRowMajor[16], float jitterU,
                         float jitterV, float prevJitterU, float prevJitterV, bool resetHistory) {
    if (!m_initialized || width == 0 || height == 0 || currentColorSRV.ptr == 0 || depthSRV.ptr == 0 ||
        currentNormalSRV.ptr == 0 || materialSRV.ptr == 0 || ssrMaskSRV.ptr == 0 || velocitySRV.ptr == 0)
        return;
    ID3D12GraphicsCommandList *cmd = cmdList.Get();
    if (!cmd)
        return;
    if (!EnsureHistory(width, height))
        return;

    ID3D12DescriptorHeap *heap = m_heaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, m_heapTag);
    if (!heap)
        return;
    cmd->SetDescriptorHeaps(1, &heap);

    const uint32_t writeIdx = m_writeIndex;
    const uint32_t readIdx = 1u - writeIdx;
    const bool useHistory = m_historyValid && !resetHistory;

    // ── 48 dwords 根常量（与 Taa.cs.hlsl 的 cbuffer 严格对齐）──
    uint32_t bits[52] = {};
    std::memcpy(&bits[0], invViewProjRowMajor, sizeof(float) * 16);   // 0..15
    std::memcpy(&bits[16], prevViewProjRowMajor, sizeof(float) * 16); // 16..31
    const uint32_t sizeBits[2] = {width, height};
    std::memcpy(&bits[32], sizeBits, sizeof(uint32_t) * 2); // 32,33
    const float jitterUV[2] = {jitterU, jitterV};
    const float prevJitterUV[2] = {prevJitterU, prevJitterV};
    const float invSize[2] = {1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height)};
    std::memcpy(&bits[34], jitterUV, sizeof(float) * 2);     // 34,35
    std::memcpy(&bits[36], prevJitterUV, sizeof(float) * 2); // 36,37
    std::memcpy(&bits[38], invSize, sizeof(float) * 2);      // 38,39
    const float blend = m_params.blendWeight;
    const float depthTol = m_params.depthTol;
    const uint32_t reset = useHistory ? 0u : 1u;
    const float sharpen = m_params.sharpen;
    const float varianceGamma = m_params.varianceGamma;
    const float normalTol = m_params.normalTol;
    std::memcpy(&bits[40], &blend, sizeof(float));    // 40
    std::memcpy(&bits[41], &depthTol, sizeof(float)); // 41
    std::memcpy(&bits[42], &reset, sizeof(uint32_t)); // 42
    // 43 = pad
    std::memcpy(&bits[44], &sharpen, sizeof(float));       // 44
    std::memcpy(&bits[45], &varianceGamma, sizeof(float)); // 45
    std::memcpy(&bits[46], &normalTol, sizeof(float));     // 46
    // 47 = pad
    const float ssrRoughnessThreshold = m_params.ssrRoughnessThreshold;
    std::memcpy(&bits[48], &ssrRoughnessThreshold, sizeof(float)); // 48（SSR 反光阈值）
    // 49..51 = pad

    auto barrier = [&](ID3D12Resource *res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        auto b = CD3DX12_RESOURCE_BARRIER::Transition(res, from, to);
        cmd->ResourceBarrier(1, &b);
    };

    // 当前帧写入目标（颜色/深度/法线）→ UAV
    barrier(m_history[writeIdx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(m_depthHistory[writeIdx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(m_normalHistory[writeIdx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // 上一帧历史 → SRV 读取
    if (useHistory) {
        barrier(m_history[readIdx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barrier(m_depthHistory[readIdx].Get(), D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barrier(m_normalHistory[readIdx].Get(), D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    cmd->SetComputeRootSignature(m_rootSig.Get());
    cmd->SetPipelineState(m_pso.Get());
    cmd->SetComputeRoot32BitConstants(0, 52, bits, 0);
    cmd->SetComputeRootDescriptorTable(1, currentColorSRV);
    cmd->SetComputeRootDescriptorTable(2, useHistory ? m_srv[readIdx] : currentColorSRV);
    cmd->SetComputeRootDescriptorTable(3, depthSRV);
    cmd->SetComputeRootDescriptorTable(4, currentNormalSRV);
    // 无历史时用当前帧资源占位（shader 中 gReset=1 不会采样它们）
    cmd->SetComputeRootDescriptorTable(5, useHistory ? m_depthSrv[readIdx] : depthSRV);
    cmd->SetComputeRootDescriptorTable(6, useHistory ? m_normalSrv[readIdx] : currentNormalSRV);
    cmd->SetComputeRootDescriptorTable(7, materialSRV); // t6：粗糙度（判断反光像素）
    cmd->SetComputeRootDescriptorTable(8, ssrMaskSRV);  // t7：SSR 命中掩码（alpha）
    cmd->SetComputeRootDescriptorTable(9, velocitySRV); // t8：速度缓冲（P3）
    cmd->SetComputeRootDescriptorTable(10, m_uav[writeIdx]);
    cmd->SetComputeRootDescriptorTable(11, m_depthUav[writeIdx]);
    cmd->SetComputeRootDescriptorTable(12, m_normalUav[writeIdx]);
    cmd->Dispatch(GroupsFor(width), GroupsFor(height), 1);

    // 出口对称恢复（规则 10）
    barrier(m_history[writeIdx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    barrier(m_depthHistory[writeIdx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    barrier(m_normalHistory[writeIdx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    if (useHistory) {
        barrier(m_history[readIdx].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        barrier(m_depthHistory[readIdx].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COMMON);
        barrier(m_normalHistory[readIdx].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COMMON);
    }

    m_historyValid = true;
    m_writeIndex = readIdx; // 下一帧写到另一块（本帧结果变成"上一帧历史"）
}

void TaaManager::Shutdown() {
    ReleaseHistory();
    m_pso.Reset();
    m_rootSig.Reset();
    m_initialized = false;
    m_context = nullptr;
    m_heaps = nullptr;
}

} // namespace DX12Engine::Renderer
