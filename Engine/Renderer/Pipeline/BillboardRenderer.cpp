// BillboardRenderer.cpp
#include "BillboardRenderer.h"
#include "Common/d3dUtil.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/RHI/DepthConvention.h"
#include "Renderer/RenderItemBuilder/OpaqueRenderItemBuilder.h"
#include "Renderer/Utils/ShaderUtils.h"

using namespace DirectX;
using namespace DX12Engine::Resource;

namespace DX12Engine::Renderer {

// ============================================================================
// 生命周期管理
// ============================================================================

void BillboardRenderer::SetDeviceContext(D3D12DeviceContext *context) { m_context = context; }

void BillboardRenderer::Initialize() {
    if (!m_context) {
        throw std::runtime_error("BillboardRenderer: Device context not set before Initialize");
    }

    LoadShaders();
    CreateRootSignature();
    CreatePSO();
    CreateIndirectResources();

    OutputDebugStringW(L"[INFO] BillboardRenderer initialized successfully\n");
}

void BillboardRenderer::OnResize(uint32_t width, uint32_t height) {
    (void)width;
    (void)height;
}

void BillboardRenderer::Update(float deltaTime) { (void)deltaTime; }

void BillboardRenderer::EndFrame() {
    // 无每帧清理需求
}

// ============================================================================
// 渲染接口
// ============================================================================

/**
 * @brief 开始渲染帧
 * @param cmdList 命令列表
 * @param passConstantsAddress 传递常量缓冲区地址
 * @param lightCBAddress 光线缓冲区地址
 * @param materialBufferSRV 材料缓冲区SRV
 * @param billboardTextureSRV 公告牌 Texture2DArray SRV
 * @date 2026-06-05
 */
void BillboardRenderer::BeginFrame(CommandList &cmdList, D3D12_GPU_VIRTUAL_ADDRESS passConstantsAddress,
                                   D3D12_GPU_VIRTUAL_ADDRESS lightCBAddress,
                                   D3D12_GPU_DESCRIPTOR_HANDLE materialBufferSRV,
                                   D3D12_GPU_DESCRIPTOR_HANDLE textureHeapStart,
                                   D3D12_GPU_DESCRIPTOR_HANDLE billboardTextureSRV) {
    if (!m_pso || !m_rootSignature) {
        ErrorReporter::Report("BillboardRenderer::BeginFrame: PSO or RootSignature not initialized");
        return;
    }

    cmdList.Get()->SetGraphicsRootSignature(m_rootSignature.Get());
    cmdList.Get()->SetGraphicsRootConstantBufferView(1, passConstantsAddress);
    cmdList.Get()->SetGraphicsRootConstantBufferView(2, lightCBAddress);

    if (materialBufferSRV.ptr != 0) {
        cmdList.Get()->SetGraphicsRootDescriptorTable(3, materialBufferSRV);
    }

    if (textureHeapStart.ptr != 0) {
        cmdList.Get()->SetGraphicsRootDescriptorTable(4, textureHeapStart);
    }

    if (billboardTextureSRV.ptr != 0) {
        cmdList.Get()->SetGraphicsRootDescriptorTable(5, billboardTextureSRV);
    }
}

void BillboardRenderer::DrawBillboard(CommandList &cmdList, const BillboardRenderItem &item) {
    if (!item.IsValid())
        return;

    cmdList.Get()->SetPipelineState(m_pso.Get());

    // slot 8: 实例数据（直接 SRV，与 OpaqueRenderer instanced 路径一致）
    cmdList.Get()->SetGraphicsRootShaderResourceView(8, item.instanceBufferAddress);

    // PSO 使用三角形拓扑（VS 展开每实例 12 顶点 = 2 平面 × 6 顶点）
    cmdList.Get()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // 每实例 12 个顶点：plane0 = 主平面，plane1 = XCross 第二平面（其它模式退化为零面积）
    cmdList.Get()->DrawInstanced(12, item.instanceCount, 0, 0);
}

// ============================================================================
// PSO 切换
// ============================================================================

void BillboardRenderer::SetPSO(CommandList &cmdList) const {
    if (m_pso) {
        cmdList.Get()->SetPipelineState(m_pso.Get());
    }
}

// ============================================================================
// 内部初始化
// ============================================================================

void BillboardRenderer::LoadShaders() {
    UINT compileFlags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
    compileFlags |= D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES;
    Microsoft::WRL::ComPtr<ID3DBlob> errors = nullptr;
    HRESULT hr;

    // 顶点着色器
    hr = CompileShaderFromFile(L"Shaders/Billboard.hlsl", "VS", "vs_5_1", compileFlags, m_vs, &errors);
    if (FAILED(hr)) {
        if (errors) {
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        }
        throw std::runtime_error("BillboardRenderer: Failed to compile VS");
    }

    // 像素着色器
    hr = CompileShaderFromFile(L"Shaders/Billboard.hlsl", "PS", "ps_5_1", compileFlags, m_ps, &errors);
    if (FAILED(hr)) {
        if (errors) {
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        }
        throw std::runtime_error("BillboardRenderer: Failed to compile PS");
    }

    OutputDebugStringW(L"[INFO] Billboard shaders compiled successfully\n");
}

void BillboardRenderer::CreateRootSignature() {
    auto device = m_context->GetDevice();

    // ========================================================================
    // 根参数布局（与 OpaqueRenderer 保持一致，便于统一管理）:
    //   slot 0: b0 cbPerObject      (CBV) - Billboard 不使用但仍占位对齐
    //   slot 1: b1 cbPass           (CBV)
    //   slot 2: b2 cbLights         (CBV)
    //   slot 3: t0,space1           StructuredBuffer<MaterialData> (SRV)
    //   slot 4: t0,space2           Texture2D gTextureMaps[]（无界纹理堆）
    //   slot 5: t20                 Texture2DArray SRV（公告牌专用）
    //   slot 6-8: 未使用（占位对齐）
    //   slot 9: t12,space1          StructuredBuffer<BillboardInstanceData> (SRV)
    // ========================================================================

    CD3DX12_ROOT_PARAMETER slotRootParameter[10];

    CD3DX12_DESCRIPTOR_RANGE materialBufferRange;
    materialBufferRange.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 1, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND);

    CD3DX12_DESCRIPTOR_RANGE textureHeapRange;
    textureHeapRange.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 2, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND);

    CD3DX12_DESCRIPTOR_RANGE billboardTexRange;
    billboardTexRange.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 20, 0,
                           D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND); // 单个 Texture2DArray SRV at t20

    // slot 0: 占位 cbPerObject (Billboard VS 中未使用，但 cbPerObject 在 cbuffer 中仍有定义)
    slotRootParameter[0].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_ALL);
    slotRootParameter[1].InitAsConstantBufferView(1, 0, D3D12_SHADER_VISIBILITY_ALL);
    slotRootParameter[2].InitAsConstantBufferView(2, 0, D3D12_SHADER_VISIBILITY_ALL);
    slotRootParameter[3].InitAsDescriptorTable(1, &materialBufferRange, D3D12_SHADER_VISIBILITY_PIXEL);
    slotRootParameter[4].InitAsDescriptorTable(1, &textureHeapRange,
                                               D3D12_SHADER_VISIBILITY_PIXEL); // t0,space2 gTextureMaps[]
    slotRootParameter[5].InitAsDescriptorTable(1, &billboardTexRange, D3D12_SHADER_VISIBILITY_PIXEL);
    // slot 6, 7, 8: 占位对齐（绑定到 shader 中不存在的寄存器，避免冲突）
    slotRootParameter[6].InitAsConstantBufferView(5, 0, D3D12_SHADER_VISIBILITY_ALL);
    slotRootParameter[7].InitAsConstantBufferView(6, 0, D3D12_SHADER_VISIBILITY_ALL);
    // slot 8: t12,space1 — 紧凑实例列表（VS 取实例 / PS 取 MaterialIndex；间接绘制时绑紧凑列表地址）
    slotRootParameter[8].InitAsShaderResourceView(12, 1, D3D12_SHADER_VISIBILITY_ALL);
    // slot 9: 32bit 根常量 → b4 gStartInstance（由命令签名的 INDIRECT_CONSTANT 写入，2026-12-01 间接绘制）
    slotRootParameter[9].InitAsConstants(1, 4, D3D12_SHADER_VISIBILITY_ALL);

    // 静态采样器（只需要线性采样器）
    CD3DX12_STATIC_SAMPLER_DESC staticSamplers[1];
    staticSamplers[0].Init(2, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                           D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP);

    CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(10, slotRootParameter, 1, staticSamplers, D3D12_ROOT_SIGNATURE_FLAG_NONE);

    Microsoft::WRL::ComPtr<ID3DBlob> serializedRootSig = nullptr;
    Microsoft::WRL::ComPtr<ID3DBlob> errorBlob = nullptr;
    HRESULT hr =
        D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serializedRootSig, &errorBlob);

    if (errorBlob != nullptr) {
        OutputDebugStringA(reinterpret_cast<const char *>(errorBlob->GetBufferPointer()));
    }
    ThrowIfFailed(hr);

    ThrowIfFailed(device->CreateRootSignature(0, serializedRootSig->GetBufferPointer(),
                                              serializedRootSig->GetBufferSize(), IID_PPV_ARGS(&m_rootSignature)));
}

void BillboardRenderer::CreatePSO() {
    auto device = m_context->GetDevice();

    // 深度模板状态（Reversed-Z 约定，见 Renderer/RHI/DepthConvention.h）：
    D3D12_DEPTH_STENCIL_DESC depthStencilDesc = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
    depthStencilDesc.DepthFunc = DX12Engine::Renderer::Depth::kDepthFunc;
    depthStencilDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;

    // 光栅化状态：双面渲染（公告牌背面也可能可见）
    D3D12_RASTERIZER_DESC rasterizerDesc = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    rasterizerDesc.CullMode = D3D12_CULL_MODE_NONE;
    rasterizerDesc.DepthClipEnable = TRUE;

    // 混合状态：不透明（通过 clip() 做 Alpha 裁剪，无需混合）
    D3D12_BLEND_DESC blendDesc = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    blendDesc.RenderTarget[0].BlendEnable = FALSE;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = {nullptr, 0}; // 无顶点输入——所有数据从 StructuredBuffer 读取
    psoDesc.pRootSignature = m_rootSignature.Get();
    psoDesc.VS = {reinterpret_cast<BYTE *>(m_vs->GetBufferPointer()), m_vs->GetBufferSize()};
    // GS 阶段留空：几何展开在 VS（每实例 12 顶点）
    psoDesc.PS = {reinterpret_cast<BYTE *>(m_ps->GetBufferPointer()), m_ps->GetBufferSize()};
    psoDesc.RasterizerState = rasterizerDesc;
    psoDesc.BlendState = blendDesc;
    psoDesc.DepthStencilState = depthStencilDesc;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; // VS 展开：每实例 2 个三角形
    psoDesc.NumRenderTargets = 1;
    psoDesc.RTVFormats[0] = m_context->GetSceneColorFormat();
    psoDesc.DSVFormat = m_context->GetDepthStencilFormat();
    psoDesc.SampleDesc.Count = m_context->Is4xMsaaEnabled() ? 4 : 1;
    psoDesc.SampleDesc.Quality = m_context->Is4xMsaaEnabled() ? (m_context->Get4xMsaaQuality() - 1) : 0;

    ThrowIfFailed(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_pso)));

    OutputDebugStringW(L"[INFO] Billboard PSO created successfully\n");
}

// ============================================================================
// 间接绘制资源（2026-12-01：与不透明实体同链路）
//   命令签名与 OpaqueIndirectCommand 同布局（56B：VBV + IBV + CONSTANT + DRAW_INDEXED），
//   唯一差异是 CONSTANT 的目标根参数 = 公告牌根签名的 slot 9（→ b4 gStartInstance）。
//   公告牌 VS 由 SV_VertexID 展开四边形、不读顶点数据，因此用静态 dummy VB/IB 满足命令里的
//   VBV/IBV 字段要求，避免引入一套"非索引 DRAW"命令格式与对应的 CS 阶段三分支。
// ============================================================================
void BillboardRenderer::CreateIndirectResources() {
    auto device = m_context->GetDevice();

    static_assert(sizeof(OpaqueIndirectCommand) == 56,
                  "公告牌命令签名按 OpaqueIndirectCommand 布局（56B）；若该结构变化需同步这里与 CS 阶段三");

    {
        static D3D12_INDIRECT_ARGUMENT_DESC s_argDescs[4] = {};
        s_argDescs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
        s_argDescs[0].VertexBuffer.Slot = 0;
        s_argDescs[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW;
        s_argDescs[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        s_argDescs[2].Constant.RootParameterIndex = 9; // gStartInstance（公告牌根签名 slot 9 → b4）
        s_argDescs[2].Constant.Num32BitValuesToSet = 1;
        s_argDescs[3].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED; // Draw 必须最后

        D3D12_COMMAND_SIGNATURE_DESC desc{};
        desc.ByteStride = sizeof(OpaqueIndirectCommand);
        desc.NumArgumentDescs = 4;
        desc.pArgumentDescs = s_argDescs;
        desc.NodeMask = 0;
        ThrowIfFailed(
            device->CreateCommandSignature(&desc, m_rootSignature.Get(), IID_PPV_ARGS(&m_indirectCmdSignature)));
    }

    // dummy VB/IB：12 顶点 / 12 索引（内容无关，VS 只吃 SV_VertexID）
    constexpr uint32_t kBillboardVertices = 12;
    {
        CD3DX12_HEAP_PROPERTIES uploadHeap(D3D12_HEAP_TYPE_UPLOAD);

        const uint32_t vbBytes = kBillboardVertices * 12; // float3 × 12
        CD3DX12_RESOURCE_DESC vbDesc = CD3DX12_RESOURCE_DESC::Buffer(vbBytes);
        ThrowIfFailed(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &vbDesc,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&m_dummyVB)));
        void *vbMapped = nullptr;
        ThrowIfFailed(m_dummyVB->Map(0, nullptr, &vbMapped));
        memset(vbMapped, 0, vbBytes);
        m_dummyVB->Unmap(0, nullptr);
        m_dummyVBView = {m_dummyVB->GetGPUVirtualAddress(), vbBytes, 12};

        const uint32_t ibBytes = kBillboardVertices * sizeof(uint16_t);
        CD3DX12_RESOURCE_DESC ibDesc = CD3DX12_RESOURCE_DESC::Buffer(ibBytes);
        ThrowIfFailed(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &ibDesc,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&m_dummyIB)));
        uint16_t *ibMapped = nullptr;
        ThrowIfFailed(m_dummyIB->Map(0, nullptr, reinterpret_cast<void **>(&ibMapped)));
        for (uint32_t i = 0; i < kBillboardVertices; ++i)
            ibMapped[i] = static_cast<uint16_t>(i);
        m_dummyIB->Unmap(0, nullptr);
        m_dummyIBView = {m_dummyIB->GetGPUVirtualAddress(), ibBytes, DXGI_FORMAT_R16_UINT};
    }
}

// ============================================================================
// 间接绘制（与不透明实体同链路：CS 三阶段紧缩后的命令 + 紧凑实例列表）
// ============================================================================
void BillboardRenderer::DrawBillboardIndirect(CommandList &cmdList, ID3D12Resource *indirectArgsResource,
                                              uint64_t argsByteOffset, uint32_t cmdCount,
                                              D3D12_GPU_VIRTUAL_ADDRESS compactInstanceAddr) {
    if (!m_pso || !m_rootSignature || !m_indirectCmdSignature || !indirectArgsResource || cmdCount == 0)
        return;
    // t12 是 Root SRV（裸 GPU 地址，无描述符边界）：绑 0 会让 GPU 从地址 0 读实例 → 页错误
    if (compactInstanceAddr == 0)
        return;

    ID3D12GraphicsCommandList *native = cmdList.Get();
    if (!native)
        return;

    native->SetGraphicsRootSignature(m_rootSignature.Get());
    native->SetPipelineState(m_pso.Get());

    native->SetGraphicsRootShaderResourceView(8, compactInstanceAddr);   // t12 space1 紧凑实例列表
    native->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); // VS 展开 12 顶点/实例

    // dummy VB/IB 已由命令内的 VBV/IBV 字段提供，此处不额外 IASet*（避免与命令内绑定冲突）
    cmdList.ExecuteIndirect(m_indirectCmdSignature.Get(), cmdCount, indirectArgsResource, argsByteOffset, nullptr, 0);
}

} // namespace DX12Engine::Renderer