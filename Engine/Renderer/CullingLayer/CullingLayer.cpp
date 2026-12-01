#include "CullingLayer.h"
#include "Logger/Logger.h"
#include <cstring>
#include <string>

using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;

namespace DX12Engine {
namespace CullingLayer {

CullingLayer &CullingLayer::GetInstance() {
    static CullingLayer instance;
    return instance;
}

void CullingLayer::Initialize(ID3D12Device *device, Resource::DescriptorHeapCollection *descHeaps,
                              Resource::HeapTag heapTag, FrameResourceManager *frameResMgr) {
    // 2026-11-01：原为 `&& !frameResMgr`（把必需参数取反）。FrameResourceManager 是 Bootstrap
    // 的值成员、以地址注入 context（Bootstrap.cpp:612），在 Editor::Initialize 之前就绪，
    // 编辑器路径下恒非空 → 取反后 m_initialized 恒 false，剔除层初始化永不成功。
    m_initialized = (device != nullptr && descHeaps != nullptr && frameResMgr != nullptr);
    m_resources.Initialize(device, descHeaps, heapTag);
    m_renderer.Initialize(device, descHeaps, heapTag);
    m_frameRes = frameResMgr;
}

void CullingLayer::Shutdown() {
    m_renderer.Shutdown();  // 2026-08-19 资源层上收：先渲染器（持资源层引用，须先于资源层销毁）
    m_resources.Shutdown(); // 再资源层（缓冲生命周期收尾）
    m_spatialIndex.Shutdown();
    m_initialized = false;
}

/**
 * @brief 更新视锥体
 * @param key 视锥体key
 * @attention 可以直接传递相机，内部会构建出视锥体
 */
void CullingLayer::SetFrustum(uint32_t key, const Camera &camera) {
    // 无 HZB 元数据（0xFFFFFFFF）→ 阶段一 CS 跳过遮挡剔除，只做视锥剔除
    SetFrustum(key, camera, 0xFFFFFFFFu, 0u);
}

void CullingLayer::SetFrustum(uint32_t key, const Camera &camera, uint32_t hzbIndex, uint32_t hzbMipCount) {
    if (!m_spatialIndex.IsInitialized())
        return;

    Renderer::Frustum frustum;

    Renderer::FrustumUtils::BuildFromCamera(frustum, camera);

    // BuildFromCamera 会把 hzbIndex 复位成 0xFFFFFFFF（无 HZB 语义），此处按调用方意图覆写。
    // 主视口：hzbIndex = HZB 数组纹理 Slice（= 视口索引，当前 1 Slice = 主视口 → 0）。
    frustum.hzbIndex = hzbIndex;
    frustum.hzbMipCount = (hzbIndex == 0xFFFFFFFFu) ? 0u : hzbMipCount;

    m_spatialIndex.SetFrustum(key, frustum);
}

/**
 * @brief 更新视锥体
 * @param key 视锥体key
 * @param camera
 * @attention 可以直接传递相机，内部会构建出视锥体
 */
void CullingLayer::UpdateFrustum(uint32_t key, const Camera &camera) {
    if (!m_spatialIndex.IsInitialized())
        return;

    Renderer::Frustum frustum;

    Renderer::FrustumUtils::BuildFromCamera(frustum, camera);

    m_spatialIndex.UpdateFrustum(key, frustum);
}

void CullingLayer::Upload(const CullParams &params, uint32_t CullDataCount, uint32_t segmentCount,
                          uint32_t drawCommandsCount) {
    if (!m_initialized || !m_frameRes)
        return;

    // ── 诊断回读（2026-11-01，节流 120 帧）────────────────────────────────────
    // 读取【上一帧】EndFrame 拷进 READBACK staging 的剔除结果，用于回答"剔除对不对"：
    //   visible       = gVisibleCount[0]（本帧通过剔除的实例总数）
    //   sumCounts     = Σ gGroupCounts（应与 visible 相等）
    //   counts/offsets= 前 8 个组的计数与前缀和（offsets 必须严格递增）
    // 必须等该帧的拷贝真正完成（completed ≥ 提交时的围栏）才 Map，否则会读到半成品。
    if (m_diagReadbackFence != 0 && m_completedFence >= m_diagReadbackFence && m_currentCtx.diagReadbackRes &&
        m_currentCtx.drawCommandsCount > 0) {
        static uint32_t s_readbackDiag = 0;
        if ((++s_readbackDiag % 120) == 1) {
            void *mapped = nullptr;
            if (SUCCEEDED(m_currentCtx.diagReadbackRes->Map(0, nullptr, &mapped)) && mapped) {
                const uint32_t *u = static_cast<const uint32_t *>(mapped);
                const uint32_t visible = u[0];
                const uint32_t n = m_currentCtx.drawCommandsCount < CullingResourceManager::kDiagMaxCmd
                                       ? m_currentCtx.drawCommandsCount
                                       : CullingResourceManager::kDiagMaxCmd;

                uint32_t sumCounts = 0;
                for (uint32_t i = 0; i < n; ++i)
                    sumCounts += u[1 + i];

                const uint32_t show = n < 8 ? n : 8;
                std::string detail;
                for (uint32_t i = 0; i < show; ++i) {
                    if (i)
                        detail += ", ";
                    detail += std::to_string(u[1 + i]) + "/" + std::to_string(u[1 + n + i]);
                }
                m_currentCtx.diagReadbackRes->Unmap(0, nullptr);

                Logger::Logger::GetInstance()->Info(
                    "[CullingLayer][Diag] readback: visible={} sumCounts={} cmds={} | 组 c/o: {}", visible,
                    sumCounts, n, detail);
                Logger::Logger::GetInstance()->Flush();
            }
        }
    }

    // 本帧回读目标（EndFrame 会把结果拷进来）
    m_currentCtx.diagReadbackRes = m_resources.GetDiagReadbackRes();

    // 上传视锥体数组
    std::vector<Renderer::ViewFrustumData> viewFrustums;

    uint32_t viewCount = m_spatialIndex.GetViewFrustumData(viewFrustums);
    if (viewCount > 0)
        m_currentCtx.viewFrustumsSRV = m_resources.UploadViewFrustums(viewFrustums, viewCount);

    // 2026-11-02 Step 1（阴影回归）：视口数改由「实际注册的视锥数」决定，覆写调用方传入值。
    // 此前编辑器硬编码 params.gViewCount = 1，而光源视锥（key=1）早已注册并上传，
    // 于是阶段一 CS 只循环视口 0 → 光源视口从未参与判定（可见掩码永远只有 bit0）。
    // 单一真相源放在这里：注册了几个视锥就判定几个视口，调用方不必同步。
    // 上限由 SpatialHashGrid 的 kMaxCachedFrustums 保证（1 主 + 8 光源），无需再夹取。
    // 注意：本步只让「判定」覆盖全部视口；gGroupCounts/gDrawCommands 仍是单视口语义，
    //      光源独有的可见实例会一并计入主视口计数（绘制时被视锥裁剪，画面不变但略有浪费），
    //      这属于 Step 2（每视口计数与前缀和）要解决的问题。
    CullParams effectiveParams = params;
    effectiveParams.gViewCount = viewCount;

    // 诊断（2026-11-01，节流 120 帧，带 flush 保证崩溃前落地）：
    // 阶段一的可见性判定完全取决于这份输入——viewBit 必须为 1（主视口 1u<<0），
    // planes 必须是归一化的 6 个不同平面（法线朝内，w 为负的偏移量）。
    // 若 GPU 侧 gVisibleCount 远小于实例数，先对照这条日志排除输入数据问题。
    if (viewCount > 0) {
        static uint32_t s_vfDiag = 0;
        if ((++s_vfDiag % 120) == 1) {
            const auto &f0 = viewFrustums[0];
            Logger::Logger::GetInstance()->Info(
                "[CullingLayer][Diag] viewFrustums={} gViewCount={} inst={} | f0 viewBit={} hzb={}/{} | "
                "p0=({:.4f},{:.4f},{:.4f},{:.4f}) p1=({:.4f},{:.4f},{:.4f},{:.4f}) "
                "p2=({:.4f},{:.4f},{:.4f},{:.4f}) p3=({:.4f},{:.4f},{:.4f},{:.4f}) "
                "p4=({:.4f},{:.4f},{:.4f},{:.4f}) p5=({:.4f},{:.4f},{:.4f},{:.4f})",
                viewCount, effectiveParams.gViewCount, CullDataCount, f0.viewBit, f0.hzbIndex, f0.hzbMipCount,
                f0.planes[0].x, f0.planes[0].y,
                f0.planes[0].z, f0.planes[0].w, f0.planes[1].x, f0.planes[1].y, f0.planes[1].z, f0.planes[1].w,
                f0.planes[2].x, f0.planes[2].y, f0.planes[2].z, f0.planes[2].w, f0.planes[3].x, f0.planes[3].y,
                f0.planes[3].z, f0.planes[3].w, f0.planes[4].x, f0.planes[4].y, f0.planes[4].z, f0.planes[4].w,
                f0.planes[5].x, f0.planes[5].y, f0.planes[5].z, f0.planes[5].w);
            Logger::Logger::GetInstance()->Flush();
        }
    }

    // 上传cullParams —— 返回值必须接住并写进 ctx。
    // 2026-11-01 修复（GBV #961 + TDR 根因）：此前返回值被丢弃，ctx.cullParamsAddr 恒为 0，
    // 三个阶段都以地址 0 绑定 b0 → 着色器读到的 gInstanceCount/gBatchCount 全是垃圾 →
    //   阶段一 dtid 边界失效（gCullData 越界读）
    //   阶段二 for (g < gBatchCount) 单线程串行循环跑飞 → GPU 空转 → DXGI_ERROR_DEVICE_HUNG
    m_currentCtx.cullParamsAddr = m_resources.UploadCullParams(effectiveParams);
    if (m_currentCtx.cullParamsAddr == 0) {
        static bool s_warnedOnce = false;
        if (!s_warnedOnce) {
            s_warnedOnce = true;
            Logger::Logger::GetInstance()->Error(
                "[CullingLayer] UploadCullParams 失败（CullParams 缓冲无效/Map 失败）——本帧剔除将整体跳过；"
                "若继续绑地址 0 的 CBV，阶段二会因 gBatchCount 是垃圾值而进入超长循环 → TDR");
            Logger::Logger::GetInstance()->Flush();
        }
    }

    // 清零
    m_resources.UploadZeroCounts(CullDataCount);

    // Instance（阶段三 t0 根 SRV = 源实例数据；同时供 t12 间接读取）
    ID3D12Resource *instanceRes = m_frameRes->GetBufferResource("Instance");
    const D3D12_GPU_VIRTUAL_ADDRESS instanceAddr =
        m_pendingInstanceAddr != 0 ? m_pendingInstanceAddr : instanceRes->GetGPUVirtualAddress();

    // 诊断（2026-11-01，节流 120 帧）：阶段三把 ctx.instanceSegmentAddr 作为 t0 的 Root SRV 去读
    // gSourceInstanceData[srcSlot]。GBV #961 报「Bytes available from view start ≈ 3.6GB」这种天文数字，
    // 只有两种可能：① 该地址落在资源之外（delta 越界）；② srcSlot 是垃圾值导致偏移溢出。
    // 这条日志直接给出 delta 与 in/out-of-range 判定，用来区分两者。
    {
        static uint32_t s_instDiag = 0;
        if ((++s_instDiag % 120) == 1) {
            const D3D12_RESOURCE_DESC instDesc = instanceRes->GetDesc();
            const D3D12_GPU_VIRTUAL_ADDRESS instBase = instanceRes->GetGPUVirtualAddress();
            const int64_t delta = static_cast<int64_t>(instanceAddr - instBase);
            const bool inRange = delta >= 0 && static_cast<uint64_t>(delta) < instDesc.Width;
            Logger::Logger::GetInstance()->Info(
                "[CullingLayer][Diag] Instance rootSRV=0x{:X} base=0x{:X} size={} delta={} -> {}", instanceAddr,
                instBase, instDesc.Width, delta, inRange ? "in-range" : "OUT-OF-RANGE");
            Logger::Logger::GetInstance()->Flush();
        }
    }

    // ── 三个关键帧资源：优先用【本帧段地址】，未注入则回退资源基址 ──
    // 规范依据 Docs/bugs/BugFix_GPUInstanceData_SRV_StrideAlignment.md：
    //   FirstElement = (段地址 − 基址) / StructureByteStride，必须精确整除；
    //   若这里传资源基址，FirstElement 恒为 0 → 永远读写段内第 0 个元素（进程第一帧的陈旧数据）。

    // CullData（阶段一 gCullData 的 SRV）
    ID3D12Resource *cullRes = m_frameRes->GetBufferResource("CullData");
    const D3D12_GPU_VIRTUAL_ADDRESS cullAddr =
        m_pendingCullDataAddr != 0 ? m_pendingCullDataAddr : cullRes->GetGPUVirtualAddress();

    // DrawCommands（CPU 命令模板，BeginFrame 里 COPY 的源）
    ID3D12Resource *drawCmdsRes = m_frameRes->GetBufferResource("DrawCommands");
    const D3D12_GPU_VIRTUAL_ADDRESS drawCmdsAddr =
        m_pendingDrawCmdsAddr != 0 ? m_pendingDrawCmdsAddr : drawCmdsRes->GetGPUVirtualAddress();

    // DrawCommandsUAV（COPY 目标 + 阶段三 UAV + ExecuteIndirect 参数缓冲）
    ID3D12Resource *drawCmdsUAVRes = m_frameRes->GetBufferResource("DrawCommandsUAV");
    const D3D12_GPU_VIRTUAL_ADDRESS drawCmdsUAVAddr =
        m_pendingDrawCmdsUAVAddr != 0 ? m_pendingDrawCmdsUAVAddr : drawCmdsUAVRes->GetGPUVirtualAddress();

    // CompactInstanceData（阶段三写入目标 + opaque pass t12 读取源）
    ID3D12Resource *compactRes = m_frameRes->GetBufferResource("CompactInstanceData");
    const D3D12_GPU_VIRTUAL_ADDRESS compactAddr =
        m_pendingCompactAddr != 0 ? m_pendingCompactAddr : compactRes->GetGPUVirtualAddress();

    // CullSegTable（阶段一按 globalIndex 定位 culldata 段区 seg）
    ID3D12Resource *cullSegRes = m_frameRes->GetBufferResource("CullSegTable");
    const D3D12_GPU_VIRTUAL_ADDRESS cullSegAddr =
        m_pendingCullSegAddr != 0 ? m_pendingCullSegAddr : cullSegRes->GetGPUVirtualAddress();

    // BatchSegTable（阶段一 命令全局索引 = 批次段表[seg] + groupId）
    ID3D12Resource *batchSegRes = m_frameRes->GetBufferResource("BatchSegTable");
    const D3D12_GPU_VIRTUAL_ADDRESS batchSegAddr =
        m_pendingBatchSegAddr != 0 ? m_pendingBatchSegAddr : batchSegRes->GetGPUVirtualAddress();

    // 一帧有效：消费即清零。这样某个帧没注入时（如空场景）会回退基址，
    // 而不是误用上一帧的过期段地址。
    m_pendingCullDataAddr = 0;
    m_pendingDrawCmdsAddr = 0;
    m_pendingDrawCmdsUAVAddr = 0;
    m_pendingCompactAddr = 0;
    m_pendingCullSegAddr = 0;
    m_pendingBatchSegAddr = 0;
    m_pendingInstanceAddr = 0;

    // 2026-11-01 修复：第三对实参必须是 DrawCommandsUAV（default 堆 + ALLOW_UNORDERED_ACCESS）。
    // DrawCommands 是 upload 堆的 CPU 命令模板（flags=none），对它建 UAV 会触发 D3D12 #340。
    // 元素数用命令数（批数）：UAV 里每个元素是一条 OpaqueIndirectCommand。
    m_resources.UploadSRVs(cullAddr, cullRes, drawCmdsUAVAddr, drawCmdsUAVRes, compactAddr, compactRes, cullSegAddr,
                           cullSegRes, batchSegAddr, batchSegRes, CullDataCount, segmentCount, drawCommandsCount);

    // 更新上下文UAV
    m_currentCtx.groupCountsUAV = m_resources.GetGroupCountsUAV();
    m_currentCtx.visibleListUAV = m_resources.GetVisibleListUAV();
    m_currentCtx.visibleCountUAV = m_resources.GetVisibleCountUAV();
    m_currentCtx.groupOffsetsUAV = m_resources.GetGroupOffsetsUAV();
    m_currentCtx.groupAtomicUAV = m_resources.GetGroupAtomicUAV();
    m_currentCtx.drawCommandsUAV = m_resources.GetDrawCommandsUAV();
    m_currentCtx.compactInstanceDataUAV = m_resources.GetCompactInstanceDataUAV();

    // 更新上下文SRV
    m_currentCtx.cullDataSRV = m_resources.GetCullDataSRV();
    m_currentCtx.cullSegSRV = m_resources.GetCullSegSRV();
    m_currentCtx.batchSegSRV = m_resources.GetBatchSegSRV();

    // 更新上下文资源引用
    m_currentCtx.groupCountsRes = m_resources.GetGroupCountsRes();
    m_currentCtx.visibleListRes = m_resources.GetVisibleListRes();
    m_currentCtx.visibleCountRes = m_resources.GetVisibleCountRes();
    m_currentCtx.groupOffsetsRes = m_resources.GetGroupOffsetsRes();
    m_currentCtx.groupAtomicRes = m_resources.GetGroupAtomicRes();
    m_currentCtx.compactInstanceDataRes = compactRes;
    m_currentCtx.zeroCountsUploadRes = m_resources.GetZeroCountsUploadRes();

    m_currentCtx.drawCommandsUploadRes = drawCmdsRes;
    m_currentCtx.drawCommandsUAVRes = drawCmdsUAVRes;

    // 更新上下文地址
    m_currentCtx.drawCommandsUploadAddr = drawCmdsAddr;
    m_currentCtx.drawCommandsUAVAddr = drawCmdsUAVAddr;
    m_currentCtx.instanceSegmentAddr = instanceAddr;
    // 紧凑列表本帧段地址：阶段三写入起点，也是 opaque pass t12 的读取起点（两者必须同一地址）
    m_currentCtx.compactInstanceDataAddr = compactAddr;

    // 更新上下文计数
    m_currentCtx.cullDataCount = CullDataCount;
    m_currentCtx.segmentCount = segmentCount;
    m_currentCtx.drawCommandsCount = drawCommandsCount;
}

void CullingLayer::DispatchCulling(Renderer::CommandList &cmd, D3D12_GPU_DESCRIPTOR_HANDLE hzbSRV,
                                   ID3D12Resource *hzbRes) {

    // 更新上下文
    m_currentCtx.hzbSRV = hzbSRV;
    // HZB 资源：BeginFrame 的入口屏障（COMMON→NPSR）与 EndFrame 的出口屏障（NPSR→COMMON）都依赖它。
    // 此前只赋了 hzbSRV，hzbRes 始终为 nullptr → 两个屏障因 `if (ctx.hzbRes)` 恒假而全程空转。
    m_currentCtx.hzbRes = hzbRes;

    // 守卫（2026-11-01）：CBV 地址无效（Upload 里 UploadCullParams 失败）→ 整帧跳过三段派发。
    // 若仍以地址 0 绑 b0：阶段一 `dtid.x >= gInstanceCount` 边界失效（gCullData 越界读）；
    // 阶段二 `for (g < gBatchCount)` 拿到垃圾上界 → 单线程串行循环跑飞 → GPU 空转 →
    // DXGI_ERROR_DEVICE_HUNG（TDR）。GBV #961「Root Parameter Index 0, Resource: <deleted>」即此。
    if (m_currentCtx.cullParamsAddr == 0) {
        static bool s_cbvWarnedOnce = false;
        if (!s_cbvWarnedOnce) {
            s_cbvWarnedOnce = true;
            Logger::Logger::GetInstance()->Error(
                "[CullingLayer] ctx.cullParamsAddr == 0（CullParams CBV 无有效地址）——整帧跳过剔除派发；"
                "否则阶段二会以垃圾 gBatchCount 跑飞导致 TDR");
            Logger::Logger::GetInstance()->Flush();
        }
        return;
    }

    // 按 Docs/architecture/rendering/RenderPipelineSpecification.md §5.1「渲染器规范」：
    //   ⑤ 设置描述符堆 → ⑥ Renderer::BeginFrame（pass 级前置）→ ⑦ 逐项/逐阶段录制 → ⑧ Renderer::EndFrame
    // CullingRenderer::BeginFrame 承担 ⑤+⑥：绑 CBV_SRV_UAV 堆、DrawCommands→DrawCommandsUAV 的 COPY、
    // groupCounts/visibleCount 清零、HZB 入口屏障（COMMON→NPSR）；
    // EndFrame 收对称的 HZB 出口屏障（NPSR→COMMON）。
    // 缺了这一步，命令列表上没有描述符堆 → 根描述符表绑定必然报 #708 SET_DESCRIPTOR_TABLE_INVALID。
    m_renderer.BeginFrame(cmd, m_currentCtx);

    // 诊断（2026-11-01，节流 120 帧）：放在 BeginFrame 之后，才能反映"绑堆后"的真实状态。
    // 判读方式：
    //   cbv=0                     → CullParams 上传失败（本轮 #961/TDR 的成因）
    //   SRV 非 0 而某个 UAV 为 0  → 该 UAV 槽位未分配
    //   全部非 0 却仍报 #646      → 堆未绑定或槽位跨堆（HeapTag 不一致）
    {
        static uint32_t s_dispatchDiag = 0;
        if ((++s_dispatchDiag % 120) == 1) {
            Logger::Logger::GetInstance()->Info(
                "[CullingLayer][Diag] dispatch: heapBound={} cbv={:X} SRV={:X}/{:X}/{:X}/{:X} "
                "UAV gc={:X} vl={:X} vc={:X} go={:X} ga={:X} dc={:X} ci={:X} counts inst={} seg={} cmd={}",
                m_renderer.IsDescriptorHeapBound() ? 1 : 0, m_currentCtx.cullParamsAddr, m_currentCtx.cullDataSRV.ptr,
                m_currentCtx.cullSegSRV.ptr, m_currentCtx.batchSegSRV.ptr, m_currentCtx.viewFrustumsSRV.ptr,
                m_currentCtx.groupCountsUAV.ptr, m_currentCtx.visibleListUAV.ptr, m_currentCtx.visibleCountUAV.ptr,
                m_currentCtx.groupOffsetsUAV.ptr, m_currentCtx.groupAtomicUAV.ptr, m_currentCtx.drawCommandsUAV.ptr,
                m_currentCtx.compactInstanceDataUAV.ptr, m_currentCtx.cullDataCount, m_currentCtx.segmentCount,
                m_currentCtx.drawCommandsCount);
            // 同上：FlushLevel=Error，异步日志在崩溃时会丢 info/warn，诊断点手动刷盘
            Logger::Logger::GetInstance()->Flush();
        }
    }

    // 依次阶段调用
    m_renderer.DispatchInstanceCulling(cmd, m_currentCtx);
    m_renderer.DispatchInstanceCullPrefixSum(cmd, m_currentCtx);
    m_renderer.DispatchInstanceCullCompact(cmd, m_currentCtx);

    m_renderer.EndFrame(cmd, m_currentCtx);

    // 记录本帧回读拷贝提交时的围栏：下一帧只有 completedFence ≥ 该值才 Map（避免读到未完成的拷贝）
    if (m_frameRes)
        m_diagReadbackFence = m_frameRes->GetCurrentFence();
};

} // namespace CullingLayer
} // namespace DX12Engine
