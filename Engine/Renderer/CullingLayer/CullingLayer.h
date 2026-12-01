#pragma once

#include "CullData.h"
#include "CullingRenderer.h"
#include "CullingResourceManager.h"
#include "ECS/World.h"
#include "Renderer/CullingLayer/CulledSet.h"
#include "Renderer/FrameResources/FrameResourceManager.h"
#include "Renderer/Scene/CameraManager.h"
#include "Renderer/Scene/Struct/Frustum.h"
#include "Scheduler/FrameDriver.h"
#include "SpatialHashGrid.h"
#include <cstdint>
#include <d3d12.h>
#include <memory>
#include <vector>

namespace DX12Engine {

namespace Renderer {
class FrameResourceManager;
}
namespace CullingLayer {

class CullingLayer {
public:
    static CullingLayer &GetInstance();

    CullingLayer() = default;
    ~CullingLayer() = default;

    CullingLayer(const CullingLayer &) = delete;
    CullingLayer &operator=(const CullingLayer &) = delete;

    // ====================================================================
    // 初始化 / 销毁
    // ====================================================================

    void Initialize(ID3D12Device *device, Resource::DescriptorHeapCollection *descHeaps,
                    Resource::HeapTag heapTag = Resource::HeapTag::Default,
                    Renderer::FrameResourceManager *frameResMgr = nullptr);
    void Shutdown();

    /// 剔除层是否初始化完成（由 Initialize / Shutdown 维护）。
    /// 调用方（如编辑器的 RegisterEditorCullingSystem）必须在 Upload/DispatchCulling 之前判此项，
    /// 否则内部会静默返回、ctx 保持默认空句柄，后续 dispatch 绑定 ptr=0 → D3D12 EXECUTION ERROR #646。
    bool IsInitialized() const { return m_initialized; }

    void ClearFrustum(uint32_t key) { m_spatialIndex.ClearFrustum(key); }

    /// 从相机构建视锥并注册（包装方法：调用方不必自己构造 Renderer::Frustum）
    /// @param key 视锥槽位：0 = 主视口，1..N = 各光源
    /// @param camera 已由调用方加工好的相机（如 CameraMgr 的预测相机）
    void SetFrustum(uint32_t key, const Camera &camera);

    /// 同上，并附带 HZB 元数据（阶段一 CS 据此做屏幕空间遮挡剔除，2026-11-02 恢复接线）
    /// @param hzbIndex    HZB 数组纹理的 Slice 索引（= 视口索引；主视口 = 0）。
    ///                    0xFFFFFFFF = 该视口不做遮挡剔除（无 HZB / 首帧 / 尺寸未就绪）。
    /// @param hzbMipCount HZB 的 mip 层级数（CS 夹取层索引，避免越界 Load）
    /// 注意：调用方必须保证 HZB 资源已由 HzbManager 建好且 SRV 已绑定到阶段一 t1；
    ///       HZB 由上一帧 Opaque 深度构建（RenderPhase::HZB_Build 在 Dispatch 之后），
    ///       首帧/重建时 HZB 被清为远值 1.0 → 不会误剔。
    void SetFrustum(uint32_t key, const Camera &camera, uint32_t hzbIndex, uint32_t hzbMipCount);

    /// 同上，但只更新已存在的槽位（不隐式新增；首帧请用 SetFrustum）
    void UpdateFrustum(uint32_t key, const Camera &camera);

    // ========================================================================
    // 本帧帧资源【段地址】注入（2026-11-01）
    //
    // 为什么需要：FrameResourceManager 的 RingBuffer 把数据分配在【段内偏移】处
    // （Allocate 返回「段基址 + 段内偏移」，偏移每帧前进）。而 SRV/UAV 的
    // FirstElement = (段地址 − 资源基址) / StructureByteStride —— 若消费方传资源基址，
    // FirstElement 恒算成 0，于是永远读写段内第 0 个元素（进程第一帧的陈旧数据）。
    //
    // 规范依据：Docs/bugs/BugFix_GPUInstanceData_SRV_StrideAlignment.md
    //   「分配段起始偏移必须按 Stride 对齐，否则 FirstElement 向下取整错位」
    //
    // 约定：
    //   - 每个入口都是【一帧有效】：Upload 消费后清零，未注入的帧回退资源基址（自洽但会读段头）
    //   - 同一 RingBuffer 一帧只允许分配一次（多次分配会互相破坏 stride 对齐）
    // ========================================================================

    /// CullData 段地址（阶段一 gCullData 的 SRV）
    void SetCullDataAddr(D3D12_GPU_VIRTUAL_ADDRESS addr) { m_pendingCullDataAddr = addr; }

    /// DrawCommands 段地址（CPU 命令模板，BeginFrame 里 COPY 的源）
    void SetDrawCommandsAddr(D3D12_GPU_VIRTUAL_ADDRESS addr) { m_pendingDrawCmdsAddr = addr; }

    /// DrawCommandsUAV 段地址（COPY 目标 + 阶段三 UAV + ExecuteIndirect 参数缓冲）
    void SetDrawCommandsUAVAddr(D3D12_GPU_VIRTUAL_ADDRESS addr) { m_pendingDrawCmdsUAVAddr = addr; }

    /// CullSegTable 段地址（阶段一定位 culldata 段区 seg）
    void SetCullSegTableAddr(D3D12_GPU_VIRTUAL_ADDRESS addr) { m_pendingCullSegAddr = addr; }

    /// BatchSegTable 段地址（阶段一 命令全局索引 = 批次段表[seg] + groupId）
    void SetBatchSegTableAddr(D3D12_GPU_VIRTUAL_ADDRESS addr) { m_pendingBatchSegAddr = addr; }

    /// CompactInstanceData 段地址（阶段三写入目标 + opaque pass t12 读取源）
    void SetCompactInstanceDataAddr(D3D12_GPU_VIRTUAL_ADDRESS addr) { m_pendingCompactAddr = addr; }

    /// Instance 段地址（阶段三 t0 根 SRV = 源实例数据；同时供 t12 间接读取）
    void SetInstanceSegmentAddr(D3D12_GPU_VIRTUAL_ADDRESS addr) { m_pendingInstanceAddr = addr; }

    /// 已完成围栏值：用于判断上一帧的结果回读拷贝是否已经落地（避免 Map 到未完成的拷贝）。
    /// 调用方（编辑器剔除系统）在 Upload 之前注入。
    void SetCompletedFence(uint64_t completedFence) { m_completedFence = completedFence; }

    void Upload(const CullParams &params, uint32_t CullDataCount, uint32_t segmentCount, uint32_t drawCommandsCount);

    void DispatchCulling(Renderer::CommandList &cmd, D3D12_GPU_DESCRIPTOR_HANDLE hzbSRV = {},
                         ID3D12Resource *hzbRes = nullptr);

    SpatialHashGrid &SpatialIndex() { return m_spatialIndex; }
    CullingResourceManager &Resources() { return m_resources; }
    CullingRenderer &Renderer() { return m_renderer; }
    CullingPassContext &CurrentCtx() { return m_currentCtx; }

private:
    SpatialHashGrid m_spatialIndex;     // 模块 1：空间粗筛（粗筛层）
    CullingResourceManager m_resources; // 模块 2a：资源层（缓冲生命周期）
    CullingRenderer m_renderer;         // 模块 2b：执行层（CS dispatch/PSO；持资源层引用）

    Renderer::FrameResourceManager *m_frameRes = nullptr;

    CullingPassContext m_currentCtx;

    bool m_initialized = false;

    // 本帧注入的段地址（一帧有效：Upload 消费后清零；0 = 未注入 → 回退资源基址）
    D3D12_GPU_VIRTUAL_ADDRESS m_pendingCullDataAddr = 0;
    D3D12_GPU_VIRTUAL_ADDRESS m_pendingDrawCmdsAddr = 0;
    D3D12_GPU_VIRTUAL_ADDRESS m_pendingDrawCmdsUAVAddr = 0;
    D3D12_GPU_VIRTUAL_ADDRESS m_pendingCullSegAddr = 0;
    D3D12_GPU_VIRTUAL_ADDRESS m_pendingBatchSegAddr = 0;
    D3D12_GPU_VIRTUAL_ADDRESS m_pendingCompactAddr = 0;
    D3D12_GPU_VIRTUAL_ADDRESS m_pendingInstanceAddr = 0;

    // 诊断回读：提交拷贝时记录的围栏 + 调用方注入的已完成围栏（completed ≥ submit 才读）
    uint64_t m_diagReadbackFence = 0;
    uint64_t m_completedFence = 0;
};

} // namespace CullingLayer
} // namespace DX12Engine
