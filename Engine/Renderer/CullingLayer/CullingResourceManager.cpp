#include "CullingResourceManager.h"
#include "CullData.h" // CullParams（288B——b0 CBV 数据，CreateUAVs 补建 UPLOAD 缓冲）

#include "Logger/Logger.h"
#include "Renderer/RenderItemBuilder/OpaqueRenderItemBuilder.h" // OpaqueIndirectCommand（2026-08-18 合批命令缓冲）

using namespace DX12Engine::Resource;
using namespace DX12Engine::Renderer;

namespace DX12Engine {
namespace CullingLayer {

void CullingResourceManager::Initialize(ID3D12Device *device, Resource::DescriptorHeapCollection *descHeaps,
                                        Resource::HeapTag heapTag) {
    m_device = device;
    m_descHeaps = descHeaps;
    m_heapTag = heapTag;
    m_initialized = (device != nullptr && descHeaps != nullptr);

    // 2026-11-01：槽位分配只关心「构造参数是否有效」，与 m_initialized 是两个独立语义——
    // m_initialized 是给其他方法查询整体状态的，不该复用到分配门控上。
    // 此前写成 `if (!m_initialized)`：初始化成功时反而跳过分配 → 6 个槽位停留 UINT32_MAX →
    // 所有 Get*SRV()/Get*UAV() 返回空句柄 {} → 根表绑定 ptr=0 → D3D12 #646。
    if (device != nullptr && descHeaps != nullptr) {
        m_cullDataSrvSlot = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
        m_cullSegSrvSlot = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
        m_batchSegSrvSlot = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
        m_drawCommandsUAVSlot = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
        m_compactInstanceDataUAVSlot = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
        m_viewFrustumsSrvSlot = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
    }

    // 一次性准备（持久资源）：三阶段压缩 UAV 组（groupCounts / groupOffsets / groupAtomic /
    // visibleList / visibleCount）。
    // 2026-11-01：该步骤此前全仓无调用者 —— 旧架构由 CullingRenderer::CreateCullingPipeline 在
    // 主线程预创建（HEAD:Engine/Renderer/Culling/CullingRenderer.cpp:148），重构到 CullingLayer 时
    // 该入口被删，调用点随之丢失 → 5 个槽位恒 UINT32_MAX → 句柄恒 {} → 根表 6/7/8 绑 ptr=0 → #646。
    // 这五个缓冲是【持久资源 + 一次性描述符】（DEFAULT 堆、固定槽位、内容每帧覆写），
    // 不属于「段地址每帧变」的 ring buffer 范畴，因此放在 Initialize，而不是每帧的 Upload。
    // 必须排在 CreateCullParamsBuffer / CreateZeroCountsBuffer 之前：CreateUAVs 内部会走
    // ReleaseCullingResources（连带释放 CullParams 与 ZeroCounts），此时它们尚未创建，故不受影响。
    if (!CreateUAVs(kCompactUavCapacity, UINT64_MAX)) {
        Logger::Logger::GetInstance()->Error(
            "[CullingResourceManager] 压缩 UAV 组创建失败（容量 {}）——三阶段剔除将无法派发"
            "（根表 6/7/8 会绑空句柄 → #646）",
            kCompactUavCapacity);
    }

    // 创建buffer
    CreateCullParamsBuffer();
    CreateViewFrustumBuffer(64);         // 64 是最大视锥数
    CreateZeroCountsBuffer(1024 * 1024); // 假设最大 1M 实例

    // 诊断：剔除结果回读 staging（READBACK 堆，仅用于打日志，不参与渲染）
    CreateDiagReadbackBuffer();
}

void CullingResourceManager::Shutdown() {
    ReleaseCullingResources(UINT64_MAX);

    // 诊断回读缓冲（不随 ReleaseCullingResources 释放，避免误伤：那里会被 CreateUAVs 复用）
    if (m_diagReadback.IsValid()) {
        Resource::GpuResourceManager::GetInstance().Release(m_diagReadback, UINT64_MAX);
        m_diagReadback = {};
    }

    if (m_descHeaps) {

        if (m_cullDataSrvSlot != UINT32_MAX) {
            m_descHeaps->Free(m_heapTag, PartitionType::Buffer, m_cullDataSrvSlot, UINT64_MAX);
            m_cullDataSrvSlot = UINT32_MAX;
        }

        if (m_cullSegSrvSlot != UINT32_MAX) {
            m_descHeaps->Free(m_heapTag, PartitionType::Buffer, m_cullSegSrvSlot, UINT64_MAX);
            m_cullSegSrvSlot = UINT32_MAX;
        }
        if (m_batchSegSrvSlot != UINT32_MAX) {
            m_descHeaps->Free(m_heapTag, PartitionType::Buffer, m_batchSegSrvSlot, UINT64_MAX);
            m_batchSegSrvSlot = UINT32_MAX;
        }
        if (m_drawCommandsUAVSlot != UINT32_MAX) {
            m_descHeaps->Free(m_heapTag, PartitionType::Buffer, m_drawCommandsUAVSlot, UINT64_MAX);
            m_drawCommandsUAVSlot = UINT32_MAX;
        }
        if (m_compactInstanceDataUAVSlot != UINT32_MAX) {
            m_descHeaps->Free(m_heapTag, PartitionType::Buffer, m_compactInstanceDataUAVSlot, UINT64_MAX);
            m_compactInstanceDataUAVSlot = UINT32_MAX;
        }
        if (m_viewFrustumsSrvSlot != UINT32_MAX) {
            m_descHeaps->Free(m_heapTag, PartitionType::Buffer, m_viewFrustumsSrvSlot, UINT64_MAX);
            m_viewFrustumsSrvSlot = UINT32_MAX;
        }
    }

    m_device = nullptr;
    m_descHeaps = nullptr;
    m_initialized = false;
}

bool CullingResourceManager::UploadSRVs(D3D12_GPU_VIRTUAL_ADDRESS cullDataAddr, ID3D12Resource *cullDataRes,
                                        D3D12_GPU_VIRTUAL_ADDRESS drawCommandsUAVAddr,
                                        ID3D12Resource *drawCommandsUAVRes,
                                        D3D12_GPU_VIRTUAL_ADDRESS compactInstanceDataAddr,
                                        ID3D12Resource *compactInstanceDataRes, D3D12_GPU_VIRTUAL_ADDRESS cullSegAddr,
                                        ID3D12Resource *cullSegRes, D3D12_GPU_VIRTUAL_ADDRESS batchSegAddr,
                                        ID3D12Resource *batchSegRes, uint32_t cullDataCount, uint32_t segmentCount,
                                        uint32_t drawCommandsCount) {

    if (!m_initialized || !m_device || !m_descHeaps || cullDataCount == 0)
        return false;

    // CullData SRV（每实例一条）
    buildBufferDescriptor(cullDataRes, cullDataAddr, sizeof(CullData), cullDataCount, false, m_cullDataSrvSlot);

    // DrawCommands UAV（每批一条命令）——必须建在 DrawCommandsUAV（default + ALLOW_UNORDERED_ACCESS）上。
    // 此前误传 DrawCommands（upload + flags=none）→ CreateUnorderedAccessView 触发 #340。
    buildBufferDescriptor(drawCommandsUAVRes, drawCommandsUAVAddr, sizeof(OpaqueIndirectCommand), drawCommandsCount,
                          true, m_drawCommandsUAVSlot);

    // CompactInstanceData UAV（阶段三产物 = 每实例一条，不是每段一条）
    buildBufferDescriptor(compactInstanceDataRes, compactInstanceDataAddr, sizeof(InstanceData), cullDataCount, true,
                          m_compactInstanceDataUAVSlot);

    // CullSegTable SRV（每段一条）
    buildBufferDescriptor(cullSegRes, cullSegAddr, sizeof(uint32_t), segmentCount, false, m_cullSegSrvSlot);

    // BatchSegTable SRV（每段一条）
    buildBufferDescriptor(batchSegRes, batchSegAddr, sizeof(uint32_t), segmentCount, false, m_batchSegSrvSlot);

    return true;
}

bool CullingResourceManager::CreateViewFrustumBuffer(uint32_t maxViewCount) {
    if (!m_initialized || !m_device || !m_descHeaps || maxViewCount == 0)
        return false;

    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();

    // 幂等守卫只看【资源是否已创建】：槽位在 Initialize 里已先分配，
    // 把 `m_viewFrustumsSrvSlot != UINT32_MAX` 纳入判断会让首次调用直接返回，
    // 视锥缓冲永远不存在 → UploadViewFrustums 恒返回空句柄 → 视锥数据上不了 GPU。
    if (m_viewFrustumsRes.IsValid()) {
        return true; // 幂等：已创建
    }

    m_viewFrustumsRes = gpuMgr.CreateBuffer(m_device, maxViewCount * sizeof(ViewFrustumData), L"Culling_ViewFrustums",
                                            D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!m_viewFrustumsRes.IsValid())
        return false;

    // 创建 SRV（只创建一次）
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = DXGI_FORMAT_UNKNOWN;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Buffer.FirstElement = 0;
    srvDesc.Buffer.NumElements = maxViewCount;
    srvDesc.Buffer.StructureByteStride = sizeof(ViewFrustumData);
    m_device->CreateShaderResourceView(
        gpuMgr.GetResource(m_viewFrustumsRes), &srvDesc,
        m_descHeaps->GetCpuHandle(PartitionType::Buffer, m_viewFrustumsSrvSlot, m_heapTag));

    m_maxViewFrustumCount = maxViewCount;
    return true;
}

bool CullingResourceManager::CreateCullParamsBuffer() {
    if (!m_initialized || !m_device || !m_descHeaps)
        return false;
    if (m_cullParamsUp.IsValid())
        return true; // 幂等

    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    m_cullParamsUp = gpuMgr.CreateBuffer(m_device, sizeof(CullParams), L"Culling_CullParams", D3D12_HEAP_TYPE_UPLOAD,
                                         D3D12_RESOURCE_STATE_GENERIC_READ);
    return m_cullParamsUp.IsValid();
}

bool CullingResourceManager::CreateDiagReadbackBuffer() {
    if (!m_initialized || !m_device)
        return false;
    if (m_diagReadback.IsValid())
        return true; // 幂等

    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    const size_t bytes = static_cast<size_t>(1 + 2 * kDiagMaxCmd) * sizeof(uint32_t);
    m_diagReadback = gpuMgr.CreateBuffer(m_device, bytes, L"Culling_DiagReadback", D3D12_HEAP_TYPE_READBACK,
                                        D3D12_RESOURCE_STATE_COPY_DEST);
    if (!m_diagReadback.IsValid()) {
        Logger::Logger::GetInstance()->Warn("[CullingResourceManager] 诊断回读缓冲创建失败（剔除结果回读将不可用）");
        return false;
    }
    return true;
}

ID3D12Resource *CullingResourceManager::GetDiagReadbackRes() const {
    if (!m_diagReadback.IsValid())
        return nullptr;
    return Resource::GpuResourceManager::GetInstance().GetResource(m_diagReadback);
}

bool CullingResourceManager::CreateZeroCountsBuffer(uint32_t cullDataCount) {
    if (!m_initialized || !m_device || !m_descHeaps || cullDataCount == 0)
        return false;
    if (m_zeroCountsUpload.IsValid())
        return true; // 幂等

    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    m_zeroCountsUpload = gpuMgr.CreateBuffer(m_device, cullDataCount * sizeof(uint32_t), L"Culling_ZeroCountsUpload",
                                             D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!m_zeroCountsUpload.IsValid())
        return false;

    m_zeroCountsUploadCapacity = cullDataCount * sizeof(uint32_t);
    return true;
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::UploadViewFrustums(std::vector<ViewFrustumData> &viewFrustums,
                                                                       uint32_t viewCount) {

    if (!m_initialized || !m_viewFrustumsRes.IsValid() || viewCount > m_maxViewFrustumCount)
        return {};

    auto *res = Resource::GpuResourceManager::GetInstance().GetResource(m_viewFrustumsRes);
    if (!res)
        return {};

    void *mapped = nullptr;
    HRESULT mapHr = res->Map(0, nullptr, &mapped);
    if (FAILED(mapHr) || !mapped)
        return {};

    memcpy(mapped, viewFrustums.data(), viewCount * sizeof(ViewFrustumData));
    res->Unmap(0, nullptr);

    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_viewFrustumsSrvSlot, m_heapTag);
}

D3D12_GPU_VIRTUAL_ADDRESS CullingResourceManager::UploadCullParams(const CullParams &params) {
    if (!m_initialized || !m_cullParamsUp.IsValid())
        return 0;

    auto *res = Resource::GpuResourceManager::GetInstance().GetResource(m_cullParamsUp);
    if (!res)
        return 0;

    void *mapped = nullptr;
    HRESULT mapHr = res->Map(0, nullptr, &mapped);
    if (FAILED(mapHr) || !mapped)
        return 0;

    memcpy(mapped, &params, sizeof(CullParams));
    res->Unmap(0, nullptr);

    // 更新缓存的 GPU 地址（固定地址，每帧都是同一个）
    m_cullParamsAddr = res->GetGPUVirtualAddress();
    return m_cullParamsAddr;
}

bool CullingResourceManager::CreateUAVs(uint32_t cullDataCount, uint64_t releaseFence) {
    if (!m_initialized || !m_device || !m_descHeaps || cullDataCount == 0)
        return false;

    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();

    auto allocUavSlot = [&]() -> uint32_t {
        uint32_t idx = m_descHeaps->Allocate(m_heapTag, PartitionType::Buffer);
        if (idx == UINT32_MAX)
            Logger::Logger::GetInstance()->Error("[CullingResourceManager] compact UAV partition exhausted");
        return idx;
    };
    // 分步创建（资源 → 槽位 → 视图），任一失败回滚全部。
    struct CompactRes {
        Resource::GpuResourceHandle handle;
        uint32_t slot;
    };
    auto createCompactRes = [&](uint32_t numElements, UINT stride, const wchar_t *name, D3D12_RESOURCE_STATES initState,
                                CompactRes &out) -> bool {
        out.handle = gpuMgr.CreateBuffer(m_device, numElements * stride, name, D3D12_HEAP_TYPE_DEFAULT, initState,
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (!out.handle.IsValid()) {
            Logger::Logger::GetInstance()->Error("[CullingResourceManager] {} buffer creation failed",
                                                 (const void *)name);
            return false;
        }

        out.slot = allocUavSlot();

        if (out.slot == UINT32_MAX) {
            gpuMgr.Release(out.handle, releaseFence);
            out.handle = {};
            return false;
        }

        auto *res = gpuMgr.GetResource(out.handle);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uavDesc.Buffer.FirstElement = 0;
        uavDesc.Buffer.NumElements = numElements;
        uavDesc.Buffer.StructureByteStride = stride;

        auto cpuH = m_descHeaps->GetPartitionCpuHandle(PartitionType::Buffer, out.slot, m_heapTag);
        m_device->CreateUnorderedAccessView(res, nullptr, &uavDesc, cpuH);
        return true;
    };

    CompactRes newGroupCounts, newGroupOffsets, newVisibleList, newGroupAtomic, newVisibleCount;
    bool compactOk = true;
    compactOk = compactOk && createCompactRes(cullDataCount, sizeof(uint32_t), L"Culling_GroupCounts",
                                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, newGroupCounts);
    compactOk = compactOk && createCompactRes(cullDataCount, sizeof(uint32_t), L"Culling_GroupOffsets",
                                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, newGroupOffsets);
    compactOk = compactOk && createCompactRes(cullDataCount, sizeof(uint32_t), L"Culling_GroupAtomic",
                                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, newGroupAtomic);
    // visibleList 元素是 uint3(groupId, srcSlot, viewBit) = 12B（HLSL 侧 RWStructuredBuffer<uint3>）。
    // 2026-11-01 修复：原为 2u * sizeof(uint32_t)（8B，uint2 时代的步长）→ UAV 描述符 stride 与
    // 着色器寻址不一致 → 阶段一写 uint3 时元素互相重叠、阶段三读出垃圾。
    compactOk = compactOk && createCompactRes(cullDataCount, 3u * sizeof(uint32_t), L"Culling_VisibleList",
                                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, newVisibleList);
    compactOk = compactOk && createCompactRes(1u, sizeof(uint32_t), L"Culling_VisibleCount",
                                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, newVisibleCount);

    if (!compactOk) {
        // 回滚三阶段资源（已创建的逐个释放；新资源从未被 GPU 使用，随本帧 fence 销毁）
        auto rollbackCompact = [&](const CompactRes &r) {
            if (r.handle.IsValid()) {
                if (m_descHeaps)
                    m_descHeaps->Free(m_heapTag, PartitionType::Buffer, r.slot, releaseFence);
                gpuMgr.Release(r.handle, releaseFence);
            }
        };
        rollbackCompact(newGroupCounts);
        rollbackCompact(newGroupOffsets);
        rollbackCompact(newVisibleList);
        rollbackCompact(newGroupAtomic);
        rollbackCompact(newVisibleCount);

        Logger::Logger::GetInstance()->Error("[CullingResourceManager] compact resources creation failed");
        return false;
    }

    ReleaseCullingResources(releaseFence);

    // 三阶段流式压缩资源（2026-08-23；u6 紧凑列表已移出——见上方注释）
    m_groupCountsUav = newGroupCounts.handle;
    m_groupOffsetsUav = newGroupOffsets.handle;
    m_visibleListUav = newVisibleList.handle;
    m_groupAtomicUav = newGroupAtomic.handle;
    m_visibleCountUav = newVisibleCount.handle;

    m_groupCountsUavIndex = newGroupCounts.slot;
    m_groupOffsetsUavIndex = newGroupOffsets.slot;
    m_visibleListUavIndex = newVisibleList.slot;
    m_groupAtomicUavIndex = newGroupAtomic.slot;
    m_visibleCountUavIndex = newVisibleCount.slot;

    return true;
}

void CullingResourceManager::ReleaseCullingResources(uint64_t releaseFence) {
    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    if (m_cullParamsUp.IsValid()) {
        gpuMgr.Release(m_cullParamsUp, releaseFence);
        m_cullParamsUp = {};
    }

    // ── 2026-08-23 三阶段流式压缩资源释放（句柄 + UAV/SRV 槽位）──
    auto releaseCompactUav = [&](Resource::GpuResourceHandle &h, uint32_t &slot) {
        if (h.IsValid()) {
            gpuMgr.Release(h, releaseFence);
            h = {};
        }
        if (m_descHeaps && slot != UINT32_MAX) {
            m_descHeaps->Free(m_heapTag, PartitionType::Buffer, slot, releaseFence);
            slot = UINT32_MAX;
        }
    };

    releaseCompactUav(m_groupCountsUav, m_groupCountsUavIndex);
    releaseCompactUav(m_groupOffsetsUav, m_groupOffsetsUavIndex);
    releaseCompactUav(m_visibleListUav, m_visibleListUavIndex);
    releaseCompactUav(m_groupAtomicUav, m_groupAtomicUavIndex);
    releaseCompactUav(m_visibleCountUav, m_visibleCountUavIndex);

    if (m_zeroCountsUpload.IsValid()) {
        gpuMgr.Release(m_zeroCountsUpload, releaseFence);
        m_zeroCountsUpload = {};
    }
    m_zeroCountsUploadCapacity = 0;
}

D3D12_GPU_VIRTUAL_ADDRESS CullingResourceManager::UploadZeroCounts(uint32_t count) {
    if (!m_initialized || count == 0)
        return 0;
    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    auto *res = gpuMgr.GetResource(m_zeroCountsUpload);
    if (!res)
        return 0;
    const uint32_t bytes = count * sizeof(uint32_t);
    if (bytes > m_zeroCountsUploadCapacity) {
        Logger::Logger::GetInstance()->Error("[CullingResourceManager] ZeroCounts upload overflow: {}B > capacity {}B",
                                             bytes, m_zeroCountsUploadCapacity);
        return 0;
    }
    // 清零源数据——直接 Map 整块清零（count 个 uint 全 0）
    void *mapped = nullptr;
    HRESULT mapHr = res->Map(0, nullptr, &mapped);
    if (FAILED(mapHr) || !mapped) {
        Logger::Logger::GetInstance()->Error("[CullingResourceManager] ZeroCounts Map failed: hr=0x{:08X}",
                                             (unsigned)mapHr);
        return 0;
    }
    memset(mapped, 0, bytes);
    res->Unmap(0, nullptr);
    return res->GetGPUVirtualAddress(); // 固定地址（每帧覆盖写同一位置，无残留）
}

void CullingResourceManager::buildBufferDescriptor(ID3D12Resource *res, D3D12_GPU_VIRTUAL_ADDRESS addr, UINT stride,
                                                   UINT count, bool isUAV, uint32_t slot) {
    if (!m_initialized || !m_device || !m_descHeaps || !res || addr == 0 || slot == UINT32_MAX)
        return;

    const D3D12_GPU_VIRTUAL_ADDRESS baseAddr = res->GetGPUVirtualAddress();
    assert(addr >= baseAddr && (addr - baseAddr) % stride == 0);
    const uint64_t byteOffset = addr >= baseAddr ? (addr - baseAddr) : 0;
    const uint32_t firstElement = static_cast<uint32_t>(byteOffset / stride);

    auto cpuH = m_descHeaps->GetPartitionCpuHandle(PartitionType::Buffer, slot, m_heapTag);

    if (isUAV) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uavDesc.Buffer.FirstElement = firstElement;
        uavDesc.Buffer.NumElements = count;
        uavDesc.Buffer.StructureByteStride = stride;
        m_device->CreateUnorderedAccessView(res, nullptr, &uavDesc, cpuH);
    } else {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_UNKNOWN;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Buffer.FirstElement = firstElement;
        srvDesc.Buffer.NumElements = count;
        srvDesc.Buffer.StructureByteStride = stride;
        m_device->CreateShaderResourceView(res, &srvDesc, cpuH);
    }
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetCullDataSRV() const {
    if (m_cullDataSrvSlot == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_cullDataSrvSlot, m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetCullSegSRV() const {
    if (m_cullSegSrvSlot == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_cullSegSrvSlot, m_heapTag);
}
D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetBatchSegSRV() const {
    if (m_batchSegSrvSlot == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_batchSegSrvSlot, m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetViewFrustumsSRV() const {
    if (m_viewFrustumsSrvSlot == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_viewFrustumsSrvSlot, m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetGroupCountsUAV() const {
    if (m_groupCountsUavIndex == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_groupCountsUavIndex, m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetVisibleListUAV() const {
    if (m_visibleListUavIndex == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_visibleListUavIndex, m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetVisibleCountUAV() const {
    if (m_visibleCountUavIndex == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_visibleCountUavIndex, m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetGroupOffsetsUAV() const {
    if (m_groupOffsetsUavIndex == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_groupOffsetsUavIndex, m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetGroupAtomicUAV() const {
    if (m_groupAtomicUavIndex == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_groupAtomicUavIndex, m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetDrawCommandsUAV() const {
    if (m_drawCommandsUAVSlot == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_drawCommandsUAVSlot, m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetCompactInstanceDataUAV() const {
    if (m_compactInstanceDataUAVSlot == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_compactInstanceDataUAVSlot, m_heapTag);
}

ID3D12Resource *CullingResourceManager::GetGroupCountsRes() const {
    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    auto *zeroRes = gpuMgr.GetResource(m_groupCountsUav);
    return zeroRes;
}

ID3D12Resource *CullingResourceManager::GetVisibleListRes() const {
    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    auto *zeroRes = gpuMgr.GetResource(m_visibleListUav);
    return zeroRes;
}

ID3D12Resource *CullingResourceManager::GetVisibleCountRes() const {
    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    auto *zeroRes = gpuMgr.GetResource(m_visibleCountUav);
    return zeroRes;
}

ID3D12Resource *CullingResourceManager::GetGroupOffsetsRes() const {
    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    auto *zeroRes = gpuMgr.GetResource(m_groupOffsetsUav);
    return zeroRes;
}

ID3D12Resource *CullingResourceManager::GetGroupAtomicRes() const {
    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    auto *zeroRes = gpuMgr.GetResource(m_groupAtomicUav);
    return zeroRes;
}

ID3D12Resource *CullingResourceManager::GetZeroCountsUploadRes() const {
    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    auto *zeroRes = gpuMgr.GetResource(m_zeroCountsUpload);
    return zeroRes;
}
} // namespace CullingLayer
} // namespace DX12Engine
