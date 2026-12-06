#include "HzbManager.h"

#include <string>  // std::to_wstring（资源命名：归约方向 + id，便于 RenderDoc 区分两条链）
#include <utility> // std::move（链容器 push_back）

#include "Logger/Logger.h"
#include "Renderer/RHI/Command/CommandList/CommandList.h"
#include "Renderer/RHI/Command/CommandManager.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include "Resource/GpuResourceManager.h"
#include "Common/d3dx12.h"

using namespace DX12Engine::Resource;

namespace DX12Engine {
namespace Renderer {

// 默认 HZB 链格式（深度降采样，单通道）。R16_FLOAT 由链描述显式指定时才使用。
static constexpr DXGI_FORMAT kDefaultHzbFormat = DXGI_FORMAT_R32_FLOAT;

// ========================================================================
// 单例（对齐 AmbientOcclusionManager::GetInstance）
// ========================================================================

HzbManager &HzbManager::GetInstance() {
    static HzbManager s_instance;
    return s_instance;
}

// ========================================================================
// 生命周期
// ========================================================================

void HzbManager::Initialize(ID3D12Device *device, Resource::DescriptorHeapCollection *descriptorHeaps,
                            uint32_t renderWidth, uint32_t renderHeight, Resource::HeapTag heapTag,
                            CommandManager *cmdMgr) {
    if (m_initialized) {
        Shutdown();
    }

    m_device = device;
    m_descriptorHeaps = descriptorHeaps;
    m_heapTag = heapTag;
    m_cmdMgr = cmdMgr;

    if (!m_device || !m_descriptorHeaps) {
        return;
    }

    m_renderWidth = renderWidth;
    m_renderHeight = renderHeight;

    // 默认链（2026-11-30 链模型）：Min（最远面）/ R32 / 全分辨率 / 1 slice / **OnDemand**。
    // cadence=OnDemand 表示"仅 dirty 时构建"——剔除链静止时复用上一帧 HZB（两趟语义），
    // 由上层在"深度可能变化"（相机 ViewProj / 场景切换 / 动态内容）时 MarkDirty。
    {
        HzbChainDesc desc;
        desc.reduction = HzbReduction::Farthest; // 保守遮挡剔除 → 存最远面
        desc.format = kDefaultHzbFormat;
        desc.width = renderWidth;
        desc.height = renderHeight;
        desc.sliceCount = 1;
        desc.cadence = HzbCadence::OnDemand;
        desc.depthSourceId = kDefaultHzbDepthSource; // = 主视口深度
        m_defaultChain = CreateChain(desc);
        if (m_defaultChain == kInvalidHzbChainId) {
            Logger::Logger::GetInstance()->Error("[HzbManager] default HZB chain creation failed");
        }
    }

    // 初始化 HZB 构建器（device + 描述符堆 + 堆域标签——规则 17）
    m_renderer.SetDevice(m_device);
    m_renderer.SetDescriptorHeaps(m_descriptorHeaps);
    m_renderer.SetHeapTag(m_heapTag);
    if (!m_renderer.Initialize()) {
        Logger::Logger::GetInstance()->Error("[HzbManager] HzbRenderer initialize failed");
        return;
    }

    m_initialized = true;
    // 如实打印默认链语义：此前 "reduction=Min" 是硬编码字符串，与实际 desc 脱节，
    // 排查默认值问题时会被误导（2026-12-01 GPU 剔除排查）。
    {
        const Chain *defChain = FindChain(m_defaultChain);
        Logger::Logger::GetInstance()->Info(
            "[HzbManager] initialized: {}x{} chain={} mipCount={} format=R32_FLOAT slices=1 reduction={} "
            "initValue={}",
            m_renderWidth, m_renderHeight, m_defaultChain, GetChainMipCount(m_defaultChain),
            (defChain && defChain->desc.reduction == HzbReduction::Nearest) ? "Nearest" : "Farthest",
            defChain ? DegenerateInitValue(defChain->desc) : 0.0f);
    }
}

void HzbManager::Shutdown() {
    if (!m_initialized)
        return;

    m_renderer.Shutdown();
    for (auto &chain : m_chains) {
        ReleaseChainResources(chain);
    }
    m_chains.clear();
    m_defaultChain = kInvalidHzbChainId;

    m_device = nullptr;
    m_descriptorHeaps = nullptr;
    m_cmdMgr = nullptr;
    m_renderWidth = 0;
    m_renderHeight = 0;
    m_initialized = false;
}

// ========================================================================
// 窗口缩放（尺寸比对防重复重建，规则 9；所有链按新尺寸重建）
// ========================================================================

void HzbManager::OnResize(uint32_t width, uint32_t height) {
    if (!m_initialized || width == 0 || height == 0)
        return;
    if (m_renderWidth == width && m_renderHeight == height)
        return;

    m_renderWidth = width;
    m_renderHeight = height;

    for (auto &chain : m_chains) {
        if (chain.valid == false && chain.texture == nullptr)
            continue; // 已释放的链（占位槽）跳过
        ReleaseChainResources(chain);
        chain.desc.width = width;
        chain.desc.height = height;
        if (!BuildChain(chain)) {
            Logger::Logger::GetInstance()->Error("[HzbManager] chain rebuild failed after resize {}x{}", width, height);
        }
    }
}

// ========================================================================
// 链 API
// ========================================================================

HzbChainId HzbManager::CreateChain(const HzbChainDesc &desc) {
    if (!m_device || !m_descriptorHeaps) {
        Logger::Logger::GetInstance()->Error("[HzbManager] CreateChain before Initialize");
        return kInvalidHzbChainId;
    }
    if (desc.width == 0 || desc.height == 0 || desc.sliceCount == 0) {
        Logger::Logger::GetInstance()->Error("[HzbManager] CreateChain invalid desc ({}x{}, slices={})", desc.width,
                                             desc.height, desc.sliceCount);
        return kInvalidHzbChainId;
    }
    // 深度源绑定在**创建时**就明确（多视口：主相机/各阴影视口各自一个 sourceId）
    if (desc.depthSourceId >= kMaxHzbDepthSources) {
        Logger::Logger::GetInstance()->Error("[HzbManager] CreateChain depthSourceId out of range (id={}, max={})",
                                             desc.depthSourceId, kMaxHzbDepthSources - 1);
        return kInvalidHzbChainId;
    }

    // 索引 0 保留（kInvalidHzbChainId = 0），id 从 1 开始
    if (m_chains.empty())
        m_chains.emplace_back();

    Chain chain;
    chain.desc = desc;
    chain.desc.format = (desc.format == DXGI_FORMAT_R16_FLOAT) ? desc.format : kDefaultHzbFormat;
    m_chains.push_back(std::move(chain));

    const HzbChainId id = static_cast<HzbChainId>(m_chains.size() - 1);
    m_chains[id].id = id; // 资源命名/诊断用（BuildChain 据此区分两条链）
    if (!BuildChain(m_chains[id])) {
        Logger::Logger::GetInstance()->Error("[HzbManager] CreateChain build failed (id={})", id);
    }
    return id;
}

void HzbManager::ReleaseChain(HzbChainId id) {
    Chain *chain = FindChain(id);
    if (!chain)
        return;
    ReleaseChainResources(*chain);
    chain->desc = HzbChainDesc{};
}

bool HzbManager::IsChainValid(HzbChainId id) const {
    const Chain *chain = FindChain(id);
    return chain && chain->valid && chain->texture != nullptr;
}

D3D12_GPU_DESCRIPTOR_HANDLE HzbManager::GetChainSRV(HzbChainId id) const {
    const Chain *chain = FindChain(id);
    return (chain && chain->valid) ? chain->srvHandle : D3D12_GPU_DESCRIPTOR_HANDLE{};
}

ID3D12Resource *HzbManager::GetChainResource(HzbChainId id) const {
    const Chain *chain = FindChain(id);
    return (chain && chain->valid) ? chain->texture.Get() : nullptr;
}

uint32_t HzbManager::GetChainMipCount(HzbChainId id) const {
    const Chain *chain = FindChain(id);
    return (chain && chain->valid) ? chain->mipCount : 0u;
}

void HzbManager::MarkDirty(HzbChainId id) {
    Chain *chain = FindChain(id);
    if (!chain || !chain->valid)
        return;
    // 机制性职责：只记录"深度可能变化"，不解释原因、不判频率（cadence 仅为元数据）
    chain->dirty = true;
}

HzbManager::Chain *HzbManager::FindChain(HzbChainId id) {
    if (id == kInvalidHzbChainId || id >= m_chains.size())
        return nullptr;
    return &m_chains[id];
}

const HzbManager::Chain *HzbManager::FindChain(HzbChainId id) const {
    if (id == kInvalidHzbChainId || id >= m_chains.size())
        return nullptr;
    return &m_chains[id];
}

// ========================================================================
// 资源管理（Texture2DArray + 每 mip 数组 UAV）
// ========================================================================

bool HzbManager::BuildChain(Chain &chain) {
    const HzbChainDesc &desc = chain.desc;
    if (!m_device || !m_descriptorHeaps || desc.width == 0 || desc.height == 0)
        return false;

    chain.mipCount = ComputeMipCount(desc.width, desc.height);

    // ── HZB mip 链纹理（默认 R32_FLOAT；ALLOW_UNORDERED_ACCESS；初始 COMMON——使用方对称屏障） ──
    // 始终按数组分配（ArraySize = sliceCount，当前 1）：shader 侧统一 Texture2DArray + slice 索引，
    // 多视口接入时只改 sliceCount，不改声明与取 SRV 的路径。
    D3D12_RESOURCE_DESC resDesc = {};
    resDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    resDesc.Width = desc.width;
    resDesc.Height = desc.height;
    resDesc.DepthOrArraySize = static_cast<UINT16>(desc.sliceCount);
    resDesc.MipLevels = static_cast<UINT16>(chain.mipCount);
    resDesc.Format = desc.format;
    resDesc.SampleDesc.Count = 1;
    resDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    CD3DX12_HEAP_PROPERTIES defaultHeap(D3D12_HEAP_TYPE_DEFAULT);
    HRESULT hr = m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &resDesc,
                                                   D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&chain.texture));
    if (FAILED(hr) || !chain.texture) {
        Logger::Logger::GetInstance()->Error("[HzbManager] HZB texture CreateCommittedResource failed hr=0x{:X}", hr);
        return false;
    }
    // 资源命名（2026-11-30）：把归约方向 + 链 id + 尺寸写进 Debug Name，
    // RenderDoc 里能直接区分"剔除链(Min=最远面)"与"射线链(Max=最近面)"，避免误判绑定。
    // 注意：两条链的 mip0 都是深度图 1:1 拷贝，所以"内容看起来像深度"是设计而非绑定错误。
    {
        std::wstring texName = L"Hzb_";
        // 命名带归约语义（内容恒为 NDC）：Farthest = 最远面（剔除链）/ Nearest = 最近面（射线链）
        texName += (desc.reduction == HzbReduction::Nearest) ? L"Nearest" : L"Farthest";
        texName += L"_id" + std::to_wstring(chain.id);
        texName += L"_" + std::to_wstring(desc.width) + L"x" + std::to_wstring(desc.height);
        chain.texture->SetName(texName.c_str());
        // 诊断：资源**实际**创建的 mip 数（与 RenderDoc 里看到的 MipLevels 对照）。
        // 若这里 >1 而 RenderDoc 显示 1，说明是 SRV 描述（MostDetailedMip/MipLevels）而非资源问题。
        const D3D12_RESOURCE_DESC created = chain.texture->GetDesc();
        Logger::Logger::GetInstance()->Info(
            "[HzbManager][Diag] chain id={} resource created: {}x{} MipLevels={} ArraySize={} desc.mipCount={}",
            chain.id, static_cast<uint32_t>(created.Width), created.Height, created.MipLevels, created.DepthOrArraySize,
            chain.mipCount);
    }

    // ── 数组 SRV（消费方统一采样源：MostDetailedMip=0，MipLevels=mipCount，ArraySize=sliceCount） ──
    chain.srvSlot = m_descriptorHeaps->Allocate(m_heapTag, PartitionType::Texture);
    if (chain.srvSlot == UINT32_MAX) {
        Logger::Logger::GetInstance()->Error("[HzbManager] HZB SRV slot Allocate failed");
        return false;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu =
        m_descriptorHeaps->GetPartitionCpuHandle(PartitionType::Texture, chain.srvSlot, m_heapTag);
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = desc.format;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2DArray.MostDetailedMip = 0;
    srvDesc.Texture2DArray.MipLevels = chain.mipCount;
    srvDesc.Texture2DArray.FirstArraySlice = 0;
    srvDesc.Texture2DArray.ArraySize = desc.sliceCount;
    srvDesc.Texture2DArray.PlaneSlice = 0;
    srvDesc.Texture2DArray.ResourceMinLODClamp = 0.0f;
    m_device->CreateShaderResourceView(chain.texture.Get(), &srvDesc, srvCpu);
    chain.srvHandle = m_descriptorHeaps->GetPartitionGpuHandle(PartitionType::Texture, chain.srvSlot, m_heapTag);

    // ── 每级 mip 一个【数组】UAV（覆盖全部 slice；shader 用 dispatchThreadID.z 选 slice） ──
    // 描述符数量 = mipCount（不是 mipCount × sliceCount）——数组 UAV 天然覆盖 slice 维度。
    chain.uavBaseSlot = m_descriptorHeaps->AllocateConsecutive(m_heapTag, PartitionType::Texture, chain.mipCount);
    if (chain.uavBaseSlot == UINT32_MAX) {
        Logger::Logger::GetInstance()->Error("[HzbManager] HZB UAV slots AllocateConsecutive failed (need {})",
                                             chain.mipCount);
        return false;
    }
    chain.mipUAVs.clear();
    chain.mipUAVs.reserve(chain.mipCount);
    for (uint32_t i = 0; i < chain.mipCount; ++i) {
        const uint32_t slot = chain.uavBaseSlot + i;
        D3D12_CPU_DESCRIPTOR_HANDLE uavCpu =
            m_descriptorHeaps->GetPartitionCpuHandle(PartitionType::Texture, slot, m_heapTag);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
        uavDesc.Format = desc.format;
        uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        uavDesc.Texture2DArray.MipSlice = i;
        uavDesc.Texture2DArray.FirstArraySlice = 0;
        uavDesc.Texture2DArray.ArraySize = desc.sliceCount;
        uavDesc.Texture2DArray.PlaneSlice = 0;
        m_device->CreateUnorderedAccessView(chain.texture.Get(), nullptr, &uavDesc, uavCpu);
        chain.mipUAVs.push_back(m_descriptorHeaps->GetPartitionGpuHandle(PartitionType::Texture, slot, m_heapTag));
    }

    // 诊断（2026-12-01）：把描述符实况打出来——两条链走同一着色器与路径，
    // 唯一差别只在绑定/创建参数上。逐项对比 srvSlot/uavBase/sliceCount/UAV 句柄即可定位。
    // 注意 CreateUnorderedAccessView / CreateShaderResourceView 都返回 void，
    // 参数非法（如 ArraySize=0）会**静默**留下无效描述符，只能靠这组值核对。
    Logger::Logger::GetInstance()->Info(
        "[HzbManager][Diag] chain id={} descriptors: tex=0x{:X} srvSlot={} srvGpu=0x{:X} uavBase={} uavCount={} "
        "sliceCount={} format={} mipCount={} uav0=0x{:X} uav1=0x{:X}",
        chain.id, reinterpret_cast<uintptr_t>(chain.texture.Get()), chain.srvSlot,
        static_cast<uintptr_t>(chain.srvHandle.ptr), chain.uavBaseSlot, static_cast<uint32_t>(chain.mipUAVs.size()),
        desc.sliceCount, static_cast<uint32_t>(desc.format), chain.mipCount,
        chain.mipUAVs.empty() ? 0u : static_cast<uintptr_t>(chain.mipUAVs[0].ptr),
        chain.mipUAVs.size() < 2 ? 0u : static_cast<uintptr_t>(chain.mipUAVs[1].ptr));

    chain.valid = true;
    chain.dirty = true; // 新建链必须建一次（否则 HZB 全远值 0 → 只做视锥剔除，失去遮挡收益）
    if (chain.mipCount < 2) {
        // 退化链：尺寸过小或描述异常 → 只有 mip0，没有归约层。仍然会构建（写深度拷贝），
        // 但 Hi-Z 空域跳过不可用；这条日志用于区分"内容为空白"是未构建还是资源本身退化。
        Logger::Logger::GetInstance()->Warn("[HzbManager] chain id={} 退化：mipCount={}（{}x{}）→ 无归约层", chain.id,
                                            chain.mipCount, desc.width, desc.height);
    }

    // 创建后同步初始化内容为远值 0.0（无效默认值纹理，首帧/场景切换兜底）
    InitializeChainContent(chain);
    return true;
}

void HzbManager::ReleaseChainResources(Chain &chain) {
    chain.texture.Reset();
    if (m_descriptorHeaps) {
        if (chain.srvSlot != UINT32_MAX) {
            m_descriptorHeaps->Free(m_heapTag, PartitionType::Texture, chain.srvSlot, UINT64_MAX);
            chain.srvSlot = UINT32_MAX;
        }
        if (chain.uavBaseSlot != UINT32_MAX) {
            for (uint32_t i = 0; i < chain.mipCount; ++i) {
                m_descriptorHeaps->Free(m_heapTag, PartitionType::Texture, chain.uavBaseSlot + i, UINT64_MAX);
            }
            chain.uavBaseSlot = UINT32_MAX;
        }
    }
    chain.mipUAVs.clear();
    chain.srvHandle = {};
    chain.mipCount = 0;
    chain.valid = false;
    chain.dirty = true; // 释放后若重建，首帧仍需构建
}

// ========================================================================
// 内容初始化（安全退化值——按 reduction 取值，见 DegenerateInitValue；
// 无效默认值纹理，对齐 BlankTextureProvider 回退模式）
// ========================================================================

// `PipelineWarmup.md` §三（2026-12-06）：切换场景 / 会话时把**已写入内容**作废。
//   资源不销毁（A 类跨场景复用），只重填退化值：
//     Farthest（保守剔除）→ 0.0 = Reversed-Z 的「远」→ 不剔任何东西
//     Nearest （射线跳过）→ 1.0 = 「近」→ 射线永不跳过
void HzbManager::ResetChainContent() {
    if (!m_initialized)
        return;
    for (auto &chain : m_chains)
        InitializeChainContent(chain);
    Logger::Logger::GetInstance()->Info("[HzbManager] 内容重置为退化值（切换兜底）: chains={}", m_chains.size());
}

void HzbManager::InitializeChainContent(Chain &chain) {
    // cmdMgr 缺失（Game 端未传）时跳过——调用方保证此时不消费 HZB
    if (!m_cmdMgr || !chain.texture || chain.mipUAVs.empty() || !m_device)
        return;

    auto &gpuMgr = Resource::GpuResourceManager::GetInstance();

    const uint32_t mipCount = chain.mipCount;
    const uint32_t sliceCount = chain.desc.sliceCount;
    const uint32_t subresourceCount = mipCount * sliceCount;

    // 2026-08-13 弃用 ClearUnorderedAccessViewFloat：其 CPU handle 必须指向 CPU-only 堆
    // （shader-visible 堆的 CPU 视图是 CPU-write-only，驱动读取无效 → #646 INVALID_DESCRIPTOR_HANDLE）。
    // 改为 UpdateSubresources（COPY_DEST 上传，BlankTextureProvider::CreateWhite2D 已验证模式）。
    // 子资源索引 = mip + slice * mipCount（D3D12 约定）——每个 slice 都要填，否则新 slice 内容是未定义。
    // 安全退化值：方向必须与 reduction 配对（NDC 两值映射见 DegenerateInitValue）。
    // 2026-12-01 修正：此前无差别填 0.0（Reversed-Z 的「远」），对 Min 链安全，
    // 对 Max 链等于「最近面在无穷远」→ 射线整屏跳过 → 反射图全黑。
    const float initValue = DegenerateInitValue(chain.desc);
    Logger::Logger::GetInstance()->Info(
        "[HzbManager] chain id={} content init: {}x{} mipCount={} reduction={} initValue={}"
        "（内容恒为 NDC 原样值；nullptr 风格初值见 DegenerateInitValue）",
        chain.id, chain.desc.width, chain.desc.height, chain.mipCount,
        (chain.desc.reduction == HzbReduction::Nearest) ? "Nearest" : "Farthest", initValue);
    std::vector<D3D12_SUBRESOURCE_DATA> subDatas(subresourceCount);
    std::vector<std::vector<float>> mipData(subresourceCount);
    for (uint32_t slice = 0; slice < sliceCount; ++slice) {
        for (uint32_t i = 0; i < mipCount; ++i) {
            const uint32_t sub = i + slice * mipCount;
            const uint32_t w = std::max(1u, chain.desc.width >> i);
            const uint32_t h = std::max(1u, chain.desc.height >> i);
            mipData[sub].assign(static_cast<size_t>(w) * h, initValue); // 安全退化值（见上）
            subDatas[sub].pData = mipData[sub].data();
            subDatas[sub].RowPitch = w * sizeof(float);
            subDatas[sub].SlicePitch = w * h * sizeof(float);
        }
    }

    UINT64 uploadSize = GetRequiredIntermediateSize(chain.texture.Get(), 0, subresourceCount);
    Resource::GpuResourceHandle uploadBuf =
        gpuMgr.CreateBuffer(m_device, static_cast<uint32_t>(uploadSize), L"HzbManager_InitToFar_Up",
                            D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!uploadBuf.IsValid())
        return;

    const uint64_t completedFence = m_cmdMgr->GetCompletedFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
    auto allocH = m_cmdMgr->AcquireAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(completedFence);
    auto *alloc = m_cmdMgr->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
    auto cmdH = m_cmdMgr->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
    auto cmdList = m_cmdMgr->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

    // 入口屏障：COMMON → COPY_DEST（规则 10 对称——UpdateSubresources 要求 COPY_DEST）
    auto barrierToCopy = CD3DX12_RESOURCE_BARRIER::Transition(chain.texture.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                              D3D12_RESOURCE_STATE_COPY_DEST);
    cmdList.Get()->ResourceBarrier(1, &barrierToCopy);

    // 上传全链（所有 mip × 所有 slice 的远值）
    UpdateSubresources(cmdList.Get(), chain.texture.Get(), gpuMgr.GetResource(uploadBuf), 0, 0, subresourceCount,
                       subDatas.data());

    // 出口屏障：COPY_DEST → COMMON（规则 10 对称恢复）
    auto barrierBack = CD3DX12_RESOURCE_BARRIER::Transition(chain.texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                            D3D12_RESOURCE_STATE_COMMON);
    cmdList.Get()->ResourceBarrier(1, &barrierBack);

    cmdList.Close();
    m_cmdMgr->Submit(D3D12_COMMAND_LIST_TYPE_DIRECT, cmdList);
    m_cmdMgr->Flush(D3D12_COMMAND_LIST_TYPE_DIRECT); // 同步阻塞至 GPU 完成（对齐 BlankTextureProvider）

    const uint64_t seq = m_cmdMgr->GetNextSequence();
    m_cmdMgr->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
    gpuMgr.Release(uploadBuf, seq);
}

// ========================================================================
// 构建决策（唯一位置）、深度源解析与批量更新
// ========================================================================

bool HzbManager::NeedsBuild(const Chain &chain) const {
    // 前置条件不满足 → 不消费 dirty（留待下次重试；否则一次失败会让该链永久停在"已构建"）
    // 2026-12-01：放宽 mipCount 下限到 1——原来要求 >=2，一旦链退化成单 mip 就永远不构建，
    // 纹理停留在初值（全 0 = RenderDoc 里的"空白"），且消费方拿到的是无意义数据。
    // 单 mip 时 Hi-Z 无归约层，但 mip0（深度 1:1 拷贝）仍然有效，消费方可退化为逐像素步进。
    if (!chain.valid || !chain.texture || chain.mipUAVs.empty() || chain.mipCount < 1)
        return false;
    // cadence 是策略声明：EveryFrame 每帧建；OnDemand 由 dirty（外部功能判定）驱动
    if (chain.desc.cadence == HzbCadence::EveryFrame)
        return true;
    return chain.dirty;
}

const HzbDepthSource *HzbManager::ResolveSource(const Chain &chain, const HzbDepthSource *sources,
                                                uint32_t sourceCount) {
    if (!sources)
        return nullptr;
    const uint32_t id = chain.desc.depthSourceId;
    if (id >= sourceCount || id >= kMaxHzbDepthSources)
        return nullptr; // 越界：CreateChain 已拦；这里再兜一次，绝不猜测
    const HzbDepthSource &src = sources[id];
    if (!src.valid || src.resource == nullptr || src.srv.ptr == 0)
        return nullptr; // 资源丢失 / 未就绪 → 调用方跳过并保留 dirty
    return &src;
}

bool HzbManager::HasPendingBuild() const {
    for (size_t i = 1; i < m_chains.size(); ++i) {
        if (NeedsBuild(m_chains[i]))
            return true;
    }
    return false;
}

bool HzbManager::HasPendingBuild(const HzbDepthSource *sources, uint32_t sourceCount) const {
    for (size_t i = 1; i < m_chains.size(); ++i) {
        const Chain &chain = m_chains[i];
        if (!NeedsBuild(chain))
            continue;
        if (ResolveSource(chain, sources, sourceCount))
            return true;
    }
    return false;
}

void HzbManager::RecordChainCommands(Chain &chain, CommandList &cmd, const HzbDepthSource &source) {
    chain.dirty = false;
    // 限流诊断（2026-12-01）：HZB 内容异常时必须能确认「该链到底有没有被录制」。
    // 每条链每 120 次录制打一条，含 mipCount/空间/归约/资源指针——用于对齐 RenderDoc 里的纹理。
    static uint32_t s_buildLog[16] = {};
    const uint32_t logIdx = chain.id < 16u ? chain.id : 15u;
    if ((++s_buildLog[logIdx] % 120u) == 1u) {
        Logger::Logger::GetInstance()->Info(
            "[HzbManager][Diag] build chain id={} {}x{} mipCount={} reduction={} hzbTex=0x{:X}", chain.id,
            chain.desc.width, chain.desc.height, chain.mipCount,
            (chain.desc.reduction == HzbReduction::Nearest) ? "Nearest" : "Farthest",
            reinterpret_cast<uintptr_t>(chain.texture.Get()));
    }
    m_renderer.Execute(cmd, source.resource, source.srv, chain.texture.Get(), chain.mipUAVs, chain.mipCount,
                       chain.desc.width, chain.desc.height, chain.desc.sliceCount,
                       static_cast<uint32_t>(chain.desc.reduction));
}

void HzbManager::Build(CommandList &cmd, HzbChainId id, const HzbDepthSource &source) {
    if (!m_initialized)
        return;
    // 源不可用：不消费 dirty，等资源恢复后自动补建（依赖丢失的自处理）
    if (!source.valid || source.resource == nullptr || source.srv.ptr == 0)
        return;

    Chain *chain = FindChain(id);
    if (!chain || !NeedsBuild(*chain))
        return; // 早退在任何屏障之前——未构建帧资源保持 COMMON（规则 10 对称不破）

    RecordChainCommands(*chain, cmd, source);
}

void HzbManager::UpdateAndBuild(CommandList &cmd, const HzbDepthSource *sources, uint32_t sourceCount) {
    if (!m_initialized)
        return;

    // 聚合诊断（2026-12-01）：只给"录制成功"分支加日志是不够的——
    // 若链根本没走到录制（NeedsBuild 假 / 源解析失败 / 本函数没被调用），那种日志一条都不会出现，
    // 无法区分"没录"与"录了但写坏"。这里统计每条链的结局，每 120 帧一条。
    uint32_t iterated = 0, needBuild = 0, srcSkipped = 0, recorded = 0;
    ID3D12Resource *firstSrc = nullptr; // 用于与 Opaque 写入的 DSV 资源对照（判断是否读到了空/错深度）

    // 逐链：NeedsBuild（cadence + dirty）→ 按链声明的 depthSourceId 解析源 → 录制
    for (size_t i = 1; i < m_chains.size(); ++i) {
        Chain &chain = m_chains[i];
        ++iterated;
        if (!NeedsBuild(chain))
            continue;
        ++needBuild;

        const HzbDepthSource *src = ResolveSource(chain, sources, sourceCount);
        if (!src) {
            // 依赖资源丢失 / 未就绪：跳过并**保留 dirty**，下一帧自动重试（绝不静默消费）
            ++srcSkipped;
            static uint32_t s_sourceWarn = 0;
            if ((++s_sourceWarn % 120) == 1) {
                Logger::Logger::GetInstance()->Info(
                    "[HzbManager][Diag] chain={} 深度源不可用（sourceId={} / count={}）→ 跳过构建、保留 dirty",
                    static_cast<uint32_t>(i), chain.desc.depthSourceId, sourceCount);
            }
            continue;
        }

        ++recorded;
        if (!firstSrc)
            firstSrc = src->resource;
        RecordChainCommands(chain, cmd, *src);
    }

    static uint32_t s_updateLog = 0;
    if ((++s_updateLog % 120u) == 1u) {
        // 若 HZB 内容全为「远」（NDC 下 = 0），SSR 会判定所有 cell 无几何 → 整屏跳过 → 反射全空。
        // 这里带上深度源指针，可与 RenderDoc 中 Opaque 写入的 DSV 资源逐一对照。
        Logger::Logger::GetInstance()->Info(
            "[HzbManager][Diag] UpdateAndBuild: chains={} needBuild={} srcSkip={} recorded={} depthSrc=0x{:X}",
            iterated, needBuild, srcSkipped, recorded, reinterpret_cast<uintptr_t>(firstSrc));
    }
}

} // namespace Renderer
} // namespace DX12Engine
