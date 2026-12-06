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

    // 上传视锥体数组
    std::vector<Renderer::ViewFrustumData> viewFrustums;

    uint32_t viewCount = m_spatialIndex.GetViewFrustumData(viewFrustums);
    if (viewCount > 0)
        m_currentCtx.viewFrustumsSRV = m_resources.UploadViewFrustums(viewFrustums, viewCount);

    CullParams effectiveParams = params;

    // 2026-12-02 M1（多视口层）：把"本次 dispatch 服务的视口索引"写进 CullParams.viewIndex。
    //   默认 0xFFFFFFFF = 全部视口 → 与旧行为逐字节一致；M2 起由 ViewRegistry 每视口设具体值。
    effectiveParams.viewIndex = m_pendingViewIndex;

    // 2026-12-02 Step 2（多视口分段）：输出侧按视口划分命令/计数/紧凑区段，容量上限
    // kMaxCullingViews（资源已按该值扩容）。超上限的视口不参与输出——宁可少一段，
    // 也不能越界写穿相邻段（上一轮 TDR 的直接成因）。
    uint32_t outViewCount = viewCount;
    if (outViewCount > DX12Engine::CullingLayer::CullingResourceManager::kMaxCullingViews) {
        static bool s_viewClampWarned = false;
        if (!s_viewClampWarned) {
            s_viewClampWarned = true;
            Logger::Logger::GetInstance()->Error(
                "[CullingLayer] viewCount={} 超过 kMaxCullingViews={} → 输出侧钳制（分段缓冲容量不足）", viewCount,
                DX12Engine::CullingLayer::CullingResourceManager::kMaxCullingViews);
        }
        outViewCount = DX12Engine::CullingLayer::CullingResourceManager::kMaxCullingViews;
    }
    effectiveParams.gViewCount = outViewCount;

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

    // 2026-12-03 守卫：逐视口模式下本帧**必须有** builder 注入的模板段地址；
    //   缺失时会回退到 ring 资源基址（不是本帧段）→ 拷到旧段内容 → 幽灵绘制（错实例/错材质）。
    //   这里必须显式报错一次，避免又变成"静默错乱"。
    if (m_pendingViewIndex != 0xFFFFFFFFu && m_pendingDrawCmdsAddr == 0) {
        static bool s_tmplAddrWarned = false;
        if (!s_tmplAddrWarned) {
            s_tmplAddrWarned = true;
            Logger::Logger::GetInstance()->Error(
                "[CullingLayer] DrawCommands 模板段地址未注入（view={}）→ 回退到资源基址，"
                "本帧命令模板可能来自旧段（幽灵绘制）。检查 builder 是否调用 SetDrawCommandsAddr",
                m_pendingViewIndex);
        }
    }

    // DrawCommandsUAV（COPY 目标 + 阶段三 UAV + ExecuteIndirect 参数缓冲）
    // 2026-12-02 M2 修复（断言崩溃根因）：每视口模式下 `m_pendingDrawCmdsUAVAddr` 来自
    //   `DrawCommandsUAV_V{n}`，**必须取同源的资源**；若仍取共享的 `DrawCommandsUAV`，
    //   `buildBufferDescriptor` 的 `(addr - baseAddr) % stride == 0` 断言会直接触发
    //   （CullingResourceManager.cpp:427）。
    // 2026-12-02 清理：共享段已废弃 → 资源必须**与该地址同源**（该视口自己的 `_V{v}`），
    //   不再回退到共享的 `DrawCommandsUAV`/`CompactInstanceData`（那会触发
    //   `(addr-base)%stride` 断言）。
    const bool perViewResMode = (m_pendingViewIndex != 0xFFFFFFFFu);
    const uint32_t resViewIndex = perViewResMode ? m_pendingViewIndex : 0u;
    const std::string cmdResName = "DrawCommandsUAV_V" + std::to_string(resViewIndex);
    const std::string cmpResName = "CompactInstanceData_V" + std::to_string(resViewIndex);

    ID3D12Resource *drawCmdsUAVRes = m_frameRes->GetBufferResource(cmdResName);
    const D3D12_GPU_VIRTUAL_ADDRESS drawCmdsUAVAddr =
        m_pendingDrawCmdsUAVAddr != 0 ? m_pendingDrawCmdsUAVAddr : drawCmdsUAVRes->GetGPUVirtualAddress();

    // CompactInstanceData（阶段三写入目标 + opaque pass t12 读取源）
    ID3D12Resource *compactRes = m_frameRes->GetBufferResource(cmpResName);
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
    //
    // 2026-12-02 M2 修复（首帧正常、后续空白/读错的根因之二）：
    //   逐视口模式下一帧内 `Upload` 会被调用 **V 次**；而 CullData / 段表 / Instance 这些
    //   **共享注入**只在循环外注入一次。若这里无条件清零，第二个视口的 Upload 就会拿到 0 →
    //   回退到资源基址（偏移 0）→ 读到错误的 CullData/段表/实例数组 → 输出空白或垃圾
    //   （RenderDoc 抓帧也会因为读到非法内容而崩）。
    //   因此：逐视口模式**只清"每视口"的两项**，共享四项保留给同帧后续视口复用
    //   （builder 每帧都会重新注入，跨帧不会带旧值）。
    if (perViewResMode) {
        // 2026-12-03 修复（"刚开始正常、一移动就变形/材质错乱"根因）：
        //   `m_pendingDrawCmdsAddr` 是 **CPU 命令模板（DrawCommands）的 ring 段地址**，
        //   builder **每帧只注入一次**（共享给所有视口），不属于"每视口"。
        //   此前这里把它和每视口的两项一起清零 → 第二个视口(view1)的 Upload 拿到 0 →
        //   回退到 ring **资源基址**（不是本帧段）→ 从错误位置拷贝命令模板：
        //   空批次保留**旧模板里的非零 instanceCount** → 幽灵绘制（错实例/错材质/矩阵畸形），
        //   且只在 ring 推进后（相机移动）才明显——与"静止初期正常、一动就乱"完全吻合。
        //   现只清"每视口"的两项；模板地址保留给同帧后续视口复用（builder 每帧重新注入）。
        m_pendingDrawCmdsUAVAddr = 0;
        m_pendingCompactAddr = 0;
    } else {
        m_pendingCullDataAddr = 0;
        m_pendingDrawCmdsAddr = 0;
        m_pendingDrawCmdsUAVAddr = 0;
        m_pendingCompactAddr = 0;
        m_pendingCullSegAddr = 0;
        m_pendingBatchSegAddr = 0;
        m_pendingInstanceAddr = 0;
    }

    // 2026-11-01 修复：第三对实参必须是 DrawCommandsUAV（default 堆 + ALLOW_UNORDERED_ACCESS）。
    // DrawCommands 是 upload 堆的 CPU 命令模板（flags=none），对它建 UAV 会触发 D3D12 #340。
    // 元素数用命令数（批数）：UAV 里每个元素是一条 OpaqueIndirectCommand。
    // 2026-12-02 M2：UAV 元素数乘子 —— 每视口独立缓冲只装一个视口 → 1；
    //   共享段模式一份缓冲装 V 段 → kMaxCullingViews。取错会 #345（NumElements 越出缓冲）。
    m_resources.SetViewElementMultiplier(perViewResMode ? 1u : CullingResourceManager::kMaxCullingViews);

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
    // 2026-12-02 Step 2：暴露视口维度，消费端据此算自己那一段的偏移
    //   命令段：view * batchCount * sizeof(OpaqueIndirectCommand)
    //   紧凑段：view * cullDataCount * sizeof(InstanceData)
    m_currentCtx.viewCount = outViewCount;
    m_currentCtx.batchCount = drawCommandsCount;
    // 2026-12-02 M2：记录本次 dispatch 服务的视口身份（0xFFFFFFFF = 全部视口，旧行为）
    m_currentCtx.viewIndex = m_pendingViewIndex;
    m_currentCtx.viewBit =
        (m_pendingViewIndex != 0xFFFFFFFFu && m_pendingViewIndex < 32u) ? (1u << m_pendingViewIndex) : 0u;

    // 2026-12-02 M2：留一份**每视口上下文快照**（消费端按视口取，不再依赖"最后一次 Upload"）
    {
        const uint32_t ctxSlot =
            (m_pendingViewIndex != 0xFFFFFFFFu && m_pendingViewIndex < CullingResourceManager::kMaxCullingViews)
                ? m_pendingViewIndex
                : 0u;
        m_viewCtx[ctxSlot] = m_currentCtx;
    }
}

void CullingLayer::DispatchCulling(Renderer::CommandList &cmd, D3D12_GPU_DESCRIPTOR_HANDLE hzbSRV,
                                   ID3D12Resource *hzbRes) {

    // 更新上下文
    // 2026-12-02：HZB 的 SRV 由**本层按视口写进自己的槽**（有资源建 SRV、无资源写 null），
    //   因此不再需要调用方句柄（参数保留仅为兼容签名）。这样每次 dispatch 绑的都是本视口独占槽，
    //   既不会被别的视口/系统覆写，也不会"沿用上次内容"。
    (void)hzbSRV;
    m_currentCtx.hzbSRV = m_resources.UploadHzbSRV(hzbRes);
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
};

} // namespace CullingLayer
} // namespace DX12Engine
