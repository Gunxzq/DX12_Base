#pragma once
// ============================================================================
// TaaManager — 时域抗锯齿 resolve（2026-12-02，P1：相机重投影）
//
// 链路（见 Shaders/Taa.cs.hlsl）：
//   本帧 HDR sceneColor（已抖动） + 上一帧历史 + 本帧深度
//     → 世界坐标重建 → 上一帧投影 → 抖动补偿 → 邻域 AABB 裁剪 → 混合
//     → 写入历史 ping-pong 的当前块（Tonemap 随后采样它）
//
// 约束：
//   · 历史两块 `R16G16B16A16_FLOAT`，尺寸随 viewport（Resize 重建）
//   · jitter 通过**自己的根常量**传入，不改 PassConstants（避免多份 HLSL 同步）
//   · 资源初始 COMMON，本模块自己做 COMMON→UAV/PSR→COMMON 的对称屏障（规则 10）
// ============================================================================

#include "Common/d3dUtil.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include <vector>

namespace DX12Engine::Renderer {

class D3D12DeviceContext;
class CommandList;

class TaaManager {
public:
    static TaaManager &GetInstance();

    TaaManager(const TaaManager &) = delete;
    TaaManager &operator=(const TaaManager &) = delete;

    bool Initialize(D3D12DeviceContext *context, Resource::DescriptorHeapCollection *heaps, Resource::HeapTag heapTag);
    void Shutdown();
    bool IsInitialized() const { return m_initialized; }

    struct Params {
        float blendWeight = 0.10f;           // 当前帧权重（越小累积越强；0.05~0.25）
        float depthTol = 0.02f;              // 深度失配容差（NDC 绝对差；Reversed-Z 下 0.01~0.03 常用）
        float sharpen = 0.30f;               // 细节恢复强度（0 = 关闭；0.2~0.5 常用）
        float varianceGamma = 1.0f;          // YCoCg 方差裁剪系数（0 = 纯 min/max 框）
        float normalTol = 0.90f;             // 法线点积阈值（< 该值视为失配，丢弃历史；0.85~0.95）
        float ssrRoughnessThreshold = 0.15f; // 低于该粗糙度视为"反光像素"，需看 SSR 命中掩码
    };
    void SetParams(const Params &p) { m_params = p; }
    const Params &GetParams() const { return m_params; }

    /// 每帧 resolve。
    /// @param currentColorSRV 本帧 HDR sceneColor（t0，已抖动）
    /// @param depthSRV        本帧深度（t2，Reversed-Z）
    /// @param currentNormalSRV 本帧 G-buffer 世界法线（t3）
    /// @param invViewProjRowMajor  **未抖动**当前帧 InvViewProj（行主序 16 floats）
    /// @param prevViewProjRowMajor **未抖动**上一帧 ViewProj（行主序 16 floats）
    /// @param jitterU/V        当前帧抖动（UV 单位，已含 y 翻转）
    /// @param prevJitterU/V    上一帧抖动（UV 单位）
    void Execute(CommandList &cmdList, D3D12_GPU_DESCRIPTOR_HANDLE currentColorSRV,
                 D3D12_GPU_DESCRIPTOR_HANDLE depthSRV, D3D12_GPU_DESCRIPTOR_HANDLE currentNormalSRV,
                 D3D12_GPU_DESCRIPTOR_HANDLE materialSRV, D3D12_GPU_DESCRIPTOR_HANDLE ssrMaskSRV,
                 D3D12_GPU_DESCRIPTOR_HANDLE velocitySRV, uint32_t width, uint32_t height,
                 const float invViewProjRowMajor[16], const float prevViewProjRowMajor[16], float jitterU,
                 float jitterV, float prevJitterU, float prevJitterV, bool resetHistory);

    /// 本帧结果（Tonemap 的 t0 应改为采样它）
    D3D12_GPU_DESCRIPTOR_HANDLE GetResultSRV() const { return m_srv[m_writeIndex]; }
    ID3D12Resource *GetResultResource() const { return m_history[m_writeIndex].Get(); }

    /// 尺寸就绪时**只建不写**（预热用，`PipelineWarmup.md` §三）：建/重建历史纹理，**不写内容**。
    ///   新建后 `m_historyValid=false` → 首帧 `Execute` 走无历史分支（当前帧直出）。
    bool Prepare(uint32_t width, uint32_t height);

    /// 切换场景 / 会话时调用：**历史内容作废（不销毁资源）**，下一帧重新累积。
    ///   与 `Execute` 的 `resetHistory` 参数同源，但不需要在渲染系统里传标志。
    void InvalidateHistory() { m_historyValid = false; }

private:
    TaaManager() = default;
    ~TaaManager() = default;

    bool EnsureHistory(uint32_t width, uint32_t height);
    bool CreatePipeline();
    void ReleaseHistory();

    D3D12DeviceContext *m_context = nullptr;
    Resource::DescriptorHeapCollection *m_heaps = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;

    static constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_R32_FLOAT;           // 历史深度
    static constexpr DXGI_FORMAT kNormalFormat = DXGI_FORMAT_R16G16B16A16_FLOAT; // 历史法线

    Microsoft::WRL::ComPtr<ID3D12Resource> m_history[2];       // 颜色 ping-pong：写入 / 读取
    Microsoft::WRL::ComPtr<ID3D12Resource> m_depthHistory[2];  // 深度 ping-pong（P2）
    Microsoft::WRL::ComPtr<ID3D12Resource> m_normalHistory[2]; // 法线 ping-pong（P2）
    uint32_t m_writeIndex = 0;                                 // 本帧写入索引（另一块是上一帧结果）
    uint32_t m_width = 0;
    uint32_t m_height = 0;
    bool m_historyValid = false; // 首帧/重置后写 true

    // ── 2026-12-02 #921 修复：历史纹理**延迟释放** ──
    //   旧实现尺寸变化时立即 Reset 历史纹理，但此时已录制/已提交的命令列表仍引用它们，
    //   触发 EXECUTION ERROR #921 OBJECT_DELETED_WHILE_STILL_IN_USE（RenderDoc 附挂/窗口缩放时必现）。
    //   现在改为：描述符槽立刻回收复用，资源移入 m_retired；等"退役时刻之后的完成 fence 推进"
    //   才真正释放（见 ReleaseRetiredIfSafe）。
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> m_retired;
    uint64_t m_retiredFence = 0;
    bool m_hasRetired = false;
    void RetireCurrentHistory(); // 槽位回收 + 资源移入退役列表（不 Reset）
    void ReleaseRetiredIfSafe(); // 完成 fence 越过退役点后真正释放

    uint32_t m_srvSlot[2] = {UINT32_MAX, UINT32_MAX};
    uint32_t m_uavSlot[2] = {UINT32_MAX, UINT32_MAX};
    D3D12_GPU_DESCRIPTOR_HANDLE m_srv[2] = {{}, {}};
    D3D12_GPU_DESCRIPTOR_HANDLE m_uav[2] = {{}, {}};
    // 历史深度/法线描述符（SRV 读上一帧 + UAV 写当前帧）
    uint32_t m_depthSrvSlot[2] = {UINT32_MAX, UINT32_MAX};
    uint32_t m_depthUavSlot[2] = {UINT32_MAX, UINT32_MAX};
    uint32_t m_normalSrvSlot[2] = {UINT32_MAX, UINT32_MAX};
    uint32_t m_normalUavSlot[2] = {UINT32_MAX, UINT32_MAX};
    D3D12_GPU_DESCRIPTOR_HANDLE m_depthSrv[2] = {{}, {}};
    D3D12_GPU_DESCRIPTOR_HANDLE m_depthUav[2] = {{}, {}};
    D3D12_GPU_DESCRIPTOR_HANDLE m_normalSrv[2] = {{}, {}};
    D3D12_GPU_DESCRIPTOR_HANDLE m_normalUav[2] = {{}, {}};

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pso;

    Params m_params;
    bool m_initialized = false;
};

} // namespace DX12Engine::Renderer
