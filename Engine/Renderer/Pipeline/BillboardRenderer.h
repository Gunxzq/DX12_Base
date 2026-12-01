#pragma once

#include "Common/d3dUtil.h"
#include "IRenderer.h"
#include "Renderer/RHI/Command/CommandList/CommandList.h"
#include "Renderer/RenderItemBuilder/BillboardRenderItem.h"
#include <wrl/client.h>

namespace DX12Engine::Renderer {

class D3D12DeviceContext;

class BillboardRenderer : public IRenderer {
public:
    BillboardRenderer() = default;
    ~BillboardRenderer() = default;

    // ========================================================================
    // IRenderer 接口
    // ========================================================================
    void SetDeviceContext(D3D12DeviceContext *context) override;
    void Initialize() override;
    void OnResize(uint32_t width, uint32_t height) override;
    void Update(float deltaTime) override;
    void EndFrame() override;

    // ========================================================================
    // 渲染接口
    // ========================================================================
    void BeginFrame(CommandList &cmdList, D3D12_GPU_VIRTUAL_ADDRESS passConstantsAddress,
                    D3D12_GPU_VIRTUAL_ADDRESS lightCBAddress, D3D12_GPU_DESCRIPTOR_HANDLE materialBufferSRV,
                    D3D12_GPU_DESCRIPTOR_HANDLE textureHeapStart, D3D12_GPU_DESCRIPTOR_HANDLE billboardTextureSRV);

    void DrawBillboard(CommandList &cmdList, const BillboardRenderItem &item);

    /// 间接绘制入口（与不透明实体同一条链路：CullData → CS 三阶段紧缩 → ExecuteIndirect）
    /// 命令布局复用 OpaqueIndirectCommand（56B: VBV + IBV + CONSTANT(startInst→根参数 9) + DRAW_INDEXED），
    /// 公告牌用静态 dummy VB/IB（12 顶点/索引，VS 由 SV_VertexID 展开，不读顶点数据），
    /// 因此**无需新命令格式**；InstanceCount 由 CS 阶段三回填。
    /// @param compactInstanceAddr 紧凑实例列表 GPU 地址（t12 space1，VS 按 gStartInstance + instanceID 取）
    void DrawBillboardIndirect(CommandList &cmdList, ID3D12Resource *indirectArgsResource, uint64_t argsByteOffset,
                               uint32_t cmdCount, D3D12_GPU_VIRTUAL_ADDRESS compactInstanceAddr);

    /// dummy 几何视图（命令签名里的 VBV/IBV 字段；构建器产命令时填充）
    const D3D12_VERTEX_BUFFER_VIEW &GetDummyVBView() const { return m_dummyVBView; }
    const D3D12_INDEX_BUFFER_VIEW &GetDummyIBView() const { return m_dummyIBView; }

    // ========================================================================
    // PSO 切换
    // ========================================================================
    void SetPSO(CommandList &cmdList) const;

private:
    // ========================================================================
    // 内部初始化
    // ========================================================================
    void LoadShaders();
    void CreateRootSignature();
    void CreatePSO();
    /// 间接绘制所需资源：命令签名（56B/命令）+ dummy VB/IB（12 顶点/索引，内容无关）
    void CreateIndirectResources();

    // ========================================================================
    // 成员变量
    // ========================================================================
    D3D12DeviceContext *m_context = nullptr;

    // 根签名
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSignature;

    // PSO
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pso;

    // 着色器字节码
    Microsoft::WRL::ComPtr<ID3DBlob> m_vs; // 顶点着色器（含几何展开）
    Microsoft::WRL::ComPtr<ID3DBlob> m_ps; // 像素着色器

    Microsoft::WRL::ComPtr<ID3D12CommandSignature> m_indirectCmdSignature; // 56B/命令，CONSTANT→根参数 9
    Microsoft::WRL::ComPtr<ID3D12Resource> m_dummyVB;                      // 12 顶点（内容无关）
    Microsoft::WRL::ComPtr<ID3D12Resource> m_dummyIB;                      // 12 索引（0..11）
    D3D12_VERTEX_BUFFER_VIEW m_dummyVBView = {};
    D3D12_INDEX_BUFFER_VIEW m_dummyIBView = {};
};

} // namespace DX12Engine::Renderer