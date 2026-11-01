#include "CullingRenderer.h"
#include "Common/d3dUtil.h"
#include "CullingLayer.h"
#include "Logger/Logger.h"
#include "Renderer/RenderItemBuilder/OpaqueRenderItemBuilder.h"
#include "Renderer/Utils/ShaderUtils.h"
#include <cassert>
#include <cstring>
#include <intrin.h>

using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;

namespace DX12Engine {
namespace CullingLayer {

void CullingRenderer::Initialize(ID3D12Device *device, Resource::DescriptorHeapCollection *descHeaps,
                                 Resource::HeapTag heapTag) {
    m_device = device;
    m_descHeaps = descHeaps;
    m_heapTag = heapTag;
    m_initialized = (device != nullptr && descHeaps != nullptr);
    if (m_initialized) {

        // 阶段一：剔除 + 计数
        CreateCullingPSO();
        // 阶段二：前缀和
        CreatePrefixSumPSO();
        // 阶段三：填充紧凑列表
        CreateCompactPSO();
    }
}

void CullingRenderer::Shutdown() {

    m_computeRootSig.Reset();
    m_computePSO.Reset();

    m_prefixSumRootSig.Reset();
    m_prefixSumPSO.Reset();

    m_compactRootSig.Reset();
    m_compactPSO.Reset();

    m_device = nullptr;
    m_descHeaps = nullptr;
    m_initialized = false;
}

void CullingRenderer::BeginFrame(Renderer::CommandList &cmd, const CullingPassContext &ctx) {
    if (!m_initialized || !cmd.Get() || !m_descHeaps)
        return;

    auto *native = cmd.Get();

    // 绑定描述符堆（全局状态，不随根签名切换失效）
    ID3D12DescriptorHeap *heaps[] = {m_descHeaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, m_heapTag)};
    native->SetDescriptorHeaps(1, heaps);

    // 诊断（2026-11-01，节流 120 帧）：确认剔除命令列表确实绑过描述符堆。
    // 这条日志若始终不出现，就说明 BeginFrame 无人调用 → 根描述符表绑定必然 #708/#646。
    m_heapBound = true;
    {
        static uint32_t s_heapBoundDiag = 0;
        if ((++s_heapBoundDiag % 120) == 1) {
            Logger::Logger::GetInstance()->Info("[CullingRenderer][Diag] BeginFrame: 已绑定 CBV_SRV_UAV 堆 tag={}",
                                                static_cast<uint32_t>(m_heapTag));
            // 日志配置 FlushLevel=Error，异步 logger 只在 Error 级刷盘；
            // 崩溃（访问违例）会丢弃队列里的 info/warn，故诊断点手动 flush（仅节流点，成本可忽略）
            Logger::Logger::GetInstance()->Flush();
        }
    }

    // 执行静态命令数据 COPY
    if (ctx.drawCommandsUploadRes && ctx.drawCommandsUAVRes && ctx.drawCommandsCount > 0) {
        // 2.1 目标 UAV 先切到 Copy Destination
        D3D12_RESOURCE_BARRIER bToCopy = CD3DX12_RESOURCE_BARRIER::Transition(
            ctx.drawCommandsUAVRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        native->ResourceBarrier(1, &bToCopy);

        // 2.2 计算源/目标偏移（RingBuffer 段可能在资源内部非零偏移）
        const uint64_t dstOffset = ctx.drawCommandsUAVAddr - ctx.drawCommandsUAVRes->GetGPUVirtualAddress();
        const uint64_t srcOffset = ctx.drawCommandsUploadAddr - ctx.drawCommandsUploadRes->GetGPUVirtualAddress();

        // 2.3 录制 Copy
        native->CopyBufferRegion(ctx.drawCommandsUAVRes, dstOffset, ctx.drawCommandsUploadRes, srcOffset,
                                 ctx.drawCommandsCount * sizeof(OpaqueIndirectCommand));

        // 2.4 目标 UAV 从 Copy Destination 切回 UAV 状态
        D3D12_RESOURCE_BARRIER bToUav = CD3DX12_RESOURCE_BARRIER::Transition(
            ctx.drawCommandsUAVRes, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        native->ResourceBarrier(1, &bToUav);
    }

    // 清零 GroupCounts 和 VisibleCount (UAV)
    if (ctx.drawCommandsCount > 0) {

        if (ctx.zeroCountsUploadRes && ctx.groupCountsRes && ctx.visibleCountRes) {
            D3D12_RESOURCE_BARRIER bToCopy[2] = {
                CD3DX12_RESOURCE_BARRIER::Transition(ctx.groupCountsRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                     D3D12_RESOURCE_STATE_COPY_DEST),
                CD3DX12_RESOURCE_BARRIER::Transition(ctx.visibleCountRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                     D3D12_RESOURCE_STATE_COPY_DEST),
            };
            native->ResourceBarrier(2, bToCopy);
            native->CopyBufferRegion(ctx.groupCountsRes, 0, ctx.zeroCountsUploadRes, 0,
                                     ctx.drawCommandsCount * sizeof(uint32_t));
            native->CopyBufferRegion(ctx.visibleCountRes, 0, ctx.zeroCountsUploadRes, 0, sizeof(uint32_t));
            D3D12_RESOURCE_BARRIER bToUav[2] = {
                CD3DX12_RESOURCE_BARRIER::Transition(ctx.groupCountsRes, D3D12_RESOURCE_STATE_COPY_DEST,
                                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                CD3DX12_RESOURCE_BARRIER::Transition(ctx.visibleCountRes, D3D12_RESOURCE_STATE_COPY_DEST,
                                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            };
            native->ResourceBarrier(2, bToUav);
        }
    }

    //  HZB 入口屏障 (COMMON -> NPSR)
    if (ctx.hzbRes) {
        D3D12_RESOURCE_BARRIER bHzbIn = CD3DX12_RESOURCE_BARRIER::Transition(
            ctx.hzbRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        native->ResourceBarrier(1, &bHzbIn);
    }
}

void CullingRenderer::EndFrame(Renderer::CommandList &cmd, const CullingPassContext &ctx) {
    if (!m_initialized || !cmd.Get())
        return;

    auto *native = cmd.Get();

    // HZB 出口屏障 (NPSR -> COMMON)
    if (ctx.hzbRes) {
        D3D12_RESOURCE_BARRIER bHzbOut = CD3DX12_RESOURCE_BARRIER::Transition(
            ctx.hzbRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        native->ResourceBarrier(1, &bHzbOut);
    }

    // ── 诊断回读（2026-11-01）：把本帧的剔除结果拷进 READBACK staging ──
    // 布局（uint32）：[0]=visibleCount，[1..1+N)=groupCounts，[1+N..1+2N)=groupOffsets
    // 这一步只是观测，不改变任何渲染行为；用与其它资源相同的对称屏障规则（UAV→COPY_SOURCE→UAV）。
    if (ctx.diagReadbackRes && ctx.visibleCountRes && ctx.groupCountsRes && ctx.groupOffsetsRes &&
        ctx.drawCommandsCount > 0) {
        const uint32_t n = ctx.drawCommandsCount < CullingResourceManager::kDiagMaxCmd
                               ? ctx.drawCommandsCount
                               : CullingResourceManager::kDiagMaxCmd;

        D3D12_RESOURCE_BARRIER toCopy[3] = {
            CD3DX12_RESOURCE_BARRIER::Transition(ctx.visibleCountRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                 D3D12_RESOURCE_STATE_COPY_SOURCE),
            CD3DX12_RESOURCE_BARRIER::Transition(ctx.groupCountsRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                 D3D12_RESOURCE_STATE_COPY_SOURCE),
            CD3DX12_RESOURCE_BARRIER::Transition(ctx.groupOffsetsRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                 D3D12_RESOURCE_STATE_COPY_SOURCE),
        };
        native->ResourceBarrier(3, toCopy);

        native->CopyBufferRegion(ctx.diagReadbackRes, 0, ctx.visibleCountRes, 0, sizeof(uint32_t));
        native->CopyBufferRegion(ctx.diagReadbackRes, sizeof(uint32_t), ctx.groupCountsRes, 0,
                                 n * sizeof(uint32_t));
        native->CopyBufferRegion(ctx.diagReadbackRes, (1 + n) * sizeof(uint32_t), ctx.groupOffsetsRes, 0,
                                 n * sizeof(uint32_t));

        D3D12_RESOURCE_BARRIER toUav[3] = {
            CD3DX12_RESOURCE_BARRIER::Transition(ctx.visibleCountRes, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            CD3DX12_RESOURCE_BARRIER::Transition(ctx.groupCountsRes, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            CD3DX12_RESOURCE_BARRIER::Transition(ctx.groupOffsetsRes, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        };
        native->ResourceBarrier(3, toUav);
    }
}

bool CullingRenderer::CreateComputePSO(const std::wstring &shaderPath, const char *entryPoint,
                                       CD3DX12_ROOT_PARAMETER *params, uint32_t paramCount,
                                       Microsoft::WRL::ComPtr<ID3D12RootSignature> &outRootSig,
                                       Microsoft::WRL::ComPtr<ID3D12PipelineState> &outPSO) {
    if (!m_device)
        return false;

    UINT flags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION | D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES;

    Microsoft::WRL::ComPtr<ID3DBlob> csBlob, errors;
    HRESULT hr = CompileShaderFromFile(shaderPath.c_str(), entryPoint, "cs_5_1", flags, csBlob, &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA((const char *)errors->GetBufferPointer());
        Logger::Logger::GetInstance()->Info("[CullingRenderer] Compile {} failed: {:#x}", fmt::ptr(shaderPath.c_str()),
                                            (unsigned)hr);
        return false;
    }

    CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc;
    rootSigDesc.Init(paramCount, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE);
    Microsoft::WRL::ComPtr<ID3DBlob> serialized, sigErrors;
    D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &sigErrors);
    if (!serialized)
        return false;
    hr = m_device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                       IID_PPV_ARGS(&outRootSig));
    if (FAILED(hr))
        return false;

    // 3. 创建 PSO
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = outRootSig.Get();
    psoDesc.CS = {csBlob->GetBufferPointer(), csBlob->GetBufferSize()};
    hr = m_device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&outPSO));
    if (FAILED(hr))
        return false;

    return true;
}

// ============================================================================
// 阶段一：剔除 + 计数
// ============================================================================
bool CullingRenderer::CreateCullingPSO() {
    CD3DX12_ROOT_PARAMETER params[9];
    params[0].InitAsConstantBufferView(0);

    CD3DX12_DESCRIPTOR_RANGE ranges[8];
    ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0); // t0 gCullData
    ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1); // t1 gHzbArray
    ranges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2); // t2 gCullSegmentTable
    ranges[3].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3); // t3 gBatchSegmentTable
    ranges[4].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 4); // t4 gViewFrustums
    ranges[5].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1); // u1 gGroupCounts
    ranges[6].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 2); // u2 gVisibleList
    ranges[7].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 3); // u3 gVisibleCount

    params[1].InitAsDescriptorTable(1, &ranges[0]);
    params[2].InitAsDescriptorTable(1, &ranges[1]);
    params[3].InitAsDescriptorTable(1, &ranges[2]);
    params[4].InitAsDescriptorTable(1, &ranges[3]);
    params[5].InitAsDescriptorTable(1, &ranges[4]);
    params[6].InitAsDescriptorTable(1, &ranges[5]);
    params[7].InitAsDescriptorTable(1, &ranges[6]);
    params[8].InitAsDescriptorTable(1, &ranges[7]);

    return CreateComputePSO(L"Shaders/InstanceCulling.cs.hlsl", "CSMain", params, 9, m_computeRootSig, m_computePSO);
}

// ============================================================================
// 阶段二：前缀和（仅 3 个 UAV）
// ============================================================================
bool CullingRenderer::CreatePrefixSumPSO() {
    CD3DX12_ROOT_PARAMETER params[4];
    params[0].InitAsConstantBufferView(0);

    CD3DX12_DESCRIPTOR_RANGE uavRanges[3];
    uavRanges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1); // u1 gGroupCounts
    uavRanges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 4); // u4 gGroupOffsets
    uavRanges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 5); // u5 gGroupAtomic
    params[1].InitAsDescriptorTable(1, &uavRanges[0]);
    params[2].InitAsDescriptorTable(1, &uavRanges[1]);
    params[3].InitAsDescriptorTable(1, &uavRanges[2]);

    return CreateComputePSO(L"Shaders/InstanceCullPrefixSum.cs.hlsl", "CSMain", params, 4, m_prefixSumRootSig,
                            m_prefixSumPSO);
}

// ============================================================================
// 阶段三：填充紧凑列表（7 个 UAV + 1 个 Root SRV）
// ============================================================================
bool CullingRenderer::CreateCompactPSO() {
    CD3DX12_ROOT_PARAMETER params[9];
    params[0].InitAsConstantBufferView(0);

    CD3DX12_DESCRIPTOR_RANGE uavRanges[7];
    uavRanges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0); // u0 gVisibleCount
    uavRanges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1); // u1 gGroupAtomic
    uavRanges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 2); // u2 gDrawCommands
    uavRanges[3].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 3); // u3 gCompactInstanceData
    uavRanges[4].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 4); // u4 gVisibleList
    uavRanges[5].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 5); // u5 gGroupOffsets
    uavRanges[6].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 6); // u6 gGroupCounts

    params[1].InitAsDescriptorTable(1, &uavRanges[0]);
    params[2].InitAsDescriptorTable(1, &uavRanges[1]);
    params[3].InitAsDescriptorTable(1, &uavRanges[2]);
    params[4].InitAsDescriptorTable(1, &uavRanges[3]);
    params[5].InitAsDescriptorTable(1, &uavRanges[4]);
    params[6].InitAsDescriptorTable(1, &uavRanges[5]);
    params[7].InitAsDescriptorTable(1, &uavRanges[6]);
    params[8].InitAsShaderResourceView(0); // t0: gSourceInstanceData (Root SRV)

    return CreateComputePSO(L"Shaders/InstanceCullCompact.cs.hlsl", "CSMain", params, 9, m_compactRootSig,
                            m_compactPSO);
}

void CullingRenderer::BeginCompactList(Renderer::CommandList &cmd, const CullingPassContext &ctx) {
    if (!ctx.compactInstanceDataRes)
        return;

    auto *native = cmd.Get();
    if (!native)
        return;

    // 入口屏障：NPSR -> UAV (渲染器上一帧读取后，转为可写状态供当前帧阶段三写入)
    D3D12_RESOURCE_BARRIER bCompactIn =
        CD3DX12_RESOURCE_BARRIER::Transition(ctx.compactInstanceDataRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    native->ResourceBarrier(1, &bCompactIn);
}

void CullingRenderer::EndCompactList(Renderer::CommandList &cmd, const CullingPassContext &ctx) {
    if (!ctx.compactInstanceDataRes)
        return;
    auto *native = cmd.Get();
    if (!native)
        return;

    // 出口屏障：UAV -> NPSR (阶段三写入完成后，恢复为可读状态供渲染器使用)
    D3D12_RESOURCE_BARRIER bCompactOut =
        CD3DX12_RESOURCE_BARRIER::Transition(ctx.compactInstanceDataRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    native->ResourceBarrier(1, &bCompactOut);
}

void CullingRenderer::DispatchInstanceCulling(Renderer::CommandList &cmd, const CullingPassContext &ctx) {
    if (!m_initialized || !cmd.Get())
        return;

    auto *native = cmd.Get();
    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();

    native->SetComputeRootSignature(m_computeRootSig.Get());
    native->SetPipelineState(m_computePSO.Get());

    native->SetComputeRootConstantBufferView(0, ctx.cullParamsAddr);

    native->SetComputeRootDescriptorTable(1, ctx.cullDataSRV);
    if (ctx.hzbSRV.ptr != 0)
        native->SetComputeRootDescriptorTable(2, ctx.hzbSRV);
    if (ctx.segmentCount >= 1u && ctx.cullSegSRV.ptr != 0 && ctx.batchSegSRV.ptr != 0 && ctx.viewFrustumsSRV.ptr != 0) {
        native->SetComputeRootDescriptorTable(3, ctx.cullSegSRV);
        native->SetComputeRootDescriptorTable(4, ctx.batchSegSRV);
        native->SetComputeRootDescriptorTable(5, ctx.viewFrustumsSRV);
    }

    // 4. 绑定输出 UAV (阶段一输出)
    native->SetComputeRootDescriptorTable(6, ctx.groupCountsUAV);
    native->SetComputeRootDescriptorTable(7, ctx.visibleListUAV);
    native->SetComputeRootDescriptorTable(8, ctx.visibleCountUAV);

    // 5. Dispatch
    // 2026-11-02 修复（City 场景剔除全错的根因）：此处原为 `(ctx.segmentCount + 63) / 64`——
    // segmentCount 是构建器段数（单段 = 1），于是永远只派发 1 个线程组 = 64 个线程，
    // 即每帧只处理前 64 个实例，其余实例从未参与剔除。
    // 表现：gVisibleCount 恒 ≤ 64（日志里 visible 一直停在 64）、City 四千多实例绝大部分
    //       根本没有可见性记录 → 不进入紧凑列表 → 不绘制；而 simple_test 只有 2 个实例，
    //       64 个线程足够覆盖，所以看起来"正常"。
    // 正确上界是实例数（CullData 条数），与阶段三保持一致。
    const uint32_t groups = (ctx.cullDataCount + 63) / 64;
    native->Dispatch(groups, 1, 1);
}

void CullingRenderer::DispatchInstanceCullPrefixSum(Renderer::CommandList &cmd, const CullingPassContext &ctx) {

    if (!m_initialized || !cmd.Get() || !m_prefixSumPSO)
        return;

    auto *native = cmd.Get();

    // 1. UAV Barrier (等待阶段一写入完成)
    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    D3D12_RESOURCE_BARRIER phase1Barriers[3] = {
        CD3DX12_RESOURCE_BARRIER::UAV(ctx.groupCountsRes),
        CD3DX12_RESOURCE_BARRIER::UAV(ctx.visibleListRes),
        CD3DX12_RESOURCE_BARRIER::UAV(ctx.visibleCountRes),
    };
    native->ResourceBarrier(3, phase1Barriers);

    // 2. 绑定根签名和 PSO
    native->SetComputeRootSignature(m_prefixSumRootSig.Get());
    native->SetPipelineState(m_prefixSumPSO.Get());

    // 3. 绑定资源
    native->SetComputeRootConstantBufferView(0, ctx.cullParamsAddr);
    native->SetComputeRootDescriptorTable(1, ctx.groupCountsUAV);
    native->SetComputeRootDescriptorTable(2, ctx.groupOffsetsUAV);
    native->SetComputeRootDescriptorTable(3, ctx.groupAtomicUAV);

    // 4. Dispatch (单线程)
    native->Dispatch(1, 1, 1);

    // 5. UAV Barrier (等待阶段二写入完成)
    D3D12_RESOURCE_BARRIER phase2Barriers[2] = {
        CD3DX12_RESOURCE_BARRIER::UAV(ctx.groupOffsetsRes),
        CD3DX12_RESOURCE_BARRIER::UAV(ctx.groupAtomicRes),
    };
    native->ResourceBarrier(2, phase2Barriers);
}

void CullingRenderer::DispatchInstanceCullCompact(Renderer::CommandList &cmd, const CullingPassContext &ctx) {
    if (!m_initialized || !cmd.Get() || !m_compactPSO)
        return;

    auto *native = cmd.Get();

    // 1. 绑定根签名和 PSO
    native->SetComputeRootSignature(m_compactRootSig.Get());
    native->SetPipelineState(m_compactPSO.Get());

    // 1.5 状态转换：CompactInstanceData 的配置 initialState 是 non_pixel_shader_resource（64），
    // 而本阶段把它当 UAV（根表 4）写入 → 必须先转到 UNORDERED_ACCESS，否则
    // GBV #942 GPU_BASED_VALIDATION_INCOMPATIBLE_RESOURCE_STATE（实测报的就是这一条）。
    // 此前这里只有一个 UAV 同步屏障，没有任何状态转换。
    if (ctx.compactInstanceDataRes) {
        D3D12_RESOURCE_BARRIER bCompactIn = CD3DX12_RESOURCE_BARRIER::Transition(
            ctx.compactInstanceDataRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        native->ResourceBarrier(1, &bCompactIn);
    }

    // 2. 绑定资源
    native->SetComputeRootConstantBufferView(0, ctx.cullParamsAddr);
    native->SetComputeRootDescriptorTable(1, ctx.visibleCountUAV);
    native->SetComputeRootDescriptorTable(2, ctx.groupAtomicUAV);
    native->SetComputeRootDescriptorTable(3, ctx.drawCommandsUAV);
    native->SetComputeRootDescriptorTable(4, ctx.compactInstanceDataUAV);
    native->SetComputeRootDescriptorTable(5, ctx.visibleListUAV);
    native->SetComputeRootDescriptorTable(6, ctx.groupOffsetsUAV);
    native->SetComputeRootDescriptorTable(7, ctx.groupCountsUAV);

    // t0: 源实例数据 SRV (Root SRV)
    native->SetComputeRootShaderResourceView(8, ctx.instanceSegmentAddr);

    // 3. Dispatch
    native->Dispatch((ctx.cullDataCount + 63) / 64, 1, 1);

    // 4. UAV Barrier (等待阶段三写入完成)
    D3D12_RESOURCE_BARRIER bCompactBarrier = CD3DX12_RESOURCE_BARRIER::UAV(ctx.compactInstanceDataRes);
    native->ResourceBarrier(1, &bCompactBarrier);

    // 5. 出口状态转换：UNORDERED_ACCESS → NON_PIXEL_SHADER_RESOURCE（与入口对称，规则 10）。
    //    下游消费者是 opaque pass 的 t12（VS 读 gCompactInstanceList），它要求 NPSR 状态；
    //    同时也让下一帧重新从同一个 initialState 出发。
    if (ctx.compactInstanceDataRes) {
        D3D12_RESOURCE_BARRIER bCompactOut = CD3DX12_RESOURCE_BARRIER::Transition(
            ctx.compactInstanceDataRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        native->ResourceBarrier(1, &bCompactOut);
    }
}

} // namespace CullingLayer
} // namespace DX12Engine
