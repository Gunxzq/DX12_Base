#pragma once

#include "Renderer/Scene/struct/Frustum.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include "Resource/GpuResourceManager.h"
#include <array>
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
    CullingResourceManager() {
        // 0 是合法描述符槽号 → 空值必须显式置 UINT32_MAX
        m_drawCommandsUAVSlots.fill(UINT32_MAX);
        m_compactInstanceDataUAVSlots.fill(UINT32_MAX);
        // 2026-12-02：**输入槽也按视口独占**（只读内容可同源，槽位必须独立）
        m_cullDataSrvSlots.fill(UINT32_MAX);
        m_cullSegSrvSlots.fill(UINT32_MAX);
        m_batchSegSrvSlots.fill(UINT32_MAX);
        m_viewFrustumsSrvSlots.fill(UINT32_MAX);
        m_hzbSrvSlots.fill(UINT32_MAX);
    }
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

    /// 2026-12-02 M2：UAV 视图的**元素数乘子**。
    ///   共享段模式 = `kMaxCullingViews`（一份缓冲装 V 个视口段）；
    ///   每视口独立模式 = **1**（缓冲只装一个视口）。
    /// 取值过大 → `NumElements` 越出缓冲范围 → #345 CREATEUNORDEREDACCESSVIEW_INVALIDDIMENSIONS → 设备移除。
    void SetViewElementMultiplier(uint32_t multiplier) {
        m_viewElementMultiplier = (multiplier == 0u ? kMaxCullingViews : multiplier);
    }

    /// 2026-12-02 M2：选择**本次上传/绑定所用视口**的描述符槽。
    ///   共享段模式传 0（或 0xFFFFFFFF → 归 0）；每视口模式传该视口索引。
    ///   对应"per-view 资源配 per-view 描述符"：不同视口各占一个槽，互不覆盖。
    void SetViewSlotIndex(uint32_t viewIndex) {
        const uint32_t v = (viewIndex == 0xFFFFFFFFu) ? 0u : viewIndex;
        m_viewSlotIndex = (v < kMaxCullingViews) ? v : 0u;
    }

    /// 三阶段压缩 UAV 组的固定容量（实例数上限）。
    /// 与 ZeroCounts 缓冲的 1M 假设对齐；超出该值不做动态扩容，会由调用方报错。
    static constexpr uint32_t kCompactUavCapacity = 1024 * 1024;

    /// 视口分段容量（2026-12-02）。**当前取 2**（视口 0 = 主视口，视口 1 = 阴影视口）——
    /// 这是"共用同一命令资源不同段"的过渡态，仅为让阴影维持间接绘制；
    /// **正式方向是"独立视口独立资源"**（每视口自己的命令缓冲/计数/紧凑列表），
    /// 见 `Docs/architecture/culling/PerViewResources.md`。落地后本常量将由"每视口资源集数量"取代。
    /// 提高本值必须同步扩大 frame_resource.json 的 DrawCommandsUAV / CompactInstanceData 段尺寸
    /// （否则越界写打穿相邻段 → TDR；见 ShadowRender_Rollback_Snapshot_20261102.md:58-60）。
    static constexpr uint32_t kMaxCullingViews = 2;

    /// 2026-12-02：每视口 CullParams 的步长（CBV 要求 256B 对齐）。
    /// **为什么必须每视口一份**：CullParams 在 UPLOAD 堆上由 CPU 写入、GPU 执行时才读取；
    /// 一帧内两次 Upload 写同一块内存时，提交后两次 dispatch 读到的都是**最后一次**写的值
    /// （RenderDoc 实测：两次 dispatch 的 `gCullingViewIndex` 恒为 1）。与描述符槽同类陷阱。
    static constexpr uint32_t kCullParamsStride = 256;
    static uint32_t GetViewCapacity() { return kMaxCullingViews; }

    bool CreateUAVs(uint32_t cullDataCount, uint64_t releaseFence);
    void ReleaseCullingResources(uint64_t releaseFence);

    D3D12_GPU_DESCRIPTOR_HANDLE UploadViewFrustums(std::vector<Renderer::ViewFrustumData> &viewFrustums,
                                                   uint32_t viewCount);
    /// 2026-12-02：把 HZB 的 SRV **写进本视口自己的槽**（层内独占）；`hzbRes == nullptr` 时写 null SRV。
    ///   这样每次 dispatch 绑的都是自己的槽，不再依赖"调用方句柄"或"上次遗留内容"。
    D3D12_GPU_DESCRIPTOR_HANDLE UploadHzbSRV(ID3D12Resource *hzbRes);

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

    /// readback staging 资源（空 = 未创建）。写入由 CullingRenderer::EndFrame 录制，
    /// 读取由 CullingLayer::Upload 在 fence 完成后 Map。

private:
    ID3D12Device *m_device = nullptr;
    Resource::DescriptorHeapCollection *m_descHeaps = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;
    bool m_initialized = false;
    // 2026-12-02 M2：UAV 元素数乘子（见 SetViewElementMultiplier）；默认共享段口径
    uint32_t m_viewElementMultiplier = kMaxCullingViews;

    // ── CullParams（b0 CBV 数据，UPLOAD 固定地址）──
    Resource::GpuResourceHandle m_cullParamsUp = Resource::GpuResourceHandle::Invalid();
    D3D12_GPU_VIRTUAL_ADDRESS m_cullParamsAddr = 0;

    Resource::GpuResourceHandle m_viewFrustumsRes = Resource::GpuResourceHandle::Invalid();
    // t4 gViewFrustums：**每视口独占槽**（内容同源，槽位隔离）
    std::array<uint32_t, kMaxCullingViews> m_viewFrustumsSrvSlots{};

    // t1 gHzbArray：**每视口独占槽**。有 HZB 的视口写入该 HZB 的 SRV，没有的视口写 null SRV。
    //   绝不允许"传空就不重绑"——那等于沿用上一位写入者的描述符
    //   （PSO 导出实测：view1 的 t1 变成了 RW Image/UAV）。
    std::array<uint32_t, kMaxCullingViews> m_hzbSrvSlots{};

    /// 2026-12-02：**null SRV 槽**。t1(gHzbArray) 在"本视口没有 HZB"时必须显式绑 null，
    /// 不能靠"传空句柄就不重绑"——那等于沿用上一位写入者的描述符
    /// （PSO 导出实测：view1 的 t1 变成了 RW Image/UAV，即被别的系统覆写）。
    uint32_t m_nullSrvSlot = UINT32_MAX;

public:
    /// 取 null SRV 的 GPU 句柄（供 HZB 缺失时绑定）
    D3D12_GPU_DESCRIPTOR_HANDLE GetNullSRV() const;

private:
    uint32_t m_maxViewFrustumCount = 64; // 视锥缓冲最大容量（安全上限）

    Resource::GpuResourceHandle m_zeroCountsUpload = Resource::GpuResourceHandle::Invalid();
    uint32_t m_zeroCountsUploadCapacity = 0; // 字节（cullDataCount × 4B）

    // 诊断回读 staging（READBACK 堆；生命周期随 Initialize/Shutdown）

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

    // 2026-12-02：**输入槽全部按视口独占**（只读数据可同源，描述符槽必须独立）。
    std::array<uint32_t, kMaxCullingViews> m_cullDataSrvSlots{}; // t0 cullData数组
    std::array<uint32_t, kMaxCullingViews> m_cullSegSrvSlots{};  // t2 cullData批次数
    std::array<uint32_t, kMaxCullingViews> m_batchSegSrvSlots{}; // t3 命令批次数
    //   这两个是**每视口输出**，地址逐视口不同；若共用同一个描述符槽，后写的视口会覆盖前者
    //   （描述符是 CPU 立即写入、GPU 执行时读取）→ 症状正是"首帧正常、之后空白/错乱"。
    std::array<uint32_t, kMaxCullingViews> m_drawCommandsUAVSlots{};        // u6 命令（每视口一份）
    std::array<uint32_t, kMaxCullingViews> m_compactInstanceDataUAVSlots{}; // u3 紧凑列表（每视口一份）
    uint32_t m_viewSlotIndex = 0;                                           // 当前上传所用视口槽（共享段模式恒 0）
};

} // namespace CullingLayer
} // namespace DX12Engine
