#include "ShadowRenderer.h"
#include "Common/d3dUtil.h"
#include "Logger/Logger.h" // Logger::Logger::GetInstance（[ShadowEIOffset][Diag] 日志，2026-08-14）
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/RenderItemBuilder/RenderItemCommon.h"
#include "Renderer/Utils/ShaderUtils.h"
#include "Resource/Geometry/TriangleMesh.h"
#include "Resource/GpuResourceManager.h"
#include "Resource/Manager/GeometryResourceManager.h"

using namespace DirectX;
using namespace DX12Engine::Resource;

namespace DX12Engine::Renderer {

// ============================================================================
// OffscreenRenderer 生命周期管理
// ============================================================================

void ShadowRenderer::SetDeviceContext(D3D12DeviceContext *context) { m_context = context; }

void ShadowRenderer::Initialize() {
    if (!m_context) {
        throw std::runtime_error("ShadowRenderer: Device context not set before Initialize");
    }

    LoadShaders();
    CreateRootSignature();
    CreatePSO();

    LoadPointInstancedShaders();
    CreatePointInstancedPSO();

    LoadPointGSShaders();
    CreatePointGSPSO();

    LoadSpotShaders();
    CreateSpotPSO();

    // 间接绘制命令签名（2026-08-13：D3D12_DRAW_INDEXED_ARGUMENTS，ExecuteIndirect 消费 shadowIndirectArgs 桶段）
    CreateIndirectCommandSignature();
    // 间接路径 PSO（2026-08-13：DirShadowVS_Indirect——gShadowAppend 间接索引，ExecuteIndirect 逐桶消费）
    CreateIndirectPSO();

    OutputDebugStringW(L"[INFO] ShadowRenderer initialized (directional + point + spot)\n");
}

void ShadowRenderer::Shutdown() {
    m_pso.Reset();
    m_rootSignature.Reset();
    m_vsBlob.Reset();
    m_psBlob.Reset();

    m_pointInstancedPSO.Reset();
    m_pointInstancedVSBlob.Reset();

    m_pointGSPSO.Reset();
    m_pointGSVSBlob.Reset();
    m_pointGSGSBlob.Reset();
    m_pointGSPSBlob.Reset();

    m_spotPSO.Reset();
    m_spotVSBlob.Reset();

    m_inPass = false;
    m_context = nullptr;
    m_geometryManager = nullptr;
}

void ShadowRenderer::Resize(uint32_t width, uint32_t height) {
    m_passWidth = width;
    m_passHeight = height;
    OutputDebugStringW(
        (L"[INFO] ShadowRenderer::Resize to " + std::to_wstring(width) + L"x" + std::to_wstring(height) + L"\n")
            .c_str());
}

// ============================================================================
// OffscreenRenderer 接口 — 离屏渲染核心
// ============================================================================

void ShadowRenderer::SetShadowPassParams(D3D12_GPU_VIRTUAL_ADDRESS lightCBAddress,
                                         D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle, uint32_t width, uint32_t height) {
    m_cachedLightCBAddress = lightCBAddress;
    m_passWidth = width;
    m_passHeight = height;
    m_currentDsvHandle = dsvHandle;
}

void ShadowRenderer::BeginOffscreen(CommandList &cmdList) {
    BeginOffscreen(cmdList, m_cachedLightCBAddress, m_currentDsvHandle, m_passWidth, m_passHeight);
}

void ShadowRenderer::BeginOffscreen(CommandList &cmdList, D3D12_GPU_VIRTUAL_ADDRESS lightCBAddress,
                                    D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle, uint32_t width, uint32_t height,
                                    ShadowPipeline pipeline) {
    if (!m_pso || !m_rootSignature) {
        ErrorReporter::Report("ShadowRenderer::BeginOffscreen: PSO or RootSignature not initialized");
        return;
    }

    m_passWidth = width;
    m_passHeight = height;
    m_currentDsvHandle = dsvHandle;

    D3D12_VIEWPORT viewport = {0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    D3D12_RECT scissorRect = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    cmdList.Get()->RSSetViewports(1, &viewport);
    cmdList.Get()->RSSetScissorRects(1, &scissorRect);

    cmdList.Get()->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0,
                                          nullptr); // Reversed-Z：远值 = 0
    cmdList.Get()->OMSetRenderTargets(0, nullptr, FALSE, &dsvHandle);

    // 管线选择（2026-12-03 结构收拢）：由**显式参数**决定，不再依赖隐式开关状态
    //   Direct   = m_pso（DirShadowVS 用 root SRV 直索引自建实例缓冲，Game 端逐物体 DrawInstanced）
    //   Indirect = m_indirectPSO（DirShadowVS_Indirect 读紧凑实例列表，Editor 端 ExecuteIndirect）
    //   两者的 PSO 描述/根签名完全一致（仅 VS 不同），因此切换不影响根参数对齐。
    ID3D12PipelineState *psoToBind = m_pso.Get();
    if (pipeline == ShadowPipeline::Indirect) {
        if (m_indirectPSO)
            psoToBind = m_indirectPSO.Get();
        else
            ErrorReporter::Report("ShadowRenderer::BeginOffscreen: indirect pipeline requested but m_indirectPSO is null");
    }
    cmdList.Get()->SetPipelineState(psoToBind);
    cmdList.Get()->SetGraphicsRootSignature(m_rootSignature.Get());
    // 2026-12-02 修复（GBV #935 ROOT_ARGUMENT_UNINITIALIZED @ Root Parameter [0] / Shadow.hlsl(113)）：
    //   根签名 param 0 = b0 `cbShadowObject`，此前**从未绑定**（本文件只绑了 1/2）→ GBV 报未初始化。
    //   间接 VS 并不读 b0（世界矩阵走实例数据 inst.World），因此这里绑光照 CB 只是把它置为**已初始化**，
    //   不改变任何着色结果；若将来恢复直绘路径，应改为绑真正的逐物体 CB。
    cmdList.Get()->SetGraphicsRootConstantBufferView(0, lightCBAddress);
    cmdList.Get()->SetGraphicsRootConstantBufferView(1, lightCBAddress);

    m_inPass = true;
}

void ShadowRenderer::EndOffscreen(CommandList &cmdList) {
    if (!m_inPass) {
        OutputDebugStringW(L"[WARN] ShadowRenderer::EndOffscreen: Called without matching BeginOffscreen\n");
        return;
    }
    m_inPass = false;
    (void)cmdList;
}

// ========================================================================
// OffscreenRenderer 接口 — 输出纹理访问
// ========================================================================

D3D12_GPU_DESCRIPTOR_HANDLE ShadowRenderer::GetOutputSRV() const { return {}; }

D3D12_CPU_DESCRIPTOR_HANDLE ShadowRenderer::GetOutputRTV() const { return {}; }

D3D12_CPU_DESCRIPTOR_HANDLE ShadowRenderer::GetDepthDSV() const { return m_currentDsvHandle; }

void ShadowRenderer::DrawInstanced(CommandList &cmdList, GeometryHandle geometryHandle,
                                   D3D12_GPU_VIRTUAL_ADDRESS instanceBufferAddress, uint32_t instanceCount) {
    if (!m_inPass || !m_geometryManager) {
        ErrorReporter::Report("ShadowRenderer::DrawInstanced: BeginOffscreen not called");
        return;
    }

    const auto *base = m_geometryManager->GetGeometryBase(geometryHandle);
    if (!base || !base->isGpuReady) {
        return;
    }

    auto &gpuMgr = GpuResourceManager::GetInstance();
    ID3D12Resource *vbResource = gpuMgr.GetResource(base->vertexBufferHandle);
    ID3D12Resource *ibResource = gpuMgr.GetResource(base->indexBufferHandle);

    if (!vbResource || !ibResource) {
        ErrorReporter::Report("ShadowRenderer::DrawInstanced - Invalid buffer");
        return;
    }

    D3D12_VERTEX_BUFFER_VIEW vbView;
    vbView.BufferLocation = vbResource->GetGPUVirtualAddress();
    vbView.StrideInBytes = base->vertexStride;
    vbView.SizeInBytes = static_cast<UINT>(base->vertexCount * base->vertexStride);

    D3D12_INDEX_BUFFER_VIEW ibView;
    ibView.BufferLocation = ibResource->GetGPUVirtualAddress();
    ibView.Format = base->indexFormat;
    ibView.SizeInBytes = static_cast<UINT>(base->indexCount * (base->indexFormat == DXGI_FORMAT_R32_UINT ? 4 : 2));

    cmdList.Get()->IASetVertexBuffers(0, 1, &vbView);
    cmdList.Get()->IASetIndexBuffer(&ibView);
    cmdList.Get()->IASetPrimitiveTopology(base->topology);

    // 绑定 InstanceData StructuredBuffer (slot 2, t12,space1)
    cmdList.Get()->SetGraphicsRootShaderResourceView(2, instanceBufferAddress);

    // 执行实例化绘制
    cmdList.Get()->DrawIndexedInstanced(base->indexCount, instanceCount, 0, 0, 0);
}

void ShadowRenderer::DrawIndexedInstancedSubmesh(CommandList &cmdList, GeometryHandle geometryHandle,
                                                 D3D12_GPU_VIRTUAL_ADDRESS instanceBufferAddress,
                                                 uint32_t instanceCount, uint32_t startIndex, int32_t startVertex,
                                                 uint32_t indexCount) {
    if (!m_inPass || !m_geometryManager) {
        ErrorReporter::Report("ShadowRenderer::DrawIndexedInstancedSubmesh: BeginOffscreen not called");
        return;
    }

    const auto *base = m_geometryManager->GetGeometryBase(geometryHandle);
    if (!base || !base->isGpuReady)
        return;

    auto &gpuMgr = GpuResourceManager::GetInstance();
    ID3D12Resource *vbResource = gpuMgr.GetResource(base->vertexBufferHandle);
    ID3D12Resource *ibResource = gpuMgr.GetResource(base->indexBufferHandle);
    if (!vbResource || !ibResource)
        return;

    D3D12_VERTEX_BUFFER_VIEW vbView;
    vbView.BufferLocation = vbResource->GetGPUVirtualAddress();
    vbView.StrideInBytes = base->vertexStride;
    vbView.SizeInBytes = static_cast<UINT>(base->vertexCount * base->vertexStride);

    D3D12_INDEX_BUFFER_VIEW ibView;
    ibView.BufferLocation = ibResource->GetGPUVirtualAddress();
    ibView.Format = base->indexFormat;
    ibView.SizeInBytes = static_cast<UINT>(base->indexCount * (base->indexFormat == DXGI_FORMAT_R32_UINT ? 4 : 2));

    cmdList.Get()->IASetVertexBuffers(0, 1, &vbView);
    cmdList.Get()->IASetIndexBuffer(&ibView);
    cmdList.Get()->IASetPrimitiveTopology(base->topology);

    cmdList.Get()->SetGraphicsRootShaderResourceView(2, instanceBufferAddress);

    uint32_t actualIndexCount = indexCount > 0 ? indexCount : base->indexCount;
    // BaseVertexLocation 恒为 0：dxmesh 索引已绝对化，startVertex 仅记录不参与绘制（见 SubMeshMaterialSlots.md §2.3）
    (void)startVertex;
    cmdList.Get()->DrawIndexedInstanced(actualIndexCount, instanceCount, startIndex, 0, 0);
}

void ShadowRenderer::DrawInstancedGBufferIndirect(CommandList &cmdList, ID3D12Resource *indirectArgsResource,
                                                  uint64_t indirectArgsByteOffset, uint32_t cmdCount) {

    if (m_indirectCmdSignature && indirectArgsResource) {

        // 2026-12-02 修复 #219（RenderDoc: "The current primitive topology in the Command List is
        //   D3D_PRIMITIVE_TOPOLOGY_UNDEFINED ... must match the Pipeline State topology type"）：
        //   ExecuteIndirect 前 IA 拓扑必须已设置——阴影 pass 用的是新建/复用的命令列表，
        //   若此前没人设过拓扑就是 UNDEFINED → 验证层报错 + 后续帧崩溃。
        //   与主视口 OpaqueRenderer::DrawInstancedGBufferIndirect 完全同款（那边也显式设 TRIANGLELIST，
        //   因为阴影 PSO 的 PrimitiveTopologyType = TRIANGLE）。
        cmdList.Get()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        cmdList.ExecuteIndirect(m_indirectCmdSignature.Get(), cmdCount, indirectArgsResource, indirectArgsByteOffset,
                                nullptr, 0);
    }
    return;
}

void ShadowRenderer::CreateIndirectCommandSignature() {
    auto device = m_context->GetDevice();
    if (!device)
        return;
    if (!m_rootSignature) {
        ErrorReporter::Report("ShadowRenderer::CreateIndirectCommandSignature: root signature not created");
        return;
    }

    // 2026-12-02 路径 A（单视口替代验证）：命令布局**对齐主视口 56B OpaqueIndirectCommand**
    //   （VBV 16B + IBV 16B + CONSTANT 4B + DRAW_INDEXED 20B），这样阴影 pass 可以直接
    //   消费剔除三阶段产出的同一份命令流：
    //     · VBV/IBV：构建器/紧凑阶段已固化 GPU 地址 → 渲染器不再逐桶 CPU 绑定；
    //     · CONSTANT → 根参数 slot 6（b5 gStartInstance）：本批在紧凑实例列表中的起始下标；
    //     · DRAW_INDEXED 必须最后（#743）。
    //   旧实现只有 DRAW_INDEXED 20B + pRootSignature=nullptr，无法与 56B 命令对齐。
    D3D12_INDIRECT_ARGUMENT_DESC argDescs[4] = {};
    argDescs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
    argDescs[0].VertexBuffer.Slot = 0;
    argDescs[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW;
    argDescs[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    argDescs[2].Constant.RootParameterIndex = 6;  // 根签名 slot 6 = b5 gStartInstance
    argDescs[2].Constant.Num32BitValuesToSet = 1; // 只写 startInstance 一个 dword
    argDescs[3].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;

    D3D12_COMMAND_SIGNATURE_DESC cmdSigDesc = {};
    cmdSigDesc.ByteStride = static_cast<UINT>(2 * sizeof(D3D12_VERTEX_BUFFER_VIEW) + sizeof(UINT) +
                                              sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)); // 16+16+4+20 = 56B
    cmdSigDesc.NumArgumentDescs = 4;
    cmdSigDesc.pArgumentDescs = argDescs;

    // 含 CONSTANT 参数 → **必须**传根签名（#743：仅当命令签名会修改根参数时才需要，反之亦然）
    ThrowIfFailed(device->CreateCommandSignature(&cmdSigDesc, m_rootSignature.Get(),
                                                 IID_PPV_ARGS(&m_indirectCmdSignature)));
    OutputDebugStringW(L"[INFO] ShadowRenderer: indirect command signature created (56B x4 args, CONSTANT -> b5)\n");
}

// ============================================================================
// 内部初始化
// ============================================================================

void ShadowRenderer::LoadShaders() {
    UINT compileFlags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
    compileFlags |= D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES;
    Microsoft::WRL::ComPtr<ID3DBlob> errors = nullptr;
    HRESULT hr;

    // 方向光 VS — 统一实例化模式
    hr = CompileShaderFromFile(L"Shaders/Shadow.hlsl", "DirShadowVS", "vs_5_1", compileFlags, m_vsBlob, &errors);
    if (FAILED(hr)) {
        if (errors) {
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        }
        throw std::runtime_error("ShadowRenderer: Failed to compile DirShadowVS");
    }

    // 间接路径 VS（2026-08-13）：DirShadowVS_Indirect——gShadowAppend 间接索引 gInstanceData，
    // ExecuteIndirect 逐桶消费复用实体桶数据（SV_InstanceID → gShadowAppend 桶段 → gInstanceData）
    hr = CompileShaderFromFile(L"Shaders/Shadow.hlsl", "DirShadowVS_Indirect", "vs_5_1", compileFlags, m_indirectVSBlob,
                               &errors);
    if (FAILED(hr)) {
        if (errors) {
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        }
        throw std::runtime_error("ShadowRenderer: Failed to compile DirShadowVS_Indirect");
    }

    // 阴影 PS (入口: ShadowPS)
    hr = CompileShaderFromFile(L"Shaders/Shadow.hlsl", "ShadowPS", "ps_5_1", compileFlags, m_psBlob, &errors);
    if (FAILED(hr)) {
        if (errors) {
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        }
        throw std::runtime_error("ShadowRenderer: Failed to compile ShadowPS");
    }

    OutputDebugStringW(L"[INFO] Shadow shaders compiled successfully\n");
}

void ShadowRenderer::CreateRootSignature() {
    auto device = m_context->GetDevice();

    // ========================================================================
    // 根参数布局 (对齐 Shadow.hlsl):
    //   slot 0: b0 cbShadowObject   (CBV — VS) 点光源单面/GS 路径使用 gWorld
    //   slot 1: b1 cbDirShadow / cbPointShadow (CBV — VS+GS) 光源 VP 矩阵
    //   slot 2: t12,space1          (SRV — VS) StructuredBuffer<InstanceData>
    //   slot 3: b2                  (root constant — VS) gShadowLightIndex
    //   slot 4: t13,space1          (SRV — VS) StructuredBuffer<uint> gShadowAppend（阴影剔除
    //            结果，2026-08-13 桶分段——DirShadowVS_Indirect 间接索引；复用实体桶数据）
    //   slot 5: b4                  (CBV — VS) CullParamsL2c（gL2cEnabled/gBucketBase——2026-08-15
    //            对齐主视口 color.hlsl b4：阴影 VS 间接索引 gShadowAppend[gBucketBase+instanceID]，
    //            gBucketBase = 本桶 shadowAppend 起始偏移，Editor 每桶上传）
    //   slot 6: b5                  (root constant — VS) gStartInstance（2026-12-02 间接阴影路径：
    //            命令签名 CONSTANT 参数写出；本批在紧凑实例列表中的起始下标，与主视口 b4 同语义）
    // ========================================================================
    CD3DX12_ROOT_PARAMETER slotRootParameter[7];

    slotRootParameter[0].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_VERTEX); // b0
    slotRootParameter[1].InitAsConstantBufferView(1, 0, D3D12_SHADER_VISIBILITY_ALL);    // b1: GS 也需读取
    slotRootParameter[2].InitAsShaderResourceView(
        12, 1, D3D12_SHADER_VISIBILITY_VERTEX); // t12,space1: InstanceData StructuredBuffer
    slotRootParameter[3].InitAsConstants(1, 2, 0, D3D12_SHADER_VISIBILITY_VERTEX); // b2: gShadowLightIndex
    slotRootParameter[4].InitAsShaderResourceView(
        13, 1, D3D12_SHADER_VISIBILITY_VERTEX); // t13,space1: gShadowAppend（旧桶模型，已退役）
    slotRootParameter[5].InitAsConstantBufferView(
        4, 0, D3D12_SHADER_VISIBILITY_VERTEX); // b4: CullParamsL2c（旧桶偏移，已退役）
    slotRootParameter[6].InitAsConstants(1, 5, 0, D3D12_SHADER_VISIBILITY_VERTEX); // b5: gStartInstance

    CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(7, slotRootParameter, 0, nullptr,
                                            D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);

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

void ShadowRenderer::CreatePSO() {
    auto device = m_context->GetDevice();

    D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};

    D3D12_DEPTH_STENCIL_DESC depthStencilDesc = {};
    depthStencilDesc.DepthEnable = TRUE;
    depthStencilDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    depthStencilDesc.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
    depthStencilDesc.StencilEnable = FALSE;

    D3D12_RASTERIZER_DESC rasterizerDesc = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    rasterizerDesc.DepthBias = 0;
    rasterizerDesc.DepthBiasClamp = 0.0f;
    rasterizerDesc.SlopeScaledDepthBias = 0.0f;
    rasterizerDesc.CullMode = D3D12_CULL_MODE_NONE; // 阴影贴图：不剔除背面，避免视角依赖的深度缺失
    // ── 2026-12-03：caster 侧深度偏置**归零**（DepthBias / SlopeScaledDepthBias 全 0）──
    //   背景：反向 Z + GREATER 下，正 bias 会把 caster 深度推向**光源方向（更近）**，
    //         语义与标准 Z 相反 → 原本"抵消 acne"的偏置变成"加重自阴影"（git 史：`DepthFunc`
    //         已从 LESS 翻为 GREATER，但 bias 未随之翻符号；项目文档 `ReversedZMigration.md:99`
    //         亦已记录此坑）。
    //   决策（对齐大型引擎）：消自阴影的主导权放在**接收侧**——`ShadowSampling.hlsl` 的
    //         `SampleDirShadow` 用「法线偏移 + 斜率缩放的接收侧容差」（UE VSM receiver-plane
    //         depth bias 思路）。深度缓冲为 D32_FLOAT（r = 2^-23），caster 侧 bias 数值本身
    //         近乎噪声，留着只增风险，故归零。
    //   注：正面剔除（CULL_MODE_FRONT）不默认启用——单面墙体/屋顶会因此漏光；大型引擎也是
    //       按材质 two-sided 决定，属后续可选开关。

    D3D12_BLEND_DESC blendDesc = CD3DX12_BLEND_DESC(D3D12_DEFAULT);

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = {inputLayout, _countof(inputLayout)};
    psoDesc.pRootSignature = m_rootSignature.Get();
    psoDesc.VS = {reinterpret_cast<BYTE *>(m_vsBlob->GetBufferPointer()), m_vsBlob->GetBufferSize()};
    psoDesc.PS = {reinterpret_cast<BYTE *>(m_psBlob->GetBufferPointer()), m_psBlob->GetBufferSize()};
    psoDesc.RasterizerState = rasterizerDesc;
    psoDesc.BlendState = blendDesc;
    psoDesc.DepthStencilState = depthStencilDesc;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 0;
    psoDesc.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
    psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleDesc.Quality = 0;

    ThrowIfFailed(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_pso)));

    OutputDebugStringW(L"[INFO] Shadow PSO created successfully\n");
}

void ShadowRenderer::CreateIndirectPSO() {
    // 2026-08-13：DirShadowVS_Indirect（gShadowAppend 间接索引 gInstanceData）PSO——ExecuteIndirect 逐桶
    // 消费复用实体桶数据专用（EditorShadowRenderSystem）。PSO 描述与 CreatePSO 相同，仅 VS 换 m_indirectVSBlob。
    auto device = m_context->GetDevice();
    if (!device || !m_indirectVSBlob)
        return;

    D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};

    D3D12_DEPTH_STENCIL_DESC depthStencilDesc = {};
    depthStencilDesc.DepthEnable = TRUE;
    depthStencilDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    depthStencilDesc.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
    depthStencilDesc.StencilEnable = FALSE;

    D3D12_RASTERIZER_DESC rasterizerDesc = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    rasterizerDesc.DepthBias = 0;
    rasterizerDesc.DepthBiasClamp = 0.0f;
    rasterizerDesc.SlopeScaledDepthBias = 0.0f;
    rasterizerDesc.CullMode = D3D12_CULL_MODE_NONE;

    D3D12_BLEND_DESC blendDesc = CD3DX12_BLEND_DESC(D3D12_DEFAULT);

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = {inputLayout, _countof(inputLayout)};
    psoDesc.pRootSignature = m_rootSignature.Get();
    psoDesc.VS = {reinterpret_cast<BYTE *>(m_indirectVSBlob->GetBufferPointer()), m_indirectVSBlob->GetBufferSize()};
    psoDesc.PS = {reinterpret_cast<BYTE *>(m_psBlob->GetBufferPointer()), m_psBlob->GetBufferSize()};
    psoDesc.RasterizerState = rasterizerDesc;
    psoDesc.BlendState = blendDesc;
    psoDesc.DepthStencilState = depthStencilDesc;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 0;
    psoDesc.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
    psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleDesc.Quality = 0;

    ThrowIfFailed(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_indirectPSO)));

    OutputDebugStringW(L"[INFO] Shadow indirect PSO created (DirShadowVS_Indirect)\n");
}

// ========================================================================
// 点光源阴影（实例化，单面）着色器加载
// ========================================================================

void ShadowRenderer::LoadPointInstancedShaders() {
    UINT compileFlags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
    compileFlags |= D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES;
    Microsoft::WRL::ComPtr<ID3DBlob> errors;

    HRESULT hr = CompileShaderFromFile(L"Shaders/Shadow.hlsl", "PointShadowVS_Instanced", "vs_5_1", compileFlags,
                                       m_pointInstancedVSBlob, &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        throw std::runtime_error("ShadowRenderer: Failed to compile PointShadowVS_Instanced");
    }
    // 复用 ShadowPS + 方向光根签名
}

// ========================================================================
// 点光源阴影 PSO（实例化，单面，复用方向光根签名）
// ========================================================================

void ShadowRenderer::CreatePointInstancedPSO() {
    auto device = m_context->GetDevice();

    D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_DEPTH_STENCIL_DESC dsDesc = {};
    dsDesc.DepthEnable = TRUE;
    dsDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    dsDesc.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
    dsDesc.StencilEnable = FALSE;
    D3D12_RASTERIZER_DESC rasterDesc = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    rasterDesc.DepthBias = 0;
    rasterDesc.DepthBiasClamp = 0.0f;
    rasterDesc.SlopeScaledDepthBias = 0.0f;
    rasterDesc.CullMode = D3D12_CULL_MODE_NONE;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = {inputLayout, _countof(inputLayout)};
    psoDesc.pRootSignature = m_rootSignature.Get(); // 复用方向光根签名
    psoDesc.VS = {m_pointInstancedVSBlob->GetBufferPointer(), m_pointInstancedVSBlob->GetBufferSize()};
    psoDesc.PS = {m_psBlob->GetBufferPointer(), m_psBlob->GetBufferSize()}; // 复用 ShadowPS
    psoDesc.RasterizerState = rasterDesc;
    psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    psoDesc.DepthStencilState = dsDesc;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 0;
    psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleDesc.Quality = 0;
    ThrowIfFailed(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_pointInstancedPSO)));
    OutputDebugStringW(L"[INFO] ShadowRenderer: Point instanced PSO created\n");
}

// ========================================================================
// 点光源阴影（GS 展开）着色器加载
// ========================================================================

void ShadowRenderer::LoadPointGSShaders() {
    UINT compileFlags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
    compileFlags |= D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES;
    Microsoft::WRL::ComPtr<ID3DBlob> errors;

    HRESULT hr;

    hr = CompileShaderFromFile(L"Shaders/Shadow.hlsl", "PointShadowVS_GS", "vs_5_1", compileFlags, m_pointGSVSBlob,
                               &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        throw std::runtime_error("ShadowRenderer: Failed to compile PointShadowVS_GS");
    }

    hr = CompileShaderFromFile(L"Shaders/Shadow.hlsl", "PointShadowGS", "gs_5_1", compileFlags, m_pointGSGSBlob,
                               &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        throw std::runtime_error("ShadowRenderer: Failed to compile PointShadowGS");
    }

    hr = CompileShaderFromFile(L"Shaders/Shadow.hlsl", "ShadowPS_Point", "ps_5_1", compileFlags, m_pointGSPSBlob,
                               &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        throw std::runtime_error("ShadowRenderer: Failed to compile ShadowPS_Point");
    }
}

// ========================================================================
// 点光源阴影 PSO（GS 展开，复用方向光根签名）
// ========================================================================

void ShadowRenderer::CreatePointGSPSO() {
    auto device = m_context->GetDevice();

    D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_DEPTH_STENCIL_DESC dsDesc = {};
    dsDesc.DepthEnable = TRUE;
    dsDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    dsDesc.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
    dsDesc.StencilEnable = FALSE;
    D3D12_RASTERIZER_DESC rasterDesc = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    rasterDesc.DepthBias = 0;
    rasterDesc.DepthBiasClamp = 0.0f;
    rasterDesc.SlopeScaledDepthBias = 0.0f;
    rasterDesc.CullMode = D3D12_CULL_MODE_NONE;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = {inputLayout, _countof(inputLayout)};
    psoDesc.pRootSignature = m_rootSignature.Get();
    psoDesc.VS = {m_pointGSVSBlob->GetBufferPointer(), m_pointGSVSBlob->GetBufferSize()};
    psoDesc.GS = {m_pointGSGSBlob->GetBufferPointer(), m_pointGSGSBlob->GetBufferSize()};
    psoDesc.PS = {m_pointGSPSBlob->GetBufferPointer(), m_pointGSPSBlob->GetBufferSize()};
    psoDesc.RasterizerState = rasterDesc;
    psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    psoDesc.DepthStencilState = dsDesc;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 0;
    psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleDesc.Quality = 0;
    ThrowIfFailed(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_pointGSPSO)));
    OutputDebugStringW(L"[INFO] ShadowRenderer: Point GS PSO created\n");
}

// ========================================================================
// 聚光灯阴影着色器加载（实例化，单面，复用方向光根签名）
// ========================================================================

void ShadowRenderer::LoadSpotShaders() {
    UINT compileFlags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
    compileFlags |= D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES;
    Microsoft::WRL::ComPtr<ID3DBlob> errors;

    HRESULT hr = CompileShaderFromFile(L"Shaders/Shadow.hlsl", "SpotShadowVS_Instanced", "vs_5_1", compileFlags,
                                       m_spotVSBlob, &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        throw std::runtime_error("ShadowRenderer: Failed to compile SpotShadowVS_Instanced");
    }
    // 复用 ShadowPS + 方向光根签名
}

void ShadowRenderer::CreateSpotPSO() {
    auto device = m_context->GetDevice();

    D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_DEPTH_STENCIL_DESC dsDesc = {};
    dsDesc.DepthEnable = TRUE;
    dsDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    dsDesc.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
    dsDesc.StencilEnable = FALSE;
    D3D12_RASTERIZER_DESC rasterDesc = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    rasterDesc.DepthBias = 0;
    rasterDesc.DepthBiasClamp = 0.0f;
    rasterDesc.SlopeScaledDepthBias = 0.0f;
    rasterDesc.CullMode = D3D12_CULL_MODE_NONE;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = {inputLayout, _countof(inputLayout)};
    psoDesc.pRootSignature = m_rootSignature.Get();
    psoDesc.VS = {m_spotVSBlob->GetBufferPointer(), m_spotVSBlob->GetBufferSize()};
    psoDesc.PS = {m_psBlob->GetBufferPointer(), m_psBlob->GetBufferSize()};
    psoDesc.RasterizerState = rasterDesc;
    psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    psoDesc.DepthStencilState = dsDesc;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 0;
    psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleDesc.Quality = 0;
    ThrowIfFailed(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_spotPSO)));
    OutputDebugStringW(L"[INFO] ShadowRenderer: Spot PSO created\n");
}

} // namespace DX12Engine::Renderer
