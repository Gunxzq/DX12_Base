#pragma once

// ========================================================================
// SsrRenderer — 屏幕空间反射全屏 Quad 渲染器（RenderPhase::SSR 阶段）
//
// 定案（2026-08-12）：独立 SSR PASS，参考大型引擎（UE/Frostbite）——
//   Lighting 之后、Transparent 之前，全屏 quad 一次 HZB 层级步进：
//   输入 G-buffer（法线/深度/粗糙度）+ HZB（层级加速）+ sceneColor（反射交点采样）
//   → 输出半分辨率反射图（R8G8B8A8：RGB 反射色 + A 命中掩码，SsrManager 持有）
//
// 根签名：b0 cbSSR（ViewProj/InvViewProj/CameraPos/尺寸）+ t0..t4 SRV 表
//   （法线/深度/材质/HZB/场景颜色——与 SSR.hlsl register 对齐，规则 12 Init）
// PSO：全屏 quad（SV_VertexID，无 IA），CullMode=NONE（规则 5，绕序逆时针），无深度/模板
// ========================================================================

#include <cstdint>
#include <d3d12.h>
#include <vector>
#include <wrl/client.h>

#include "Resource/Core/DescriptorHeapCollection.h" // HeapTag 完整定义（类内默认值初始化需要）

namespace DX12Engine::Renderer {
class CommandList;
} // namespace DX12Engine::Renderer

namespace DX12Engine {
namespace Renderer {

class SsrRenderer {
public:
    SsrRenderer() = default;
    ~SsrRenderer() = default;

    SsrRenderer(const SsrRenderer &) = delete;
    SsrRenderer &operator=(const SsrRenderer &) = delete;

    // ---- 生命周期 ----
    void SetDevice(ID3D12Device *device) { m_device = device; }
    void SetDescriptorHeaps(DX12Engine::Resource::DescriptorHeapCollection *heaps) { m_descriptorHeaps = heaps; }
    void SetHeapTag(DX12Engine::Resource::HeapTag tag) { m_heapTag = tag; }
    /// 合成 PSO 的目标格式（sceneColor 格式；HDR 开启时为 R16G16B16A16_FLOAT），必须在 Initialize() 之前设置
    void SetSceneColorFormat(DXGI_FORMAT format) { m_sceneColorFormat = format; }
    bool Initialize();
    void Shutdown();
    bool IsValid() const { return m_initialized; }

    // ---- SSR 执行（RenderPhase::SSR 阶段录制全屏 quad 绘制） ----
    /// @param normalSRV    G-buffer 法线 SRV（t0）
    /// @param depthSRV     G-buffer 深度 SRV（t1，NDC）
    /// @param materialSRV  G-buffer 材质 SRV（t2，G 通道粗糙度）
    /// @param hzbSRV       HZB SRV（t3，HzbManager 全链）
    /// @param sceneColorSRV Lighting 输出场景颜色 SRV（t4，反射交点采样）
    /// @param cbAddr       cbSSR CBV 的 GPU 地址（SsrManager 已在 Execute 前写入 UPLOAD 缓冲；
    ///                     含 ViewProj/InvViewProj/CameraPos/尺寸——2026-08-12 从 root constants 改 CBV）
    void Execute(Renderer::CommandList &cmd, D3D12_GPU_DESCRIPTOR_HANDLE normalSRV,
                 D3D12_GPU_DESCRIPTOR_HANDLE depthSRV, D3D12_GPU_DESCRIPTOR_HANDLE materialSRV,
                 D3D12_GPU_DESCRIPTOR_HANDLE hzbSRV, D3D12_GPU_DESCRIPTOR_HANDLE sceneColorSRV,
                 D3D12_GPU_VIRTUAL_ADDRESS cbAddr);

    /// SSR 合成（2026-08-12 全场景光滑表面）：全屏 quad 读合成基底(t13) + 反射图(t14) +
    /// G-buffer 粗糙度/法线/深度 → 菲涅尔叠加 → 写 sceneColor（全分辨率 RTV）。
    /// @param sceneRTV   sceneColor RTV（EditorViewport 提供）
    /// @param baseSRV    合成基底 SRV（sceneColor 拷贝——SSR 前场景，t13）
    /// @param reflectionSRV 反射图 SRV（t14，mip 链——按粗糙度选层）
    /// @param normalSRV/depthSRV/materialSRV G-buffer（t0/t1/t2）
    /// @param envMapSRV  环境 Cubemap SRV（t12，未命中/出屏的补偿源；空句柄时 gEnvEnabled=0 跳过采样）
    /// @param cbAddr     cbSSR CBV（gScreenSize 用）
    /// @param screenW/H  全分辨率视口尺寸
    void ExecuteComposite(Renderer::CommandList &cmd, D3D12_CPU_DESCRIPTOR_HANDLE sceneRTV,
                          D3D12_GPU_DESCRIPTOR_HANDLE baseSRV, D3D12_GPU_DESCRIPTOR_HANDLE reflectionSRV,
                          D3D12_GPU_DESCRIPTOR_HANDLE normalSRV, D3D12_GPU_DESCRIPTOR_HANDLE depthSRV,
                          D3D12_GPU_DESCRIPTOR_HANDLE materialSRV, D3D12_GPU_DESCRIPTOR_HANDLE envMapSRV,
                          D3D12_GPU_VIRTUAL_ADDRESS cbAddr, uint32_t screenW, uint32_t screenH);

    /// 反射图 mip 链生成（SsrMip.cs.hlsl：从 mip1 起逐级 2×2 盒式降采样）。
    /// 内部对称屏障 COMMON→UNORDERED_ACCESS→COMMON（规则 10）；级间 UAV 屏障。
    /// @param mipUAVs  每级 mip 的 UAV GPU 句柄（[0] 不被写入，[1..] 为本函数输出）
    void GenerateMips(Renderer::CommandList &cmd, ID3D12Resource *reflectionRes,
                      const std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> &mipUAVs, uint32_t mipCount, uint32_t baseWidth,
                      uint32_t baseHeight);

private:
    bool CreatePipeline();

    // 辅助：第 k 级 mip 尺寸（D3D floor 语义：max(1, size>>k)）
    static uint32_t MipSize(uint32_t base, uint32_t mip) {
        const uint32_t s = base >> mip;
        return s ? s : 1u;
    }

private:
    ID3D12Device *m_device = nullptr;
    DX12Engine::Resource::DescriptorHeapCollection *m_descriptorHeaps = nullptr;
    DX12Engine::Resource::HeapTag m_heapTag = DX12Engine::Resource::HeapTag::Default;
    // 合成目标（全分辨率 sceneColor）格式——跟随 HDR 开关
    DXGI_FORMAT m_sceneColorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    bool m_initialized = false;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pso;         // SSR 生成（半分辨率反射图 mip0）
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_compositePso; // SSR 合成（全分辨率 sceneColor）

    // mip 链降采样（SsrMip.cs.hlsl）——独立根签名（b0 常量 + u0/u1 两张 UAV 表）
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_mipRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_mipPso;
};

} // namespace Renderer
} // namespace DX12Engine
