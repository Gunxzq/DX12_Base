#pragma once

#include <algorithm>
#include <cstdint>
#include <d3d12.h>
#include <vector>
#include <wrl/client.h>

#include "HzbRenderer.h"

namespace DX12Engine::Renderer {
class CommandList;
class CommandManager;
} // namespace DX12Engine::Renderer

namespace DX12Engine {
namespace Renderer {

// ========================================================================
// HZB 链模型（2026-11-30 定案，见 Docs/architecture/rendering/HzbChainModel.md）
//
// 原则：管理器**语义无关**——只知道"一条 HZB 链的形状"，不知道谁消费。
//   * 不引入 HzbType{Culling, SSR, Shadow} 之类的枚举（那会把用途焊进 HZB 语义）；
//   * 用途封装留在上层（剔除层/射线步进层各自 CreateChain + 保存 id）；
//   * 频率、精度、分辨率、归约方向都只是链的属性。
//
// 归约方向与 Reversed-Z 的对应（锁定，勿混用；**内容恒为 NDC 原样值**）：
//   Min = 该 cell 最远面 → 保守遮挡剔除（"物体整体在遮挡物之后"）
//   Max = 该 cell 最近面 → 射线步进空域跳过（SSR/SSGI/接触阴影）
// 2026-12-01 定案：**构建端不做深度线性化**（链内容一律是深度图原样 NDC 值）。
// 理由：NDC 在远处精度不足的警告针对的是"拿 NDC 直接做距离比较"，不是"用 NDC 存储"；
// 构建期只做极值降采样无需任何变换，线性化留到消费端在比较的那一刻自行处理。
// ========================================================================

/// 链存储的**语义**（存"最近面"还是"最远面"）——NDC（Reversed-Z，数值大=近）下即：
///     Farthest = min（保守遮挡剔除要它）
///     Nearest  = max（SSR/SSGI 等射线步进空域跳过要它）
/// 枚举值直传着色器 gReduction（见 HzbBuild.cs.hlsl），不再经任何中间推导。
/// 消费者归属：保守遮挡剔除要 **Farthest**；SSR/SSGI 等射线步进要 **Nearest**。
enum class HzbReduction : uint32_t { Farthest = 0, Nearest = 1 };

/// 重建频率【策略声明】：参与 `NeedsBuild` 判定（EveryFrame = 每帧建 / OnDemand = 脏驱动），
/// 但**外部不做构建决策**——决策点唯一在管理器 `NeedsBuild`（见 HzbChainModel.md §4.2）。
enum class HzbCadence : uint32_t { EveryFrame = 0, OnDemand = 1 };

/// 深度源描述（2026-11-30 多视口修正）：每帧由上层（知道视口/池的一层）解析后填表，
/// HZB 管理器只按链声明的 depthSourceId 取用——它不依赖 DepthStencilPool / 具体视口。
/// 资源丢失 / 未就绪 → valid = false：该链本帧跳过、保留 dirty，恢复后自动补建。
struct HzbDepthSource {
    ID3D12Resource *resource = nullptr;   // 屏障用
    D3D12_GPU_DESCRIPTOR_HANDLE srv = {}; // 采样源（HzbBuild 的 t0）
    bool valid = false;                   // 本帧该源是否可用
};

inline constexpr uint32_t kMaxHzbDepthSources = 8;
inline constexpr uint32_t kDefaultHzbDepthSource = 0;

/// HZB 链描述——只描述形状，不含用途
struct HzbChainDesc {
    HzbReduction reduction = HzbReduction::Farthest;
    DXGI_FORMAT format = DXGI_FORMAT_R32_FLOAT; // 仅支持 R32_FLOAT / R16_FLOAT
    uint32_t width = 0;                         // 源分辨率（mip 数由管理器推导）
    uint32_t height = 0;
    uint32_t sliceCount = 1; // 数组层数 = 视口数（当前 1；Slice 索引语义由上层约定）
    HzbCadence cadence = HzbCadence::EveryFrame; // 策略声明：EveryFrame 每帧建 / OnDemand 脏驱动
    uint32_t depthSourceId = kDefaultHzbDepthSource; // 创建时声明：本链吃哪个深度源（多视口区分）
};

using HzbChainId = uint32_t;
inline constexpr HzbChainId kInvalidHzbChainId = 0;

class HzbManager {
public:
    HzbManager() = default;
    ~HzbManager() = default;

    HzbManager(const HzbManager &) = delete;
    HzbManager &operator=(const HzbManager &) = delete;

    void Initialize(ID3D12Device *device, Resource::DescriptorHeapCollection *descriptorHeaps, uint32_t renderWidth,
                    uint32_t renderHeight, Resource::HeapTag heapTag = Resource::HeapTag::Default,
                    CommandManager *cmdMgr = nullptr);
    void Shutdown();

    // ---- 窗口缩放（尺寸比对防重复重建，规则 9；所有链按新尺寸重建） ----
    void OnResize(uint32_t width, uint32_t height);

    // ================= 链 API（语义无关） =================
    /// 创建一条链（内部以 Texture2DArray 分配，ArraySize = desc.sliceCount，当前为 1）。
    /// 失败返回 kInvalidHzbChainId。
    HzbChainId CreateChain(const HzbChainDesc &desc);
    /// 释放链资源（槽位保留，id 不回收——避免 id 复用导致的悬垂引用）
    void ReleaseChain(HzbChainId id);
    bool IsChainValid(HzbChainId id) const;
    /// 链的数组视图 SRV（shader 侧统一声明 Texture2DArray<float> + slice 索引）
    D3D12_GPU_DESCRIPTOR_HANDLE GetChainSRV(HzbChainId id) const;
    ID3D12Resource *GetChainResource(HzbChainId id) const;
    uint32_t GetChainMipCount(HzbChainId id) const;
    /// 标记该链"深度可能变化"（功能判定由调用方负责；管理器不关心原因）。
    /// 只对 cadence=OnDemand 的链有意义（EveryFrame 链每帧都建，无需置脏）。
    void MarkDirty(HzbChainId id);

    /// 批量更新（每帧调用一次，与 LightManager::UpdateAndUpload 同构）：
    /// 遍历所有链，按 NeedsBuild（cadence + dirty）判定，并用**链自己声明的 depthSourceId** 取源录制。
    /// 源越界或 valid=false → 跳过该链、保留 dirty、节流告警（资源恢复后自动补建，绝不消费 dirty）。
    void UpdateAndBuild(CommandList &cmd, const HzbDepthSource *sources, uint32_t sourceCount);

    /// 精确预检：只有"需要构建且源可用"的链才算待建（外部据此决定要不要取命令列表）
    bool HasPendingBuild(const HzbDepthSource *sources, uint32_t sourceCount) const;
    /// 粗略预检：不看源，只判 cadence / dirty
    bool HasPendingBuild() const;

    /// 单链原语（UpdateAndBuild 内部复用；外部特殊场景可直接用）——判定同样是 NeedsBuild
    void Build(CommandList &cmd, HzbChainId id, const HzbDepthSource &source);
    /// 便捷重载：(resource, srv) 视为该链声明的深度源
    void Build(CommandList &cmd, HzbChainId id, ID3D12Resource *depthRes,
               D3D12_GPU_DESCRIPTOR_HANDLE depthSRV) {
        HzbDepthSource s;
        s.resource = depthRes;
        s.srv = depthSRV;
        s.valid = (depthRes != nullptr && depthSRV.ptr != 0);
        Build(cmd, id, s);
    }
    /// @deprecated 用 Build；保留仅为旧调用点过渡
    void Execute(CommandList &cmd, HzbChainId id, ID3D12Resource *depthRes,
                 D3D12_GPU_DESCRIPTOR_HANDLE depthSRV) {
        Build(cmd, id, depthRes, depthSRV);
    }

    // ================= 单链兼容入口（当前仅一条默认链） =================
    // 说明：第二链接入（射线链）后，调用方应改用上面的链 API 并显式持 id；
    // 这几个入口届时删除。当前它们全部指向默认链（Initialize 时按 Min/R32/全分辨率/1 slice 创建）。
    D3D12_GPU_DESCRIPTOR_HANDLE GetHzbSRV() const { return GetChainSRV(m_defaultChain); }
    D3D12_GPU_DESCRIPTOR_HANDLE GetHzbArraySRV() const { return GetChainSRV(m_defaultChain); }
    ID3D12Resource *GetHzbResource() const { return GetChainResource(m_defaultChain); }
    uint32_t GetMipCount() const { return GetChainMipCount(m_defaultChain); }
    uint32_t GetWidth() const { return m_renderWidth; }
    uint32_t GetHeight() const { return m_renderHeight; }
    bool IsInitialized() const { return m_initialized; }
    HzbChainId GetDefaultChainId() const { return m_defaultChain; }
    void MarkDirty() { MarkDirty(m_defaultChain); }

    /// 把所有链的**已写入内容**重置为「安全退化值」（`PipelineWarmup.md` §三，2026-12-06）。
    ///   用途：切换场景 / 会话时调用 —— A 类资源跨场景复用**不销毁**，但内容必须作废，
    ///   否则新场景第一帧会读到上一场景的遮挡值（Farthest 链 → 误剔除；Nearest 链 → 射线整屏跳过）。
    ///   实现即对每条链调用 `InitializeChainContent`（按 reduction 取配对值，见 DegenerateInitValue）。
    void ResetChainContent();
    void Build(CommandList &cmd, const HzbDepthSource &source) { Build(cmd, m_defaultChain, source); }
    void Build(CommandList &cmd, ID3D12Resource *depthRes, D3D12_GPU_DESCRIPTOR_HANDLE depthSRV) {
        Build(cmd, m_defaultChain, depthRes, depthSRV);
    }
    /// 单源便捷重载（过渡用；多视口请直接用源表版本）
    void UpdateAndBuild(CommandList &cmd, ID3D12Resource *depthRes, D3D12_GPU_DESCRIPTOR_HANDLE depthSRV) {
        HzbDepthSource s;
        s.resource = depthRes;
        s.srv = depthSRV;
        s.valid = (depthRes != nullptr && depthSRV.ptr != 0);
        UpdateAndBuild(cmd, &s, 1);
    }
    void Execute(CommandList &cmd, ID3D12Resource *depthRes, D3D12_GPU_DESCRIPTOR_HANDLE depthSRV) {
        Build(cmd, depthRes, depthSRV);
    }

    // ---- 单例（对齐 AmbientOcclusionManager::GetInstance） ----
    static HzbManager &GetInstance();

private:
    struct Chain {
        HzbChainDesc desc;
        uint32_t id = 0; // 链容器下标（资源命名/诊断用；0 = 保留槽）
        Microsoft::WRL::ComPtr<ID3D12Resource> texture;
        uint32_t mipCount = 0;
        uint32_t srvSlot = UINT32_MAX;
        D3D12_GPU_DESCRIPTOR_HANDLE srvHandle = {};
        uint32_t uavBaseSlot = UINT32_MAX;
        // 每 mip 一个【数组】UAV（覆盖全部 slice；shader 用 dispatchThreadID.z 选 slice）
        std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> mipUAVs;
        bool valid = false;
        bool dirty = true; // 深度可能变化（外部 MarkDirty 置位；构建后清零）
    };

    Chain *FindChain(HzbChainId id);
    const Chain *FindChain(HzbChainId id) const;

    /// 构建决策的**唯一位置**：cadence=EveryFrame 恒真；OnDemand 看 dirty。
    /// （mipCount < 2 等前置条件不满足时返回 false，且不消费 dirty，留待下次重试）
    bool NeedsBuild(const Chain &chain) const;
    /// 按链声明的 depthSourceId 解析深度源；越界或无效 → 返回 nullptr（调用方跳过并保留 dirty）
    static const HzbDepthSource *ResolveSource(const Chain &chain, const HzbDepthSource *sources,
                                               uint32_t sourceCount);
    /// 录制单链构建命令（不含判定；前置条件由调用方保证）
    void RecordChainCommands(Chain &chain, CommandList &cmd, const HzbDepthSource &source);

    bool BuildChain(Chain &chain);
    void ReleaseChainResources(Chain &chain);
    /// 创建/重建后同步初始化链内容为「安全退化值」（首帧/场景切换兜底，对齐 BlankTextureProvider 模式）。
    /// 取值按 reduction 配对，见 DegenerateInitValue。
    void InitializeChainContent(Chain &chain);

    /// 未构建 / 无数据时的安全退化值——**必须与 reduction 语义配对**（内容恒为 NDC）：
    ///   Farthest（保守剔除）→ 0.0  Reversed-Z 的「远」 → 不剔任何东西
    ///   Nearest （射线跳过）→ 1.0  Reversed-Z 的「近」 → 射线永不跳过（不会全黑）
    /// 反面教材：Nearest 链若沿用 0.0，等价于「最近面在无穷远」→ 射线整屏跳过 → 反射全黑。
    static float DegenerateInitValue(const HzbChainDesc &desc) {
        return (desc.reduction == HzbReduction::Nearest) ? 1.0f : 0.0f;
    }

    // mip 层级数：floor(log2(max(w,h))) + 1（到 1×1 为止，1280×720 = 11 级）
    static uint32_t ComputeMipCount(uint32_t width, uint32_t height) {
        const uint32_t maxDim = std::max(width, height);
        uint32_t mipCount = 1;
        while ((maxDim >> mipCount) > 0 && mipCount < 16)
            ++mipCount;
        return mipCount;
    }

private:
    ID3D12Device *m_device = nullptr;
    Resource::DescriptorHeapCollection *m_descriptorHeaps = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;
    Renderer::CommandManager *m_cmdMgr = nullptr; // 创建后同步初始化（远值 0.0 无效默认值纹理）
    bool m_initialized = false;

    // 当前视口分辨率（OnResize 防重复重建；所有链按此尺寸重建）
    uint32_t m_renderWidth = 0;
    uint32_t m_renderHeight = 0;

    // 链表：索引 0 保留（id 从 1 开始，0 = 无效）
    std::vector<Chain> m_chains;
    HzbChainId m_defaultChain = kInvalidHzbChainId; // Initialize 创建的默认链（Min/R32/全分辨率/1 slice）

    // HZB 构建器（内部录制 CS 降采样命令，对齐 AO 管理器持 SsaoRenderer）
    HzbRenderer m_renderer;
};

} // namespace Renderer
} // namespace DX12Engine
