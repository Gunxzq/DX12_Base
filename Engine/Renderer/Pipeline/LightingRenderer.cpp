#include "LightingRenderer.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Utils/ShaderUtils.h"
#include "Resource/Core/DescriptorHeapCollection.h" // t15 回退描述符（2026-12-02）

using namespace DX12Engine::Renderer;

// ========================================================================
// 生命周期
// ========================================================================

void LightingRenderer::SetDeviceContext(D3D12DeviceContext *context) { m_context = context; }

void LightingRenderer::Initialize() {
    if (!m_context) {
        throw std::runtime_error("LightingRenderer: Device context not set before Initialize");
    }

    LoadShaders();

    if (!m_vsBlob || !m_psBlob) {
        ErrorReporter::Fatal("LightingRenderer: Failed to load shaders");
    }

    CreateRootSignature();
    CreatePSO();

    // 2026-12-02：t15 回退描述符（null TextureCubeArray）。阵列不可用时绑定它，
    //   避免 GBV #935 未初始化根参数（probeIndex>0 的像素会实际采样 t15）。
    if (auto *heaps = m_context->GetDescriptorHeapCollection()) {
        m_nullCubeArraySrvSlot = heaps->Allocate(Resource::HeapTag::Default, Resource::PartitionType::Texture);
        if (m_nullCubeArraySrvSlot != UINT32_MAX) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
            srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.TextureCubeArray.MostDetailedMip = 0;
            srv.TextureCubeArray.MipLevels = 1;
            srv.TextureCubeArray.First2DArrayFace = 0;
            srv.TextureCubeArray.NumCubes = 1;
            m_context->GetDevice()->CreateShaderResourceView(
                nullptr, &srv,
                heaps->GetPartitionCpuHandle(Resource::PartitionType::Texture, m_nullCubeArraySrvSlot,
                                             Resource::HeapTag::Default));
            m_nullCubeArraySrv = heaps->GetPartitionGpuHandle(Resource::PartitionType::Texture, m_nullCubeArraySrvSlot,
                                                              Resource::HeapTag::Default);
        }
    }

    OutputDebugStringW(L"[INFO] LightingRenderer initialized successfully\n");
}

void LightingRenderer::OnResize(uint32_t width, uint32_t height) {}

void LightingRenderer::Update(float deltaTime) {}

// ========================================================================
// 着色器加载（带完整错误报告）
// ========================================================================

void LightingRenderer::LoadShaders() {
    UINT compileFlags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION | D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES;

    Microsoft::WRL::ComPtr<ID3DBlob> errors;
    HRESULT hr;

    hr = CompileShaderFromFile(L"Shaders/lighting.hlsl", "VS", "vs_5_1", compileFlags, m_vsBlob, &errors);
    if (FAILED(hr)) {
        if (errors) {
            const char *errMsg = reinterpret_cast<const char *>(errors->GetBufferPointer());
            OutputDebugStringA("=== LIGHTING VS COMPILATION ERROR ===\n");
            OutputDebugStringA(errMsg);
            OutputDebugStringA("======================================\n");
        }
        throw std::runtime_error("LightingRenderer: Failed to compile Vertex Shader");
    }

    errors = nullptr;
    hr = CompileShaderFromFile(L"Shaders/lighting.hlsl", "PS", "ps_5_1", compileFlags, m_psBlob, &errors);
    if (FAILED(hr)) {
        if (errors) {
            const char *errMsg = reinterpret_cast<const char *>(errors->GetBufferPointer());
            OutputDebugStringA("=== LIGHTING PS COMPILATION ERROR ===\n");
            OutputDebugStringA(errMsg);
            OutputDebugStringA("======================================\n");
        }
        throw std::runtime_error("LightingRenderer: Failed to compile Pixel Shader");
    }

    OutputDebugStringW(L"[INFO] LightingRenderer shaders compiled successfully\n");
}

// ========================================================================
// 根签名
// ========================================================================

void LightingRenderer::CreateRootSignature() {
    auto device = m_context->GetDevice();

    // 根参数布局:
    //   slot 0: b1  cbPass                                  (CBV)
    //   slot 1: b2  cbLights                                (CBV)
    //   slot 2: t20 Albedo RT                               (SRV 描述符表)
    //   slot 3: t21 Normal RT                               (SRV 描述符表)
    //   slot 4: t22 Material RT                             (SRV 描述符表)
    //   slot 5: t23 WorldPos RT                             (SRV 描述符表)
    //   slot 6: t24 Emissive RT                             (SRV 描述符表)
    //   slot 7: t16 SSAO Map                                (SRV 描述符表)
    //   slot 8: t10 EnvMap                                  (SRV 描述符表)
    //   slot 9: t15 ReflectionCubemapArray                  (SRV 描述符表)
    //   slot 10: t11,space1 ShadowParams                       (SRV 描述符表)
    //   slot 11: t14,space1 gShadowMaps[]                      (无界纹理数组 SRV)
    //   slot 12: t25 DepthMap                                  (SRV 描述符表——主相机深度，2026-08-13 worldPos 重建)
    //   slot 13: b3  cbFog                                     (CBV——解析雾/体积雾共用参数，2026-12-03)
    CD3DX12_ROOT_PARAMETER params[14];

    params[0].InitAsConstantBufferView(1, 0, D3D12_SHADER_VISIBILITY_ALL);
    params[1].InitAsConstantBufferView(2, 0, D3D12_SHADER_VISIBILITY_PIXEL);

    CD3DX12_DESCRIPTOR_RANGE rtRanges[11];
    for (uint32_t i = 0; i < 5; ++i)
        rtRanges[i].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 20 + i, 0); // t20..t24: G-buffer 5 张
    rtRanges[5].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 16, 0);         // t16: SSAO
    rtRanges[6].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 10, 0);         // t10: EnvMap
    rtRanges[7].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 15, 0);         // t15: Cubemap Array
    rtRanges[8].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 11, 1);         // t11,space1: ShadowParams
    rtRanges[9].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 14, 1);  // t14,space1: gShadowMaps[] (无界)
    rtRanges[10].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 25, 0);        // t25: DepthMap（主相机深度，2026-08-13）
    for (uint32_t i = 0; i < 11; ++i)
        params[2 + i].InitAsDescriptorTable(1, &rtRanges[i], D3D12_SHADER_VISIBILITY_PIXEL);

    // slot 13: b3 cbFog（解析雾/体积雾共用参数；2026-12-03）
    //   FogManager 每帧上传 FogConstants（96B），lighting/sky/water 共用同一 cbuffer。
    params[13].InitAsConstantBufferView(3, 0, D3D12_SHADER_VISIBILITY_PIXEL);

    // 静态采样器 s3: PointClamp, s10: EnvMap 线性 Clamp, s11: 阴影比较
    CD3DX12_STATIC_SAMPLER_DESC staticSamplers[3];
    staticSamplers[0].Init(3, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                           D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
    staticSamplers[1].Init(10, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                           D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
    staticSamplers[2].Init(11, D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_BORDER,
                           D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_BORDER, 0.0f, 0,
                           D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK);

    CD3DX12_ROOT_SIGNATURE_DESC rsDesc;
    rsDesc.Init(14, params, 3, staticSamplers, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);

    Microsoft::WRL::ComPtr<ID3DBlob> signature, error;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error);
    if (error) {
        OutputDebugStringA(reinterpret_cast<const char *>(error->GetBufferPointer()));
    }
    ThrowIfFailed(hr);

    ThrowIfFailed(device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(),
                                              IID_PPV_ARGS(&m_rootSignature)));
}

// ========================================================================
// PSO — 无深度/模板、不剔除背面、单 RT 输出到交换链
// ========================================================================

void LightingRenderer::CreatePSO() {
    auto device = m_context->GetDevice();

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.pRootSignature = m_rootSignature.Get();
    psoDesc.VS = {reinterpret_cast<BYTE *>(m_vsBlob->GetBufferPointer()), m_vsBlob->GetBufferSize()};
    psoDesc.PS = {reinterpret_cast<BYTE *>(m_psBlob->GetBufferPointer()), m_psBlob->GetBufferSize()};

    psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);

    D3D12_DEPTH_STENCIL_DESC dsDesc = {};
    dsDesc.DepthEnable = FALSE;
    dsDesc.StencilEnable = FALSE;
    psoDesc.DepthStencilState = dsDesc;

    psoDesc.NumRenderTargets = 1;
    psoDesc.RTVFormats[0] = m_context->GetSceneColorFormat(); // 跟随 HDR 开关（关闭时 == backBufferFormat）
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.SampleDesc.Count = 1;

    ThrowIfFailed(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_pso)));

    OutputDebugStringW(L"[INFO] LightingRenderer PSO created successfully\n");
}

// ========================================================================
// 帧渲染接口
// ========================================================================

void LightingRenderer::BeginFrame(CommandList &cmdList, D3D12_GPU_VIRTUAL_ADDRESS passConstantsAddress,
                                  D3D12_GPU_VIRTUAL_ADDRESS lightCBAddress, D3D12_GPU_DESCRIPTOR_HANDLE albedoSrv,
                                  D3D12_GPU_DESCRIPTOR_HANDLE normalSrv, D3D12_GPU_DESCRIPTOR_HANDLE materialSrv,
                                  D3D12_GPU_DESCRIPTOR_HANDLE worldPosSrv, D3D12_GPU_DESCRIPTOR_HANDLE emissiveSrv,
                                  D3D12_GPU_DESCRIPTOR_HANDLE ssaoSrv, D3D12_GPU_DESCRIPTOR_HANDLE envMapSrv,
                                  D3D12_GPU_DESCRIPTOR_HANDLE cubemapArraySrv,
                                  D3D12_GPU_DESCRIPTOR_HANDLE shadowDataSRV, D3D12_GPU_DESCRIPTOR_HANDLE shadowMapSRV,
                                  D3D12_GPU_DESCRIPTOR_HANDLE depthSrv, D3D12_GPU_VIRTUAL_ADDRESS fogCBAddress) {
    if (!m_pso || !m_rootSignature)
        return;

    cmdList.Get()->SetPipelineState(m_pso.Get());
    cmdList.Get()->SetGraphicsRootSignature(m_rootSignature.Get());
    cmdList.Get()->SetGraphicsRootConstantBufferView(0, passConstantsAddress);
    cmdList.Get()->SetGraphicsRootConstantBufferView(1, lightCBAddress);
    // slot 13: b3 cbFog（解析雾；地址为 0 时着色器内 gFogSunColor.w=0 → 不生效）
    cmdList.Get()->SetGraphicsRootConstantBufferView(13, fogCBAddress);

    // slot 2-5: G-buffer RT SRV
    if (albedoSrv.ptr != 0)
        cmdList.Get()->SetGraphicsRootDescriptorTable(2, albedoSrv);
    if (normalSrv.ptr != 0)
        cmdList.Get()->SetGraphicsRootDescriptorTable(3, normalSrv);
    if (materialSrv.ptr != 0)
        cmdList.Get()->SetGraphicsRootDescriptorTable(4, materialSrv);
    if (worldPosSrv.ptr != 0)
        cmdList.Get()->SetGraphicsRootDescriptorTable(5, worldPosSrv);
    if (emissiveSrv.ptr != 0)
        cmdList.Get()->SetGraphicsRootDescriptorTable(6, emissiveSrv);

    // slot 7: SSAO
    if (ssaoSrv.ptr != 0)
        cmdList.Get()->SetGraphicsRootDescriptorTable(7, ssaoSrv);

    // slot 8: 环境贴图
    if (envMapSrv.ptr != 0)
        cmdList.Get()->SetGraphicsRootDescriptorTable(8, envMapSrv);

    // slot 9: 反射探针 Cubemap Array（**必须绑**：probeIndex>0 的像素会实际采样 t15）
    if (cubemapArraySrv.ptr != 0)
        cmdList.Get()->SetGraphicsRootDescriptorTable(9, cubemapArraySrv);
    else if (m_nullCubeArraySrv.ptr != 0)
        cmdList.Get()->SetGraphicsRootDescriptorTable(9, m_nullCubeArraySrv);

    // slot 10: t11,space1 ShadowParams（gShadowParams 结构化缓冲）
    // slot 11: t14,space1 gShadowMaps[]（无界纹理数组 SRV）
    // 2026-12-02 恢复采样：绑定条件 = 句柄非空。**空则不访问**，由 CPU 侧 gHasShadow 判定保证
    //   （只有 GetShadowDataSRV()/GetShadowMapSRV() 都有效时才置 1）——
    //   这样既不产生 GBV #935（根参数未初始化），也不会读到别处遗留的描述符。
    if (shadowDataSRV.ptr != 0)
        cmdList.Get()->SetGraphicsRootDescriptorTable(10, shadowDataSRV);
    if (shadowMapSRV.ptr != 0)
        cmdList.Get()->SetGraphicsRootDescriptorTable(11, shadowMapSRV);

    // slot 12: 主相机深度（2026-08-13：worldPos 深度重建——标准延迟光照，光照 PASS 输入主深度）
    if (depthSrv.ptr != 0)
        cmdList.Get()->SetGraphicsRootDescriptorTable(12, depthSrv);
}

void LightingRenderer::Draw(CommandList &cmdList) {
    if (!m_pso)
        return;
    cmdList.Get()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    cmdList.Get()->DrawInstanced(4, 1, 0, 0);
}

void LightingRenderer::EndFrame() {}
