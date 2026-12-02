#pragma once

// ========================================================================
// SsrManager — 屏幕空间反射管理器（AmbientOcclusionManager/HzbManager 骨架）
//
// 定案（2026-08-12）：完整 SSR PASS（大型引擎模式）——
//   半分辨率反射图（R8G8B8A8 + mip 链，粗糙度模糊用），RenderPhase::SSR 生成，
//   水/光滑表面在 Transparent 采样（按粗糙度选 mip）。
//
// 职责（对齐 AO/Hzb 管理器骨架）：
//   - 生命周期：Initialize / Shutdown（持有半分辨率反射图 + RTV/SRV）
//   - 窗口缩放：OnResize(w, h) + 尺寸比对防重复重建（规则 9；反射图 = viewport/2）
//   - 生成入口：Execute(cmd, ...) → 内部 SsrRenderer 录制全屏 quad
//   - 资源访问：GetReflectionSRV / GetReflectionResource（供水/光滑表面采样）
// ========================================================================

#include <cstdint>
#include <d3d12.h>
#include <wrl/client.h>

#include "SsrRenderer.h" // 含 Resource/Core/DescriptorHeapCollection.h（HeapTag/PartitionType 完整定义）

namespace DX12Engine::Renderer {
class CommandList;
} // namespace DX12Engine::Renderer

namespace DX12Engine {
namespace Renderer {

class SsrManager {
public:
    SsrManager() = default;
    ~SsrManager() = default;

    SsrManager(const SsrManager &) = delete;
    SsrManager &operator=(const SsrManager &) = delete;

    // ---- 生命周期 ----
    /// @param sceneColorFormat 合成目标格式（session sceneColor；HDR 开启时为 R16G16B16A16_FLOAT）
    void Initialize(ID3D12Device *device, Resource::DescriptorHeapCollection *descriptorHeaps, uint32_t renderWidth,
                    uint32_t renderHeight, Resource::HeapTag heapTag = Resource::HeapTag::Default,
                    DXGI_FORMAT sceneColorFormat = DXGI_FORMAT_R8G8B8A8_UNORM);
    void Shutdown();

    // ---- 窗口缩放（反射图 = viewport/2，尺寸比对防重复重建，规则 9） ----
    void OnResize(uint32_t width, uint32_t height);

    // ---- SSR 生成入口（RenderPhase::SSR 阶段录制全屏 quad） ----
    /// 生成入口（RenderPhase::SSR 阶段录制全屏 quad）。
    /// depthMul/depthAdd = 投影矩阵 r[2].z / r[3].z，供**消费端**把 NDC 深
    /// 线性化为视空间距离（HZB 内容与场景深度都要过同一函数才能同度量比较；
    /// 2026-12-01 定案：HZB 构建端不再线性化，传系数而非 near/far 以摆脱深度约定依赖）。
    void Execute(Renderer::CommandList &cmd, D3D12_GPU_DESCRIPTOR_HANDLE normalSRV,
                 D3D12_GPU_DESCRIPTOR_HANDLE depthSRV, D3D12_GPU_DESCRIPTOR_HANDLE materialSRV,
                 D3D12_GPU_DESCRIPTOR_HANDLE hzbSRV, D3D12_GPU_DESCRIPTOR_HANDLE sceneColorSRV,
                 const DirectX::XMFLOAT4X4 &viewProj, const DirectX::XMFLOAT4X4 &invViewProj,
                 const DirectX::XMFLOAT3 &cameraPos, float depthMul, float depthAdd);

    // ---- SSR 合成（2026-08-12 全场景光滑表面）：反射图按菲涅尔叠加到 sceneColor ----
    /// @param sceneRTV   sceneColor RTV（全分辨率输出）
    /// @param baseSRV    合成基底 SRV（sceneColor 拷贝——SSR 前场景，Editor 已拷贝到预水快照）
    /// @param normalSRV/depthSRV/materialSRV G-buffer（法线/深度/粗糙度）
    /// @param envMapSRV  环境 Cubemap SRV（未命中/出屏补偿；空句柄 = 不补偿）
    /// 内部：反射图 COMMON→PSR（输入）→ Composite → PSR→COMMON（规则 10 对称）
    void Composite(Renderer::CommandList &cmd, D3D12_CPU_DESCRIPTOR_HANDLE sceneRTV,
                   D3D12_GPU_DESCRIPTOR_HANDLE baseSRV, D3D12_GPU_DESCRIPTOR_HANDLE normalSRV,
                   D3D12_GPU_DESCRIPTOR_HANDLE depthSRV, D3D12_GPU_DESCRIPTOR_HANDLE materialSRV,
                   D3D12_GPU_DESCRIPTOR_HANDLE envMapSRV);

    // ---- 资源访问（水/光滑表面采样） ----
    ID3D12Resource *GetReflectionResource() const { return m_reflectionRT.Get(); }
    /// 随机采样相位（2026-12-02）：由渲染系统每帧喂入 FrameCount，与 TAA 的 Halton 相位同源
    void SetFrameIndex(uint32_t index) { m_frameIndex = index; }
    /// 锥抖动强度（粗糙度² × 该系数；0 = 关闭随机采样，退回确定性单射线）
    void SetConeScale(float scale) { m_coneScale = scale; }
    float GetConeScale() const { return m_coneScale; }
    /// 反射图 SRV（覆盖整条 mip 链——消费端按粗糙度 SampleLevel 选层）
    D3D12_GPU_DESCRIPTOR_HANDLE GetReflectionSRV() const { return m_srvHandle; }
    /// 反射图 mip 层级数（粗糙度选层的上界）
    uint32_t GetReflectionMipCount() const { return m_mipCount; }

    // ---- HZB 射线链（2026-11-30）：用途属于 SSR，由本层创建/持有；HZB 管理器只按 desc 建资源 ----
    /// 射线链（Max = 最近面 / R32 / 全分辨率 / EveryFrame）的数组视图 SRV；未就绪返回空句柄
    D3D12_GPU_DESCRIPTOR_HANDLE GetHzbSRV() const;
    /// 射线链资源指针（对称屏障用）
    ID3D12Resource *GetHzbResource() const;
    uint32_t GetHzbChainId() const { return m_hzbChainId; }

    uint32_t GetWidth() const { return m_renderWidth; }
    uint32_t GetHeight() const { return m_renderHeight; }
    bool IsInitialized() const { return m_initialized; }

    // ---- 单例（对齐 AmbientOcclusionManager/HzbManager） ----
    static SsrManager &GetInstance();

private:
    void BuildResources(uint32_t width, uint32_t height);
    void ReleaseResources();

    // mip 层级数：floor(log2(max(w,h))) + 1（到 1×1 为止）
    static uint32_t ComputeMipCount(uint32_t width, uint32_t height) {
        const uint32_t maxDim = width > height ? width : height;
        uint32_t mipCount = 1;
        while ((maxDim >> mipCount) > 0 && mipCount < 16)
            ++mipCount;
        return mipCount;
    }

private:
    ID3D12Device *m_device = nullptr;
    Resource::DescriptorHeapCollection *m_descriptorHeaps = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;
    bool m_initialized = false;

    // 当前分辨率（OnResize 防重复重建；反射图 = viewport/2，最小 1）
    uint32_t m_renderWidth = 0;
    uint32_t m_renderHeight = 0;

    // 半分辨率反射图（R8G8B8A8，含 mip 链——粗糙度按层采样）
    Microsoft::WRL::ComPtr<ID3D12Resource> m_reflectionRT;
    uint32_t m_mipCount = 0;         // 完整 mip 层级数（mip0 = 渲染输出）
    // 随机采样（2026-12-02）：帧相位（= FrameCount，与 TAA 同源）+ 锥抖动强度
    uint32_t m_frameIndex = 0;
    float m_coneScale = 0.5f;
    uint32_t m_rtvSlot = UINT32_MAX; // RTV 槽位（mip0 绘制输出）
    uint32_t m_srvSlot = UINT32_MAX; // SRV 槽位（覆盖整链，水/合成采样）
    D3D12_CPU_DESCRIPTOR_HANDLE m_rtvHandle = {};
    D3D12_GPU_DESCRIPTOR_HANDLE m_srvHandle = {};

    // 每级 mip 一个 UAV（mip1..N-1 由 SsrMip.cs.hlsl 逐级降采样写入；mip0 不用 UAV）
    uint32_t m_mipUAVBaseSlot = UINT32_MAX;
    std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> m_mipUAVs;

    // cbSSR UPLOAD 缓冲（2026-08-12：root constants → CBV——每帧 Execute 前写入
    // ViewProj/InvViewProj/CameraPos/尺寸，绑定 GPU 地址给 SsrRenderer）
    Microsoft::WRL::ComPtr<ID3D12Resource> m_cbUpload;
    D3D12_GPU_VIRTUAL_ADDRESS m_cbAddr = 0;

    // SSR 渲染器（内部录制全屏 quad，对齐 AO 管理器持 SsaoRenderer）
    SsrRenderer m_renderer;

    // HZB 射线链 id（HzbManager 链容器下标；0 = 无效）。本层创建/释放，HZB 管理器不知用途。
    uint32_t m_hzbChainId = 0;
};

} // namespace Renderer
} // namespace DX12Engine
