#include "AutoExposureManager.h"

#include "Common/d3dUtil.h" // windows.h + CD3DX12 辅助
#include "Logger/Logger.h"
#include "Renderer/RHI/Command/CommandList/CommandList.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Utils/ShaderUtils.h"
#include "Common/d3dx12.h"
#include <algorithm>
#include <chrono>

using namespace DX12Engine::Renderer; // 本文件仍使用 Renderer 侧类型（设备上下文/命令列表等）

namespace DX12Engine::World {

namespace {

/// 创建 1 个带 SRV + UAV 的小纹理（UAV 供 CS 写，SRV 供采样/消费）；初始 COMMON（规则 8）
bool CreateSmallTexture(ID3D12Device *device, uint32_t w, uint32_t h, DXGI_FORMAT format, const wchar_t *name,
                        ID3D12Resource **outRes) {
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = w;
    desc.Height = h;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_DEFAULT);
    HRESULT hr = device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc,
                                                 D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(outRes));
    if (FAILED(hr) || !*outRes) {
        Logger::Logger::GetInstance()->Error("[AutoExposure] 纹理创建失败 {}x{} fmt={} hr=0x{:X}", w, h,
                                             static_cast<int>(format), static_cast<unsigned>(hr));
        return false;
    }
    (*outRes)->SetName(name);
    return true;
}

bool CreateSrv(ID3D12Device *device, ID3D12Resource *res, DXGI_FORMAT format, D3D12_CPU_DESCRIPTOR_HANDLE cpu) {
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MostDetailedMip = 0;
    srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(res, &srv, cpu);
    return true;
}

bool CreateUav(ID3D12Device *device, ID3D12Resource *res, DXGI_FORMAT format, D3D12_CPU_DESCRIPTOR_HANDLE cpu) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = format;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Texture2D.MipSlice = 0;
    uav.Texture2D.PlaneSlice = 0;
    device->CreateUnorderedAccessView(res, nullptr, &uav, cpu);
    return true;
}

} // namespace

AutoExposureManager &AutoExposureManager::GetInstance() {
    static AutoExposureManager instance;
    return instance;
}

bool AutoExposureManager::Initialize(D3D12DeviceContext *context, Resource::DescriptorHeapCollection *heaps,
                                     Resource::HeapTag heapTag, ID3D12GraphicsCommandList *cmd) {
    (void)cmd; // 适应靶的初值由 Execute 的首帧处理（用测量值当 prev），无需上传
    if (m_initialized)
        return true;
    if (!context || !heaps) {
        Logger::Logger::GetInstance()->Error("[AutoExposure] Initialize: context/heaps 为空");
        return false;
    }
    m_context = context;
    m_heaps = heaps;
    m_heapTag = heapTag;

    // 参数防御性钳制：速度/死区/倍率范围写错会让画面"每秒剧烈跳"，这里统一夹到安全区间
    m_params.key = std::clamp(m_params.key, 0.01f, 2.0f);
    m_params.minScale = std::clamp(m_params.minScale, 0.05f, 1.0f);
    m_params.maxScale = std::clamp(m_params.maxScale, 1.0f, 8.0f);
    if (m_params.minScale > m_params.maxScale)
        std::swap(m_params.minScale, m_params.maxScale);
    m_params.speedBrighten = std::clamp(m_params.speedBrighten, 0.05f, 6.0f); // >6 ≈ 瞬时跟踪，必然割裂
    m_params.speedDarken = std::clamp(m_params.speedDarken, 0.05f, 6.0f);
    m_params.deadbandEV = std::clamp(m_params.deadbandEV, 0.0f, 2.0f);
    m_params.maxStepEV = std::clamp(m_params.maxStepEV, 0.01f, 2.0f);

    if (!CreateResources() || !CreatePipelines()) {
        Logger::Logger::GetInstance()->Error("[AutoExposure] 初始化失败（资源或管线）");
        ReleaseResources();
        return false;
    }

    m_initialized = true;
    Logger::Logger::GetInstance()->Info(
        "[AutoExposure] initialized: lum={}x{} key={} scale=[{},{}] speed=(brighten {}, darken {}) deadband={}EV "
        "maxStep={}EV",
        kLumSize, kLumSize, m_params.key, m_params.minScale, m_params.maxScale, m_params.speedBrighten,
        m_params.speedDarken, m_params.deadbandEV, m_params.maxStepEV);
    return true;
}

bool AutoExposureManager::CreateResources() {
    auto *device = m_context->GetDevice();
    if (!device)
        return false;

    if (!CreateSmallTexture(device, kLumSize, kLumSize, DXGI_FORMAT_R16_FLOAT, L"AutoExposure_Lum", &m_lumTex))
        return false;
    if (!CreateSmallTexture(device, 1, 1, DXGI_FORMAT_R32_FLOAT, L"AutoExposure_Avg", &m_avgTex))
        return false;
    for (int i = 0; i < 2; ++i) {
        if (!CreateSmallTexture(device, 1, 1, DXGI_FORMAT_R32_FLOAT,
                                i == 0 ? L"AutoExposure_Adapt0" : L"AutoExposure_Adapt1", &m_adaptTex[i]))
            return false;
    }

    // ── 描述符：4 SRV + 4 UAV（纹理 UAV 必须走描述符，不能像 buffer 那样用根 UAV）──
    auto allocSrv = [&](uint32_t &slot, D3D12_GPU_DESCRIPTOR_HANDLE &gpu, ID3D12Resource *res, DXGI_FORMAT fmt) {
        slot = m_heaps->Allocate(m_heapTag, Resource::PartitionType::Texture);
        if (slot == UINT32_MAX)
            return false;
        CreateSrv(device, res, fmt, m_heaps->GetPartitionCpuHandle(Resource::PartitionType::Texture, slot, m_heapTag));
        gpu = m_heaps->GetPartitionGpuHandle(Resource::PartitionType::Texture, slot, m_heapTag);
        return gpu.ptr != 0;
    };
    auto allocUav = [&](uint32_t &slot, D3D12_GPU_DESCRIPTOR_HANDLE &gpu, ID3D12Resource *res, DXGI_FORMAT fmt) {
        slot = m_heaps->Allocate(m_heapTag, Resource::PartitionType::Texture);
        if (slot == UINT32_MAX)
            return false;
        CreateUav(device, res, fmt, m_heaps->GetPartitionCpuHandle(Resource::PartitionType::Texture, slot, m_heapTag));
        gpu = m_heaps->GetPartitionGpuHandle(Resource::PartitionType::Texture, slot, m_heapTag);
        return gpu.ptr != 0;
    };

    if (!allocSrv(m_lumSrvSlot, m_lumSrv, m_lumTex.Get(), DXGI_FORMAT_R16_FLOAT))
        return false;
    if (!allocSrv(m_avgSrvSlot, m_avgSrv, m_avgTex.Get(), DXGI_FORMAT_R32_FLOAT))
        return false;
    if (!allocSrv(m_adaptSrvSlot[0], m_adaptSrv[0], m_adaptTex[0].Get(), DXGI_FORMAT_R32_FLOAT))
        return false;
    if (!allocSrv(m_adaptSrvSlot[1], m_adaptSrv[1], m_adaptTex[1].Get(), DXGI_FORMAT_R32_FLOAT))
        return false;

    if (!allocUav(m_lumUavSlot, m_lumUav, m_lumTex.Get(), DXGI_FORMAT_R16_FLOAT))
        return false;
    if (!allocUav(m_avgUavSlot, m_avgUav, m_avgTex.Get(), DXGI_FORMAT_R32_FLOAT))
        return false;
    if (!allocUav(m_adaptUavSlot[0], m_adaptUav[0], m_adaptTex[0].Get(), DXGI_FORMAT_R32_FLOAT))
        return false;
    if (!allocUav(m_adaptUavSlot[1], m_adaptUav[1], m_adaptTex[1].Get(), DXGI_FORMAT_R32_FLOAT))
        return false;

    return true;
}

bool AutoExposureManager::CreatePipelines() {
    auto *device = m_context->GetDevice();
    if (!device)
        return false;

    const D3D_SHADER_MACRO defines[] = {{nullptr, nullptr}};
    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;
#if defined(_DEBUG)
    flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif

    // ── 三段通用：params[0]=根常量(4 dwords)，params[1]=SRV 表，params[2]=UAV 表 ──
    auto buildRootSig = [&](uint32_t srvCount, ID3D12RootSignature **out) -> bool {
        CD3DX12_DESCRIPTOR_RANGE srvRange;
        srvRange.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, srvCount, 0); // t0..tN
        CD3DX12_DESCRIPTOR_RANGE uavRange;
        uavRange.Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0); // u0

        CD3DX12_ROOT_PARAMETER params[3];
        params[0].InitAsConstants(8, 0, 0, D3D12_SHADER_VISIBILITY_ALL); // 8 dwords（dt/速度×2/死区/步进 + pad）
        params[1].InitAsDescriptorTable(1, &srvRange, D3D12_SHADER_VISIBILITY_ALL);
        params[2].InitAsDescriptorTable(1, &uavRange, D3D12_SHADER_VISIBILITY_ALL);

        CD3DX12_ROOT_SIGNATURE_DESC desc;
        desc.Init(3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE);

        Microsoft::WRL::ComPtr<ID3DBlob> serialized, errors;
        HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors);
        if (FAILED(hr)) {
            if (errors)
                Logger::Logger::GetInstance()->Error("[AutoExposure] SerializeRootSignature 失败:\n{}",
                                                     static_cast<const char *>(errors->GetBufferPointer()));
            return false;
        }
        hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                         IID_PPV_ARGS(out));
        return SUCCEEDED(hr);
    };

    auto buildPso = [&](ID3D12RootSignature *rootSig, const char *entry, ID3D12PipelineState **out) -> bool {
        Microsoft::WRL::ComPtr<ID3DBlob> cs, errors;
        HRESULT hr = CompileShaderFromFile(L"Shaders/AutoExposure.cs.hlsl", entry, "cs_5_0", flags, cs, &errors);
        if (FAILED(hr)) {
            if (errors)
                Logger::Logger::GetInstance()->Error("[AutoExposure] 编译 {} 失败:\n{}", entry,
                                                     static_cast<const char *>(errors->GetBufferPointer()));
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
        pso.pRootSignature = rootSig;
        pso.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        hr = device->CreateComputePipelineState(&pso, IID_PPV_ARGS(out));
        if (FAILED(hr))
            Logger::Logger::GetInstance()->Error("[AutoExposure] 创建 PSO({}) 失败 hr=0x{:X}", entry,
                                                 static_cast<unsigned>(hr));
        return SUCCEEDED(hr);
    };

    if (!buildRootSig(1, &m_downsampleRootSig))
        return false;
    if (!buildPso(m_downsampleRootSig.Get(), "LuminanceDownsample", &m_downsamplePso))
        return false;

    if (!buildRootSig(1, &m_averageRootSig))
        return false;
    if (!buildPso(m_averageRootSig.Get(), "LuminanceAverage", &m_averagePso))
        return false;

    if (!buildRootSig(2, &m_adaptRootSig)) // t0 = 本帧测量值，t1 = 上一帧适应值
        return false;
    if (!buildPso(m_adaptRootSig.Get(), "AdaptExposure", &m_adaptPso))
        return false;

    return true;
}

void AutoExposureManager::Execute(Renderer::CommandList &cmdList, D3D12_GPU_DESCRIPTOR_HANDLE sceneColorSRV, uint32_t width,
                                  uint32_t height, float deltaTime) {
    if (!m_initialized || !m_heaps || width == 0 || height == 0 || sceneColorSRV.ptr == 0)
        return;
    ID3D12GraphicsCommandList *cmd = cmdList.Get();
    if (!cmd)
        return;

    // deltaTime <= 0 时内部计时（避免系统层再传时间依赖）
    if (deltaTime <= 0.0f) {
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now.time_since_epoch()).count();
        deltaTime = (m_lastTimeSeconds > 0.0) ? static_cast<float>(seconds - m_lastTimeSeconds) : 0.0f;
        m_lastTimeSeconds = seconds;
    }
    if (deltaTime <= 0.0f)
        deltaTime = 1.0f / 60.0f; // 首帧兜底

    auto barrier = [&](ID3D12Resource *res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        if (!res)
            return;
        auto b = CD3DX12_RESOURCE_BARRIER::Transition(res, from, to);
        cmd->ResourceBarrier(1, &b);
    };

    // 描述符堆（SRV/UAV 同堆域，规则 17）
    ID3D12DescriptorHeap *heap = m_heaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, m_heapTag);
    if (!heap)
        return;
    cmd->SetDescriptorHeaps(1, &heap);

    const uint32_t prevIdx = m_adaptIndex;
    const uint32_t curIdx = 1u - m_adaptIndex;

    // ── ① 亮度降采样：sceneColor → 64×64 对数亮度 ──
    barrier(m_lumTex.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cmd->SetComputeRootSignature(m_downsampleRootSig.Get());
    cmd->SetPipelineState(m_downsamplePso.Get());
    {
        const uint32_t c[4] = {width, height, kLumSize, kLumSize};
        cmd->SetComputeRoot32BitConstants(0, 4, c, 0);
    }
    cmd->SetComputeRootDescriptorTable(1, sceneColorSRV);
    cmd->SetComputeRootDescriptorTable(2, m_lumUav);
    cmd->Dispatch((kLumSize + 7) / 8, (kLumSize + 7) / 8, 1);
    barrier(m_lumTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    // ── ② 对数均值 → 1×1 几何平均亮度 ──
    barrier(m_avgTex.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cmd->SetComputeRootSignature(m_averageRootSig.Get());
    cmd->SetPipelineState(m_averagePso.Get());
    {
        const uint32_t c[4] = {kLumSize, kLumSize, 0u, 0u};
        cmd->SetComputeRoot32BitConstants(0, 4, c, 0);
    }
    cmd->SetComputeRootDescriptorTable(1, m_lumSrv);
    cmd->SetComputeRootDescriptorTable(2, m_avgUav);
    cmd->Dispatch(1, 1, 1);
    barrier(m_avgTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    // ── ③ 时域适应（首帧用"本帧测量值"当 prev，避免读未初始化内存）──
    const bool firstFrame = m_firstFrame;
    const D3D12_GPU_DESCRIPTOR_HANDLE prevSrv = firstFrame ? m_avgSrv : m_adaptSrv[prevIdx];
    ID3D12Resource *prevRes = firstFrame ? m_avgTex.Get() : m_adaptTex[prevIdx].Get();

    if (!firstFrame)
        barrier(prevRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(m_adaptTex[curIdx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    cmd->SetComputeRootSignature(m_adaptRootSig.Get());
    cmd->SetPipelineState(m_adaptPso.Get());
    {
        // 8 dwords：dt / speedBrighten / speedDarken / deadbandEV / maxStepEV / pad×3
        const float c[8] = {deltaTime, m_params.speedBrighten, m_params.speedDarken, m_params.deadbandEV,
                            m_params.maxStepEV, 0.0f, 0.0f, 0.0f};
        cmd->SetComputeRoot32BitConstants(0, 8, c, 0);
    }
    cmd->SetComputeRootDescriptorTable(1, firstFrame ? m_avgSrv : m_adaptSrv[prevIdx]);
    cmd->SetComputeRootDescriptorTable(2, m_adaptUav[curIdx]);
    cmd->Dispatch(1, 1, 1);

    // ── 出口对称恢复（规则 10）：本 pass 内转入的状态全部转回 COMMON ──
    barrier(m_adaptTex[curIdx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    barrier(m_lumTex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    barrier(m_avgTex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (!firstFrame)
        barrier(prevRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);

    m_adaptIndex = curIdx;
    m_firstFrame = false;
    (void)prevSrv;
}

void AutoExposureManager::ReleaseResources() {
    if (m_heaps) {
        auto freeSlot = [&](uint32_t slot) {
            if (slot != UINT32_MAX)
                m_heaps->Free(m_heapTag, Resource::PartitionType::Texture, slot, 0);
        };
        freeSlot(m_lumSrvSlot);
        freeSlot(m_avgSrvSlot);
        freeSlot(m_adaptSrvSlot[0]);
        freeSlot(m_adaptSrvSlot[1]);
        freeSlot(m_lumUavSlot);
        freeSlot(m_avgUavSlot);
        freeSlot(m_adaptUavSlot[0]);
        freeSlot(m_adaptUavSlot[1]);
    }
    m_lumSrvSlot = m_avgSrvSlot = m_lumUavSlot = m_avgUavSlot = UINT32_MAX;
    m_adaptSrvSlot[0] = m_adaptSrvSlot[1] = m_adaptUavSlot[0] = m_adaptUavSlot[1] = UINT32_MAX;
    m_lumSrv = m_avgSrv = m_lumUav = m_avgUav = {};
    m_adaptSrv[0] = m_adaptSrv[1] = m_adaptUav[0] = m_adaptUav[1] = {};

    m_lumTex.Reset();
    m_avgTex.Reset();
    m_adaptTex[0].Reset();
    m_adaptTex[1].Reset();
    m_downsamplePso.Reset();
    m_downsampleRootSig.Reset();
    m_averagePso.Reset();
    m_averageRootSig.Reset();
    m_adaptPso.Reset();
    m_adaptRootSig.Reset();
    m_adaptIndex = 0;
    m_firstFrame = true;
}

void AutoExposureManager::Shutdown() {
    ReleaseResources();
    m_initialized = false;
    m_context = nullptr;
    m_heaps = nullptr;
}

} // namespace DX12Engine::World
