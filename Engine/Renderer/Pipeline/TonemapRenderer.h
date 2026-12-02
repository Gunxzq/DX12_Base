#pragma once
// ============================================================================
// TonemapRenderer — HDR → LDR 色调映射（2026-12-02）
//
// 引擎级 HDR 管线的最后一环：
//
// 遵循引擎渲染器原型 `IRenderer`（对齐 SkyRenderer / WaterRenderer 的契约）。
//
// 约束：
//   · 无深度（深度测试/写全关），全屏三角形，CullMode=NONE（规则 5）
//   · 采样器为根签名静态采样器（规则 6：必须完整声明着色器用到的采样器）
//   · 资源状态由调用方负责（规则 10：入口转换 → 渲染 → 出口恢复）
// ============================================================================

#include "Common/d3dUtil.h"
#include "Renderer/Pipeline/IRenderer.h"
#include "Resource/Core/DescriptorHeapCollection.h"

namespace DX12Engine::Renderer {

class CommandList;

class TonemapRenderer : public IRenderer {
public:
    TonemapRenderer() = default;
    ~TonemapRenderer() override = default;

    // ── IRenderer 契约 ──
    void SetDeviceContext(D3D12DeviceContext *context) override { m_context = context; }
    /// 描述符堆（t0 描述符表必须先绑堆，否则 #708 SET_DESCRIPTOR_TABLE_INVALID）
    void SetDescriptorHeaps(Resource::DescriptorHeapCollection *heaps) { m_descriptorHeaps = heaps; }
    void SetHeapTag(Resource::HeapTag tag) { m_heapTag = tag; }
    void Initialize() override;                              // 编译着色器 + 根签名 + PSO
    void OnResize(uint32_t width, uint32_t height) override; // 无尺寸相关资源
    void EndFrame() override {}
    void Update(float deltaTime) override {}

    bool IsInitialized() const { return m_initialized && m_pso != nullptr && m_rootSig != nullptr; }

    /// 全屏色调映射
    /// @param hdrSRV      HDR sceneColor 的 GPU 描述符（t0）
    /// @param adaptedSRV  自动曝光的 1×1 适应亮度（t1；关闭时传 hdrSRV 占位即可，不会被采样）
    /// @param bloomSRV    Bloom mip0（t2；关闭时传 hdrSRV 占位即可，不会被采样）
    /// @param ldrRTV      LDR 输出靶的 CPU 描述符（RTV）
    /// @param tonemapOperator 0 = ACES 近似（默认）；1 = Reinhard；2 = Clamp
    void Render(CommandList &cmdList, D3D12_GPU_DESCRIPTOR_HANDLE hdrSRV, D3D12_GPU_DESCRIPTOR_HANDLE adaptedSRV,
                D3D12_GPU_DESCRIPTOR_HANDLE bloomSRV, D3D12_CPU_DESCRIPTOR_HANDLE ldrRTV, uint32_t width,
                uint32_t height, uint32_t tonemapOperator = 0);

private:
    /// 真正的构建逻辑（Initialize 里调用；失败时记录日志并保持 IsInitialized()==false）
    bool CreatePipeline();

    D3D12DeviceContext *m_context = nullptr;
    Resource::DescriptorHeapCollection *m_descriptorHeaps = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pso;
    bool m_initialized = false;
};

} // namespace DX12Engine::Renderer
