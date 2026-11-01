#pragma once

#include "Renderer/Scene/struct/Frustum.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include "Resource/GpuResourceManager.h"
#include <cstdint>
#include <d3d12.h>

namespace DX12Engine {

namespace Renderer {
struct ViewFrustumData;
}

namespace CullingLayer {

struct CullParams;

class CullingResourceManager {
public:
    CullingResourceManager() = default;
    ~CullingResourceManager() = default;

    /// 有效态检查（2026-08-18：!m_resources / m_resources && 守卫用——值为成员非指针，
    /// 需显式 bool 转换；返回 Initialize 是否成功）
    explicit operator bool() const { return m_initialized; }

    // ====================================================================
    // 生命周期
    // ====================================================================

    void Initialize(ID3D12Device *device, Resource::DescriptorHeapCollection *descHeaps,
                    Resource::HeapTag heapTag = Resource::HeapTag::Default);
    void Shutdown();

    /// @param drawCommandsUAVAddr/Res **DrawCommandsUAV**（default 堆 + ALLOW_UNORDERED_ACCESS）——
    ///        命令模板的 GPU 侧副本，阶段三在其上回填 instanceCount/startInstance。
    ///        绝不能传 DrawCommands（upload 堆、flags=none）：对它 CreateUnorderedAccessView 会触发
    ///        D3D12 #340 CREATEUNORDEREDACCESSVIEW_INVALIDRESOURCE。
    /// @param drawCommandsCount 批数（= 命令数）= DrawCommandsUAV 的元素数
    bool UploadSRVs(D3D12_GPU_VIRTUAL_ADDRESS cullDataAddr, ID3D12Resource *cullDataRes,
                    D3D12_GPU_VIRTUAL_ADDRESS drawCommandsUAVAddr, ID3D12Resource *drawCommandsUAVRes,
                    D3D12_GPU_VIRTUAL_ADDRESS compactInstanceDataAddr, ID3D12Resource *compactInstanceDataRes,
                    D3D12_GPU_VIRTUAL_ADDRESS cullSegAddr, ID3D12Resource *cullSegRes,
                    D3D12_GPU_VIRTUAL_ADDRESS batchSegAddr, ID3D12Resource *batchSegRes, uint32_t cullDataCount,
                    uint32_t segmentCount, uint32_t drawCommandsCount);

    /// 三阶段压缩 UAV 组的固定容量（实例数上限）。
    /// 与 ZeroCounts 缓冲的 1M 假设对齐；超出该值不做动态扩容，会由调用方报错。
    static constexpr uint32_t kCompactUavCapacity = 1024 * 1024;

    bool CreateUAVs(uint32_t cullDataCount, uint64_t releaseFence);
    void ReleaseCullingResources(uint64_t releaseFence);

    D3D12_GPU_DESCRIPTOR_HANDLE UploadViewFrustums(std::vector<Renderer::ViewFrustumData> &viewFrustums,
                                                   uint32_t viewCount);
    D3D12_GPU_VIRTUAL_ADDRESS UploadCullParams(const CullParams &params);
    D3D12_GPU_VIRTUAL_ADDRESS UploadZeroCounts(uint32_t count);

    bool CreateViewFrustumBuffer(uint32_t maxViewCount);
    bool CreateZeroCountsBuffer(uint32_t cullDataCount);
    bool CreateCullParamsBuffer();

    void buildBufferDescriptor(ID3D12Resource *res, D3D12_GPU_VIRTUAL_ADDRESS addr, UINT stride, UINT count, bool isUAV,
                               uint32_t slot);

    uint32_t GetVisibleCountUavIndex() const { return m_visibleCountUavIndex; }

    D3D12_GPU_DESCRIPTOR_HANDLE GetCullDataSRV() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetCullSegSRV() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetBatchSegSRV() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetViewFrustumsSRV() const;

    D3D12_GPU_DESCRIPTOR_HANDLE GetGroupCountsUAV() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetVisibleListUAV() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetVisibleCountUAV() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetGroupOffsetsUAV() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetGroupAtomicUAV() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetDrawCommandsUAV() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetCompactInstanceDataUAV() const;

    ID3D12Resource *GetGroupCountsRes() const;
    ID3D12Resource *GetVisibleListRes() const;
    ID3D12Resource *GetVisibleCountRes() const;
    ID3D12Resource *GetGroupOffsetsRes() const;
    ID3D12Resource *GetGroupAtomicRes() const;
    ID3D12Resource *GetZeroCountsUploadRes() const;

    // ── 诊断：剔除结果回读（READBACK 堆 staging）────────────────────────────
    // 布局（uint32）：
    //   [0]            = gVisibleCount[0]（可见实例总数）
    //   [1 .. 1+N)     = gGroupCounts[0..N)
    //   [1+N .. 1+2N)  = gGroupOffsets[0..N)
    // N = kDiagMaxCmd（上限，避免整段拉回）
    static constexpr uint32_t kDiagMaxCmd = 256;

    /// readback staging 资源（空 = 未创建）。写入由 CullingRenderer::EndFrame 录制，
    /// 读取由 CullingLayer::Upload 在 fence 完成后 Map。
    ID3D12Resource *GetDiagReadbackRes() const;

private:
    bool CreateDiagReadbackBuffer();

    ID3D12Device *m_device = nullptr;
    Resource::DescriptorHeapCollection *m_descHeaps = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;
    bool m_initialized = false;

    // ── CullParams（b0 CBV 数据，UPLOAD 固定地址）──
    Resource::GpuResourceHandle m_cullParamsUp = Resource::GpuResourceHandle::Invalid();
    D3D12_GPU_VIRTUAL_ADDRESS m_cullParamsAddr = 0;

    Resource::GpuResourceHandle m_viewFrustumsRes = Resource::GpuResourceHandle::Invalid();
    uint32_t m_viewFrustumsSrvSlot = UINT32_MAX; // t4: gViewFrustums 固定槽位
    uint32_t m_maxViewFrustumCount = 64;         // 视锥缓冲最大容量（安全上限）

    Resource::GpuResourceHandle m_zeroCountsUpload = Resource::GpuResourceHandle::Invalid();
    uint32_t m_zeroCountsUploadCapacity = 0; // 字节（cullDataCount × 4B）

    // 诊断回读 staging（READBACK 堆；生命周期随 Initialize/Shutdown）
    Resource::GpuResourceHandle m_diagReadback = Resource::GpuResourceHandle::Invalid();

    // ── 2026-08-23 三阶段流式压缩资源（CreateUAVs 内一并创建/释放）──
    Resource::GpuResourceHandle m_groupCountsUav = Resource::GpuResourceHandle::Invalid(); // u1 批可见计数
    uint32_t m_groupCountsUavIndex = UINT32_MAX;

    Resource::GpuResourceHandle m_groupOffsetsUav = Resource::GpuResourceHandle::Invalid(); // u4 前缀和
    uint32_t m_groupOffsetsUavIndex = UINT32_MAX;

    Resource::GpuResourceHandle m_visibleListUav = Resource::GpuResourceHandle::Invalid(); // u2 可见列表
    uint32_t m_visibleListUavIndex = UINT32_MAX;

    Resource::GpuResourceHandle m_groupAtomicUav = Resource::GpuResourceHandle::Invalid(); // u5 组内原子
    uint32_t m_groupAtomicUavIndex = UINT32_MAX;

    Resource::GpuResourceHandle m_visibleCountUav = Resource::GpuResourceHandle::Invalid(); // u3 可见总数
    uint32_t m_visibleCountUavIndex = UINT32_MAX;

    uint32_t m_cullDataSrvSlot = UINT32_MAX;            // t0 cullData数组
    uint32_t m_drawCommandsUAVSlot = UINT32_MAX;        // u6 命令批次数
    uint32_t m_compactInstanceDataUAVSlot = UINT32_MAX; // u3 紧凑列表

    uint32_t m_cullSegSrvSlot = UINT32_MAX;  // t2 cullData批次数
    uint32_t m_batchSegSrvSlot = UINT32_MAX; // t3 命令批次数
};

} // namespace CullingLayer
} // namespace DX12Engine
