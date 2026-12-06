#include "CullingResourceManager.h"
#include "CullData.h" // CullParams（288B——b0 CBV 数据，CreateUAVs 补建 UPLOAD 缓冲）

#include "Logger/Logger.h"
#include "Renderer/RHI/DeviceRemovalDiag.h"                     // 设备移除第一因诊断（2026-12-02）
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
        // 2026-12-02：**全部槽位按视口独占**（5 个输入 + 2 个输出）。
        //   只读输入的内容可以同源（同一资源/同一地址），但**描述符槽必须各自独立**——
        //   否则后写的视口会覆盖前者（描述符是 CPU 立即写、GPU 执行时读）。
        for (uint32_t v = 0; v < kMaxCullingViews; ++v) {
            m_cullDataSrvSlots[v] = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
            m_cullSegSrvSlots[v] = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
            m_batchSegSrvSlots[v] = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
            m_viewFrustumsSrvSlots[v] = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
            m_hzbSrvSlots[v] = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
            m_drawCommandsUAVSlots[v] = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
            m_compactInstanceDataUAVSlots[v] = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
        }

        // 2026-12-02：**null SRV 槽**。t1(gHzbArray) 在本视口没有 HZB 时必须显式绑 null——
        //   否则"不重绑"等于沿用上一位写入者的描述符（PSO 导出实测 view1 的 t1 变成 RW Image/UAV）。
        m_nullSrvSlot = m_descHeaps->Allocate(heapTag, PartitionType::Buffer);
        if (m_nullSrvSlot != UINT32_MAX) {
            D3D12_SHADER_RESOURCE_VIEW_DESC nullDesc{};
            nullDesc.Format = DXGI_FORMAT_R32_FLOAT;
            nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            nullDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            nullDesc.Texture2D.MipLevels = 1;
            m_device->CreateShaderResourceView(
                nullptr, &nullDesc,
                m_descHeaps->GetPartitionCpuHandle(PartitionType::Buffer, m_nullSrvSlot, m_heapTag));
        }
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
}

void CullingResourceManager::Shutdown() {
    ReleaseCullingResources(UINT64_MAX);

    if (m_descHeaps) {

        if (m_nullSrvSlot != UINT32_MAX) {
            m_descHeaps->Free(m_heapTag, PartitionType::Buffer, m_nullSrvSlot, UINT64_MAX);
            m_nullSrvSlot = UINT32_MAX;
        }
        // 2026-12-02：7 个每视口槽统一释放
        for (uint32_t v = 0; v < kMaxCullingViews; ++v) {
            auto freeSlot = [this](std::array<uint32_t, kMaxCullingViews> &slots, uint32_t idx) {
                if (slots[idx] != UINT32_MAX) {
                    m_descHeaps->Free(m_heapTag, PartitionType::Buffer, slots[idx], UINT64_MAX);
                    slots[idx] = UINT32_MAX;
                }
            };
            freeSlot(m_cullDataSrvSlots, v);
            freeSlot(m_cullSegSrvSlots, v);
            freeSlot(m_batchSegSrvSlots, v);
            freeSlot(m_viewFrustumsSrvSlots, v);
            freeSlot(m_hzbSrvSlots, v);
            freeSlot(m_drawCommandsUAVSlots, v);
            freeSlot(m_compactInstanceDataUAVSlots, v);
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
    buildBufferDescriptor(cullDataRes, cullDataAddr, sizeof(CullData), cullDataCount, false,
                          m_cullDataSrvSlots[m_viewSlotIndex]);

    // DrawCommands UAV（每批一条命令）——必须建在 DrawCommandsUAV（default + ALLOW_UNORDERED_ACCESS）上。
    // 此前误传 DrawCommands（upload + flags=none）→ CreateUnorderedArrayView 触发 #340。
    // 2026-12-02 Step 2 / M2：按视口分段 → 元素数 × 乘子。
    //   共享段 = kMaxCullingViews（一份缓冲装 V 段）；每视口独立缓冲 = 1（只装一个视口）。
    //   乘子取错（每视口缓冲却按 ×V）会越出缓冲范围 → #345 → DEVICE_REMOVED。
    buildBufferDescriptor(drawCommandsUAVRes, drawCommandsUAVAddr, sizeof(OpaqueIndirectCommand),
                          drawCommandsCount * m_viewElementMultiplier, true, m_drawCommandsUAVSlots[m_viewSlotIndex]);

    // CompactInstanceData UAV（阶段三产物 = 每实例一条，不是每段一条）
    buildBufferDescriptor(compactInstanceDataRes, compactInstanceDataAddr, sizeof(InstanceData),
                          cullDataCount * m_viewElementMultiplier, true,
                          m_compactInstanceDataUAVSlots[m_viewSlotIndex]);

    // CullSegTable SRV（每段一条）
    buildBufferDescriptor(cullSegRes, cullSegAddr, sizeof(uint32_t), segmentCount, false,
                          m_cullSegSrvSlots[m_viewSlotIndex]);

    // BatchSegTable SRV（每段一条）
    buildBufferDescriptor(batchSegRes, batchSegAddr, sizeof(uint32_t), segmentCount, false,
                          m_batchSegSrvSlots[m_viewSlotIndex]);

    return true;
}

bool CullingResourceManager::CreateViewFrustumBuffer(uint32_t maxViewCount) {
    if (!m_initialized || !m_device || !m_descHeaps || maxViewCount == 0)
        return false;

    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();

    // 幂等守卫只看【资源是否已创建】：槽位在 Initialize 里已先分配，
    // 把 `m_viewFrustumsSrvSlots[m_viewSlotIndex] != UINT32_MAX` 纳入判断会让首次调用直接返回，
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
    // 2026-12-02 修复（GBV #939 DESCRIPTOR_UNINITIALIZED @ root param 5 / InstanceCulling.cs.hlsl）：
    //   `m_viewFrustumsSrvSlots` 已改为**每视口独占槽**，但这里原来只写 `[m_viewSlotIndex]`（= 0）
    //   → 视口 1 的槽从未被写 → 第二次 dispatch 绑到未初始化描述符。
    //   视锥缓冲是**只读共享**内容（同一资源/同一地址），因此给**每个视口槽各写一份相同描述符**。
    ID3D12Resource *frustumRes = gpuMgr.GetResource(m_viewFrustumsRes);
    for (uint32_t v = 0; v < kMaxCullingViews; ++v) {
        if (m_viewFrustumsSrvSlots[v] == UINT32_MAX)
            continue;
        m_device->CreateShaderResourceView(
            frustumRes, &srvDesc,
            m_descHeaps->GetCpuHandle(PartitionType::Buffer, m_viewFrustumsSrvSlots[v], m_heapTag));
    }

    m_maxViewFrustumCount = maxViewCount;
    return true;
}

bool CullingResourceManager::CreateCullParamsBuffer() {
    if (!m_initialized || !m_device || !m_descHeaps)
        return false;
    if (m_cullParamsUp.IsValid())
        return true; // 幂等

    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    // 2026-12-02：**每视口一份 CullParams**（kCullParamsStride 步长 × 视口数）。
    //   单份会让一帧内两次 Upload 互相覆盖（GPU 执行时只读到最后一次 → viewIndex 恒为同一个）。
    const uint64_t totalBytes = static_cast<uint64_t>(kCullParamsStride) * kMaxCullingViews;
    m_cullParamsUp = gpuMgr.CreateBuffer(m_device, totalBytes, L"Culling_CullParams", D3D12_HEAP_TYPE_UPLOAD,
                                         D3D12_RESOURCE_STATE_GENERIC_READ);
    return m_cullParamsUp.IsValid();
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

    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_viewFrustumsSrvSlots[m_viewSlotIndex],
                                              m_heapTag);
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

    // 2026-12-02：写入**本视口**那一段（m_viewSlotIndex 由 SetViewSlotIndex 设置）。
    //   每视口 256B 步长，互不覆盖 —— 否则两次 dispatch 会读到同一份参数
    //   （RenderDoc 实测 gCullingViewIndex 恒为 1、各类输入参数也不变化）。
    const uint64_t viewOffset = static_cast<uint64_t>(m_viewSlotIndex) * kCullParamsStride;
    memcpy(static_cast<uint8_t *>(mapped) + viewOffset, &params, sizeof(CullParams));
    res->Unmap(0, nullptr);

    // 更新缓存的 GPU 地址（= 基址 + 本视口偏移）
    m_cullParamsAddr = res->GetGPUVirtualAddress() + viewOffset;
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
    compactOk =
        compactOk && createCompactRes(cullDataCount * kMaxCullingViews, sizeof(uint32_t), L"Culling_GroupCounts",
                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, newGroupCounts);
    compactOk =
        compactOk && createCompactRes(cullDataCount * kMaxCullingViews, sizeof(uint32_t), L"Culling_GroupOffsets",
                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, newGroupOffsets);
    compactOk =
        compactOk && createCompactRes(cullDataCount * kMaxCullingViews, sizeof(uint32_t), L"Culling_GroupAtomic",
                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, newGroupAtomic);
    // visibleList 元素是 uint3(groupId, srcSlot, viewBit) = 12B（HLSL 侧 RWStructuredBuffer<uint3>）。
    // 2026-11-01 修复：原为 2u * sizeof(uint32_t)（8B，uint2 时代的步长）→ UAV 描述符 stride 与
    // 着色器寻址不一致 → 阶段一写 uint3 时元素互相重叠、阶段三读出垃圾。
    // 2026-12-03 方案 A（共享分配 + 每视口切片）：
    //   visibleList 按 `[v*gInstanceCount + i]` 索引 → 容量必须是 `cullDataCount * V`；
    //   visibleCount 按 `[v]` 索引 → 容量必须是 V。
    compactOk =
        compactOk && createCompactRes(cullDataCount * kMaxCullingViews, 3u * sizeof(uint32_t), L"Culling_VisibleList",
                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, newVisibleList);
    compactOk = compactOk && createCompactRes(kMaxCullingViews, sizeof(uint32_t), L"Culling_VisibleCount",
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
        // 2026-12-02：设备移除只有"第一因"有价值（此后所有 Map/GBV 都是后果噪声）
        if (mapHr == DXGI_ERROR_DEVICE_REMOVED)
            DX12Engine::Renderer::Detail::LogDeviceRemovedReasonOnce(m_device, "CullingResourceManager/ZeroCounts");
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
    if (m_cullDataSrvSlots[m_viewSlotIndex] == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_cullDataSrvSlots[m_viewSlotIndex], m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetCullSegSRV() const {
    if (m_cullSegSrvSlots[m_viewSlotIndex] == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_cullSegSrvSlots[m_viewSlotIndex], m_heapTag);
}
D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetBatchSegSRV() const {
    if (m_batchSegSrvSlots[m_viewSlotIndex] == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_batchSegSrvSlots[m_viewSlotIndex], m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetViewFrustumsSRV() const {
    if (m_viewFrustumsSrvSlots[m_viewSlotIndex] == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_viewFrustumsSrvSlots[m_viewSlotIndex],
                                              m_heapTag);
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

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::UploadHzbSRV(ID3D12Resource *hzbRes) {
    if (!m_initialized || !m_device || !m_descHeaps)
        return {};

    const uint32_t slot = m_hzbSrvSlots[m_viewSlotIndex];
    if (slot == UINT32_MAX)
        return {};

    auto cpuH = m_descHeaps->GetPartitionCpuHandle(PartitionType::Buffer, slot, m_heapTag);

    // HLSL: `Texture2DArray<float> gHzbArray : register(t1)` → 必须是 ARRAY 视图。
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R32_FLOAT;
    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    desc.Texture2DArray.MostDetailedMip = 0;
    desc.Texture2DArray.FirstArraySlice = 0;
    desc.Texture2DArray.PlaneSlice = 0;
    desc.Texture2DArray.ResourceMinLODClamp = 0.0f;

    if (hzbRes != nullptr) {
        const auto d = hzbRes->GetDesc();
        desc.Texture2DArray.MipLevels = (d.MipLevels > 0) ? d.MipLevels : 1;
        desc.Texture2DArray.ArraySize = (d.DepthOrArraySize > 0) ? d.DepthOrArraySize : 1;
    } else {
        // 本视口没有 HZB → 写 null SRV（**显式**绑定，绝不沿用上一次内容）
        desc.Texture2DArray.MipLevels = 1;
        desc.Texture2DArray.ArraySize = 1;
    }

    m_device->CreateShaderResourceView(hzbRes, &desc, cpuH);
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, slot, m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetNullSRV() const {
    if (m_nullSrvSlot == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, m_nullSrvSlot, m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetDrawCommandsUAV() const {
    const uint32_t slot = m_drawCommandsUAVSlots[m_viewSlotIndex];
    if (slot == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, slot, m_heapTag);
}

D3D12_GPU_DESCRIPTOR_HANDLE CullingResourceManager::GetCompactInstanceDataUAV() const {
    const uint32_t slot = m_compactInstanceDataUAVSlots[m_viewSlotIndex];
    if (slot == UINT32_MAX)
        return {};
    return m_descHeaps->GetPartitionGpuHandle(PartitionType::Buffer, slot, m_heapTag);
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
