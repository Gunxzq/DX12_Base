#include "SsrManager.h"

#include "Logger/Logger.h"
#include "Renderer/Effects/Hzb/HzbManager.h" // HZB 射线链（Max = 最近面，SSR 空域跳过）
#include "Renderer/RHI/Command/CommandList/CommandList.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include "Common/d3dx12.h"

using namespace DX12Engine::Resource;

namespace DX12Engine {
namespace Renderer {

// ========================================================================
// cbSSR 布局（规则 13 四端同步：本结构 ↔ SSR.hlsl cbuffer cbSSR
//   ↔ CreateCommittedResource 的 size（256B ≥ sizeof(208B) 且 16B 对齐）↔ memcpy sizeof）
// 文件作用域：Execute（生成阶段写全量）与 Composite（合成阶段补 envEnabled）共用
// ========================================================================
struct SsrCB {
    DirectX::XMFLOAT4X4 viewProj;     // 16 floats（偏移 0）
    DirectX::XMFLOAT4X4 invViewProj;  // 16 floats（偏移 16）
    DirectX::XMFLOAT4 cameraPos;      // 4 floats（偏移 32）
    DirectX::XMFLOAT2 screenSize;     // 2 floats（偏移 36，= 反射图 mip0 × 2）
    DirectX::XMFLOAT2 halfScreenSize; // 2 floats（偏移 38）
    float hzbMipCount;                // 偏移 40：HZB 完整层级数（0 = 未启用 → 逐 texel 步进）
    float hzbDepthMul;                // 偏移 41：投影矩阵 r[2].z（消费端 LinearizeNdc 用）
    float hzbDepthAdd;                // 偏移 42：投影矩阵 r[3].z（同上）
    float ssrPad0;                    // 偏移 43：对齐填充
    float ssrMipCount;                // 偏移 44：反射图 mip 层级数（粗糙度选层上界）
    float ssrMipScale;                // 偏移 45：粗糙度→mip 缩放（0 = 固定 mip0）
    float envEnabled;                 // 偏移 46：1 = 环境 Cubemap 已绑定（未命中/出屏补偿）
    uint32_t frameIndex;              // 偏移 47：帧相位（= FrameCount，随机采样序列，2026-12-02）
    float coneScale;                  // 偏移 48：锥抖动强度（粗糙度² × 该系数；0 = 关闭随机采样）
    float ssrPad1;                    // 偏移 49：对齐填充
    float ssrPad2;                    // 偏移 50：对齐填充
    float ssrPad3;                    // 偏移 51：补齐到 208B（= 13 × 16B，HLSL 常量缓冲按 16B 取整）
};
static_assert(sizeof(SsrCB) == 208, "SsrCB 布局必须与 SSR.hlsl cbSSR 一致（208B = 13 × 16B）");

// 半分辨率反射图格式：R8G8B8A8（RGB=反射色 + A=命中掩码；mip 链供粗糙度模糊采样）
static constexpr DXGI_FORMAT kReflectionFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

// ========================================================================
// 单例（对齐 AmbientOcclusionManager/HzbManager）
// ========================================================================

SsrManager &SsrManager::GetInstance() {
    static SsrManager s_instance;
    return s_instance;
}

// ========================================================================
// 生命周期
// ========================================================================

void SsrManager::Initialize(ID3D12Device *device, Resource::DescriptorHeapCollection *descriptorHeaps,
                            uint32_t renderWidth, uint32_t renderHeight, Resource::HeapTag heapTag,
                            DXGI_FORMAT sceneColorFormat) {
    if (m_initialized) {
        Shutdown();
    }

    m_device = device;
    m_descriptorHeaps = descriptorHeaps;
    m_heapTag = heapTag;

    if (!m_device || !m_descriptorHeaps) {
        return;
    }

    // 反射图 = 半分辨率（viewport/2，最小 1×1）
    BuildResources(std::max(1u, renderWidth / 2), std::max(1u, renderHeight / 2));

    // 初始化 SSR 渲染器（device + 描述符堆 + 堆域标签——规则 17）
    m_renderer.SetDevice(m_device);
    m_renderer.SetDescriptorHeaps(m_descriptorHeaps);
    m_renderer.SetHeapTag(m_heapTag);
    m_renderer.SetSceneColorFormat(sceneColorFormat); // 合成 PSO 目标格式（HDR 开关）——必须在 Initialize 之前
    if (!m_renderer.Initialize()) {
        Logger::Logger::GetInstance()->Error("[SsrManager] SsrRenderer initialize failed");
        return;
    }

    // ── HZB 射线链（RayTrace，2026-11-30 建立；2026-12-01 启用）──
    // 链形态：**NDC 原样值** + Max 归约（= cell 内最近面，Reversed-Z 数值大=近），由 SSR 层级跳跃消费。
    // 2026-12-01 定案：构建端不做深度线性化；线性化在 SSR 采样后由 LinearizeNdc 就地完成。
    // 创建顺序必须在 HzbManager 之后（Editor.cpp 已保证），否则 GetHzbSRV 恒为空。
    // ⚠ SSR 的门控**不得**以 hzbSRV 为空作为前置条件：链缺失应退化为逐 texel 步进，而不是整段不录制。
    static constexpr bool kUseHzbRayChain = true;
    if constexpr (kUseHzbRayChain) {
        auto &hzbMgr = HzbManager::GetInstance();
        if (hzbMgr.IsInitialized()) {
            // 射线步进需要 cell 内「最近面」→ 语义 Nearest（NDC Reversed-Z 下即 max）。
            // 枚举值直传构建着色器 gReduction，不再经过任何编码方向推导。
            HzbChainDesc desc;
            desc.reduction = HzbReduction::Nearest;
            desc.format = DXGI_FORMAT_R32_FLOAT;
            desc.width = std::max(1u, renderWidth);
            desc.height = std::max(1u, renderHeight);
            desc.sliceCount = 1;
            desc.cadence = HzbCadence::EveryFrame;
            desc.depthSourceId = kDefaultHzbDepthSource;
            m_hzbChainId = hzbMgr.CreateChain(desc);
            if (m_hzbChainId == kInvalidHzbChainId) {
                Logger::Logger::GetInstance()->Error("[SsrManager] HZB ray chain creation failed ({}x{})", renderWidth,
                                                     renderHeight);
            } else {
                Logger::Logger::GetInstance()->Info(
                    "[SsrManager] HZB ray chain created: id={} {}x{} space=Ndc reduction=Max(Nearest) "
                    "cadence=EveryFrame",
                    m_hzbChainId, renderWidth, renderHeight);
            }
        } else {
            // 初始化顺序要求：HzbManager 必须先于 SsrManager（Editor.cpp 已保证）
            Logger::Logger::GetInstance()->Error("[SsrManager] HzbManager 未初始化 → 射线链缺失（SSR 将无 HZB）");
        }
    }

    m_initialized = true;
    Logger::Logger::GetInstance()->Info("[SsrManager] initialized: half-res {}x{} format=R8G8B8A8", m_renderWidth,
                                        m_renderHeight);
}

void SsrManager::Shutdown() {
    if (!m_initialized)
        return;

    // 先归还 HZB 射线链（链由本层持有；管理器负责槽位/资源回收）
    if (m_hzbChainId != kInvalidHzbChainId) {
        HzbManager::GetInstance().ReleaseChain(m_hzbChainId);
        m_hzbChainId = kInvalidHzbChainId;
    }

    m_renderer.Shutdown();
    ReleaseResources();

    m_device = nullptr;
    m_descriptorHeaps = nullptr;
    m_initialized = false;
}

// ========================================================================
// 窗口缩放（反射图 = viewport/2，尺寸比对防重复重建，规则 9）
// ========================================================================

void SsrManager::OnResize(uint32_t width, uint32_t height) {
    if (!m_initialized || width == 0 || height == 0)
        return;
    uint32_t halfW = std::max(1u, width / 2);
    uint32_t halfH = std::max(1u, height / 2);
    if (m_renderWidth == halfW && m_renderHeight == halfH)
        return;
    ReleaseResources();
    BuildResources(halfW, halfH);
}

// ========================================================================
// 资源管理（半分辨率反射图 + RTV/SRV）
// ========================================================================

void SsrManager::BuildResources(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0)
        return;

    // ── 半分辨率反射图（R8G8B8A8 + mip 链，ALLOW_RENDER_TARGET | ALLOW_UNORDERED_ACCESS，初始 COMMON） ──
    // mip0 = 全屏 quad 渲染输出；mip1..N-1 = SsrMip.cs.hlsl 逐级 2×2 盒式降采样（粗糙度按层采样）。
    m_mipCount = ComputeMipCount(width, height);
    D3D12_RESOURCE_DESC resDesc = {};
    resDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    resDesc.Width = width;
    resDesc.Height = height;
    resDesc.DepthOrArraySize = 1;
    resDesc.MipLevels = static_cast<UINT16>(m_mipCount);
    resDesc.Format = kReflectionFormat;
    resDesc.SampleDesc.Count = 1;
    // ALLOW_UNORDERED_ACCESS 供 mip1+ 的 CS 写入；UAV 只在生成期使用（屏障对称 COMMON→UAV→COMMON）
    resDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    CD3DX12_HEAP_PROPERTIES defaultHeap(D3D12_HEAP_TYPE_DEFAULT);
    HRESULT hr = m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &resDesc,
                                                   D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&m_reflectionRT));
    if (FAILED(hr) || !m_reflectionRT) {
        Logger::Logger::GetInstance()->Error("[SsrManager] reflection RT CreateCommittedResource failed hr=0x{:X}",
                                             hr);
        return;
    }
    m_reflectionRT->SetName(L"Ssr_ReflectionMap");

    // ── RTV（SSR 绘制输出 = mip0；描述符按资源 desc 默认指向 mip0） ──
    m_rtvSlot = m_descriptorHeaps->Allocate(m_heapTag, PartitionType::Rtv);
    if (m_rtvSlot != UINT32_MAX) {
        m_rtvHandle = m_descriptorHeaps->GetPartitionCpuHandle(PartitionType::Rtv, m_rtvSlot, m_heapTag);
        m_device->CreateRenderTargetView(m_reflectionRT.Get(), nullptr, m_rtvHandle);
    } else {
        Logger::Logger::GetInstance()->Error("[SsrManager] reflection RTV Allocate failed");
    }

    // ── SRV（覆盖整条 mip 链：消费端按粗糙度 SampleLevel 选层，规则 17 同堆域） ──
    m_srvSlot = m_descriptorHeaps->Allocate(m_heapTag, PartitionType::Texture);
    if (m_srvSlot != UINT32_MAX) {
        D3D12_CPU_DESCRIPTOR_HANDLE srvCpu =
            m_descriptorHeaps->GetPartitionCpuHandle(PartitionType::Texture, m_srvSlot, m_heapTag);
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = kReflectionFormat;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = m_mipCount; // 整链（此前固定 1 → 采样只能落 mip0）
        srvDesc.Texture2D.PlaneSlice = 0;
        srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        m_device->CreateShaderResourceView(m_reflectionRT.Get(), &srvDesc, srvCpu);
        m_srvHandle = m_descriptorHeaps->GetPartitionGpuHandle(PartitionType::Texture, m_srvSlot, m_heapTag);
    } else {
        Logger::Logger::GetInstance()->Error("[SsrManager] reflection SRV Allocate failed");
    }

    // ── 每级 mip 一个 UAV（连续槽位，数量 = mipCount）──
    // 索引即 mip 级：m_mipUAVs[i] = mip i。mip0 的 UAV **只作为 mip1 的 u1 源被读取、从不写入**
    // （mip0 由 RTV 渲染）。数量必须等于 mipCount：GenerateMips 的守卫是 `size() >= mipCount`，
    // 少建一个会让整条链静默不生成（RenderDoc 表现为 mip1+ 全空、SSR pass 后无 Dispatch）。
    if (m_mipCount > 1) {
        m_mipUAVBaseSlot = m_descriptorHeaps->AllocateConsecutive(m_heapTag, PartitionType::Texture, m_mipCount);
        if (m_mipUAVBaseSlot == UINT32_MAX) {
            Logger::Logger::GetInstance()->Error("[SsrManager] reflection UAV slots AllocateConsecutive failed (need {})",
                                                 m_mipCount);
        } else {
            m_mipUAVs.clear();
            m_mipUAVs.reserve(m_mipCount);
            for (uint32_t i = 0; i < m_mipCount; ++i) {
                const uint32_t slot = m_mipUAVBaseSlot + i;
                D3D12_CPU_DESCRIPTOR_HANDLE uavCpu =
                    m_descriptorHeaps->GetPartitionCpuHandle(PartitionType::Texture, slot, m_heapTag);
                D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
                uavDesc.Format = kReflectionFormat;
                uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                uavDesc.Texture2D.MipSlice = i;
                uavDesc.Texture2D.PlaneSlice = 0;
                m_device->CreateUnorderedAccessView(m_reflectionRT.Get(), nullptr, &uavDesc, uavCpu);
                m_mipUAVs.push_back(m_descriptorHeaps->GetPartitionGpuHandle(PartitionType::Texture, slot, m_heapTag));
            }
        }
    }
    Logger::Logger::GetInstance()->Info(
        "[SsrManager][Diag] reflection {}x{} mipCount={} uavCount={}（mip0=RTV 渲染并被 UAV 读取为 mip1 源；"
        "mip1..N-1=CS 降采样）",
        width, height, m_mipCount, static_cast<uint32_t>(m_mipUAVs.size()));

    // ── cbSSR UPLOAD 缓冲（root constants → CBV；sizeof(SsrCB)=208B，按 256B 常量缓冲对齐分配） ──
    {
        CD3DX12_HEAP_PROPERTIES uploadHeap(D3D12_HEAP_TYPE_UPLOAD);
        D3D12_RESOURCE_DESC cbDesc = {};
        cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        cbDesc.Width = 256; // ≥ sizeof(SsrCB)=208B（13 × float4）且满足常量缓冲 256B 对齐
        cbDesc.Height = 1;
        cbDesc.DepthOrArraySize = 1;
        cbDesc.MipLevels = 1;
        cbDesc.SampleDesc.Count = 1;
        cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT hrCb = m_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
                                                         D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                         IID_PPV_ARGS(&m_cbUpload));
        if (SUCCEEDED(hrCb) && m_cbUpload) {
            m_cbUpload->SetName(L"Ssr_cbSSR_Upload");
            m_cbAddr = m_cbUpload->GetGPUVirtualAddress();
        } else {
            Logger::Logger::GetInstance()->Error("[SsrManager] cbSSR upload buffer create failed hr=0x{:X}", hrCb);
        }
    }

    m_renderWidth = width;
    m_renderHeight = height;
}

void SsrManager::ReleaseResources() {
    if (m_reflectionRT) {
        m_reflectionRT.Reset();
    }
    if (m_descriptorHeaps) {
        if (m_rtvSlot != UINT32_MAX) {
            m_descriptorHeaps->Free(m_heapTag, PartitionType::Rtv, m_rtvSlot, UINT64_MAX);
            m_rtvSlot = UINT32_MAX;
        }
        if (m_srvSlot != UINT32_MAX) {
            m_descriptorHeaps->Free(m_heapTag, PartitionType::Texture, m_srvSlot, UINT64_MAX);
            m_srvSlot = UINT32_MAX;
        }
        if (m_mipUAVBaseSlot != UINT32_MAX) {
            // 连续槽位整段归还（CreateUnorderedAccessView 建立的 per-mip 描述符随之作废）
            for (uint32_t i = 0; i < m_mipCount; ++i)
                m_descriptorHeaps->Free(m_heapTag, PartitionType::Texture, m_mipUAVBaseSlot + i, UINT64_MAX);
            m_mipUAVBaseSlot = UINT32_MAX;
        }
    }
    m_mipUAVs.clear();
    m_mipCount = 0;
    m_rtvHandle = {};
    m_srvHandle = {};
    m_cbUpload.Reset();
    m_cbAddr = 0;
    m_renderWidth = 0;
    m_renderHeight = 0;
}

// ========================================================================
// SSR 生成入口（RenderPhase::SSR 阶段录制全屏 quad）
// ========================================================================

void SsrManager::Execute(Renderer::CommandList &cmd, D3D12_GPU_DESCRIPTOR_HANDLE normalSRV,
                         D3D12_GPU_DESCRIPTOR_HANDLE depthSRV, D3D12_GPU_DESCRIPTOR_HANDLE materialSRV,
                         D3D12_GPU_DESCRIPTOR_HANDLE hzbSRV, D3D12_GPU_DESCRIPTOR_HANDLE sceneColorSRV,
                         const DirectX::XMFLOAT4X4 &viewProj, const DirectX::XMFLOAT4X4 &invViewProj,
                         const DirectX::XMFLOAT3 &cameraPos, float depthMul, float depthAdd) {
    if (!m_initialized || !m_reflectionRT || m_rtvHandle.ptr == 0)
        return;

    ID3D12GraphicsCommandList *native = cmd.Get();
    if (!native)
        return;
    if (m_cbAddr == 0)
        return;

    // 一次性诊断（2026-11-30）：确认 SSR 绑定的是射线链（Max = 最近面）而不是剔除链。
    // 注意：两条链的 **mip0 都是深度图 1:1 拷贝**，所以"内容看起来和 gSceneDepth 一样"属设计；
    // 要区分只能看 Debug Name（Hzb_Max_Nearest_idN… / Hzb_Min_Farthest_idN…）与 mipCount。
    // 若 mipCount 意外为 1，则 shader 里所有 SampleLevel 都会 clamp 到 mip0 → HZB 完全没用上。
    {
        static bool s_diagLogged = false;
        if (!s_diagLogged) {
            s_diagLogged = true;
            const uint32_t chainMips = HzbManager::GetInstance().GetChainMipCount(m_hzbChainId);
            Logger::Logger::GetInstance()->Info(
                "[SSR][Diag] HZB 射线链 id={} mipCount={} hzbSRV={:#x}（mip0 = 深度 1:1 拷贝，与 DepthStencil "
                "同内容属设计）",
                m_hzbChainId, chainMips, hzbSRV.ptr);
        }
    }

    // 写入 cbSSR（CBV：ViewProj/InvViewProj/CameraPos/全分辨率尺寸/半分辨率尺寸——
    // 布局须与 SSR.hlsl cbuffer cbSSR 完全一致；规则 13 row_major）
    {
        SsrCB cb{};
        cb.viewProj = viewProj;
        cb.invViewProj = invViewProj;
        cb.cameraPos = {cameraPos.x, cameraPos.y, cameraPos.z, 1.0f};
        cb.screenSize = {static_cast<float>(m_renderWidth * 2), static_cast<float>(m_renderHeight * 2)};
        cb.halfScreenSize = {static_cast<float>(m_renderWidth), static_cast<float>(m_renderHeight)};
        // 链未就绪 → mipCount = 0，着色器自动退化为逐 texel 步进（不会因此漏反射）
        cb.hzbMipCount = static_cast<float>(HzbManager::GetInstance().GetChainMipCount(m_hzbChainId));
        cb.hzbDepthMul = depthMul;
        cb.hzbDepthAdd = depthAdd;
        cb.ssrPad0 = 0.0f;
        cb.ssrMipCount = static_cast<float>(m_mipCount);
        // 粗糙度 → mip 的缩放：1.0 = 粗糙度铺满整条链（roughness=0→mip0，=1→最粗）。
        // 反射图 mip0 已是半分辨率，系数不必再放大；后续如需更强模糊可直接调此值。
        cb.ssrMipScale = 1.0f;
        // 环境补偿开关：由 Composite 写入（此处置 0，避免 SSR 生成阶段误用未绑定的 t12）
        cb.envEnabled = 0.0f;
        // 随机采样（2026-12-02）：帧相位与 TAA 共用 FrameCount；锥抖动按粗糙度² 缩放
        cb.frameIndex = m_frameIndex;
        cb.coneScale = m_coneScale;
        cb.ssrPad1 = 0.0f;
        cb.ssrPad2 = 0.0f;

        void *mapped = nullptr;
        if (SUCCEEDED(m_cbUpload->Map(0, nullptr, &mapped))) {
            memcpy(mapped, &cb, sizeof(cb));
            m_cbUpload->Unmap(0, nullptr);
        }
    }

    // 入口屏障：反射图 COMMON → RENDER_TARGET（SSR 全屏 quad 绘制输出；规则 10 对称：出口恢复）
    D3D12_RESOURCE_BARRIER rtIn = CD3DX12_RESOURCE_BARRIER::Transition(
        m_reflectionRT.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
    native->ResourceBarrier(1, &rtIn);

    // 绑定 RTV + 半分辨率视口/裁剪
    native->OMSetRenderTargets(1, &m_rtvHandle, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0, 0, (float)m_renderWidth, (float)m_renderHeight, 0, 1};
    D3D12_RECT sr = {0, 0, (LONG)m_renderWidth, (LONG)m_renderHeight};
    native->RSSetViewports(1, &vp);
    native->RSSetScissorRects(1, &sr);

    // 渲染器绘制（绑定根签名/PSO/CBV/描述符表 + 全屏 quad；cbSSR 已在上方写入 UPLOAD）
    m_renderer.Execute(cmd, normalSRV, depthSRV, materialSRV, hzbSRV, sceneColorSRV, m_cbAddr);

    // 出口屏障：反射图 RENDER_TARGET → COMMON（对称恢复，规则 10）
    D3D12_RESOURCE_BARRIER rtOut = CD3DX12_RESOURCE_BARRIER::Transition(
        m_reflectionRT.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
    native->ResourceBarrier(1, &rtOut);

    // mip 链生成（mip0 已由上面的绘制写入）：mip1..N-1 逐级盒式降采样，供粗糙度选层采样。
    // 内部对称屏障 COMMON→UNORDERED_ACCESS→COMMON（规则 10），mip0 的 RTV 写入已在上方回到 COMMON。
    m_renderer.GenerateMips(cmd, m_reflectionRT.Get(), m_mipUAVs, m_mipCount, m_renderWidth, m_renderHeight);
}

// ========================================================================
// SSR 合成（2026-08-12 全场景光滑表面）：反射图按菲涅尔叠加到 sceneColor
//   sceneColor 的屏障（RTV 输出）由 EditorSsrRenderSystem 管理（合成前 PSR→RENDER_TARGET，
//   合成后 →COMMON）；此处管反射图（COMMON→PSR 输入 → PSR→COMMON，规则 10 对称）
// ========================================================================

void SsrManager::Composite(Renderer::CommandList &cmd, D3D12_CPU_DESCRIPTOR_HANDLE sceneRTV,
                           D3D12_GPU_DESCRIPTOR_HANDLE baseSRV, D3D12_GPU_DESCRIPTOR_HANDLE normalSRV,
                           D3D12_GPU_DESCRIPTOR_HANDLE depthSRV, D3D12_GPU_DESCRIPTOR_HANDLE materialSRV,
                           D3D12_GPU_DESCRIPTOR_HANDLE envMapSRV) {
    if (!m_initialized || !m_reflectionRT || m_srvHandle.ptr == 0 || m_cbAddr == 0)
        return;
    if (sceneRTV.ptr == 0 || baseSRV.ptr == 0 || normalSRV.ptr == 0 || depthSRV.ptr == 0 || materialSRV.ptr == 0)
        return;

    ID3D12GraphicsCommandList *native = cmd.Get();
    if (!native)
        return;

    // 环境补偿开关（未命中/出屏的 (1-A) 混入源）：只在合成阶段有意义——
    // 生成阶段（Execute）不采样 t12，所以那里写 0；这里按实际句柄补写。
    {
        void *mapped = nullptr;
        if (SUCCEEDED(m_cbUpload->Map(0, nullptr, &mapped)) && mapped) {
            auto *cb = static_cast<SsrCB *>(mapped);
            cb->envEnabled = (envMapSRV.ptr != 0) ? 1.0f : 0.0f;
            cb->ssrMipCount = static_cast<float>(m_mipCount);
            m_cbUpload->Unmap(0, nullptr);
        }
    }

    // 入口屏障：反射图 COMMON → PIXEL_SHADER_RESOURCE（合成输入；规则 10 对称：出口恢复）
    D3D12_RESOURCE_BARRIER ssrIn = CD3DX12_RESOURCE_BARRIER::Transition(
        m_reflectionRT.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    native->ResourceBarrier(1, &ssrIn);

    // 合成绘制（CompositePS：基底 + 反射图 + G-buffer → sceneColor；RTV/视口由 SsrRenderer 设置）
    m_renderer.ExecuteComposite(cmd, sceneRTV, baseSRV, m_srvHandle, normalSRV, depthSRV, materialSRV, envMapSRV,
                                m_cbAddr, m_renderWidth * 2, m_renderHeight * 2);

    // 出口屏障：反射图 PIXEL_SHADER_RESOURCE → COMMON（对称恢复，规则 10）
    D3D12_RESOURCE_BARRIER ssrOut = CD3DX12_RESOURCE_BARRIER::Transition(
        m_reflectionRT.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    native->ResourceBarrier(1, &ssrOut);
}

// ========================================================================
// HZB 射线链访问（2026-11-30）
// ========================================================================

D3D12_GPU_DESCRIPTOR_HANDLE SsrManager::GetHzbSRV() const {
    if (m_hzbChainId == kInvalidHzbChainId)
        return {};
    return HzbManager::GetInstance().GetChainSRV(m_hzbChainId);
}

ID3D12Resource *SsrManager::GetHzbResource() const {
    if (m_hzbChainId == kInvalidHzbChainId)
        return nullptr;
    return HzbManager::GetInstance().GetChainResource(m_hzbChainId);
}

} // namespace Renderer
} // namespace DX12Engine
