#include "TonemapRenderer.h"
#include "Common/d3dUtil.h" // windows.h + CD3DX12 辅助
#include "Logger/Logger.h"
#include "Renderer/Effects/AutoExposure/AutoExposureManager.h" // 自动曝光参数（独立效果，不在 HDR 结构里）
#include "Renderer/Effects/Bloom/BloomManager.h"               // 泛光参数（独立效果）
#include "Renderer/RHI/Command/CommandList/CommandList.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Utils/ShaderUtils.h"
#include "Renderer/World/Environment/Fog/FogManager.h"
#include "Renderer/World/Environment/Weather/WeatherManager.h"
#include "Renderer/World/Environment/Hdr/HdrManager.h"
#include "Renderer/World/Scene/Water/WaterManager.h" // Hdr() 入口（HDR 参数不在设备上下文）
#include "Renderer/World/Environment/Hdr/HdrManager.h"   // Resource::HdrDesc + 有效曝光派生量
#include "Common/d3dx12.h"

using namespace DirectX;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::World; // 环境管理器（Hdr/AutoExposure/Bloom/Fog/Weather/Water）在此命名空间

namespace DX12Engine::Renderer {

void TonemapRenderer::OnResize(uint32_t width, uint32_t height) {
    // 无尺寸相关的 GPU 资源（LDR 靶由 EditorViewport 管理），无需重建
    (void)width;
    (void)height;
}

void TonemapRenderer::Initialize() { m_initialized = CreatePipeline(); }

bool TonemapRenderer::CreatePipeline() {
    if (!m_context) {
        Logger::Logger::GetInstance()->Error("[TonemapRenderer] Device context not set before Initialize");
        return false;
    }
    auto *device = m_context->GetDevice();

    const D3D_SHADER_MACRO defines[] = {{nullptr, nullptr}};
    Microsoft::WRL::ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;
#if defined(_DEBUG)
    flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif

    HRESULT hr = CompileShaderFromFile(L"Shaders/Tonemap.hlsl", "VS", "vs_5_0", flags, vsBlob, &errBlob);
    if (FAILED(hr)) {
        if (errBlob)
            Logger::Logger::GetInstance()->Error("[TonemapRenderer] Compile VS failed:\n{}",
                                                 static_cast<const char *>(errBlob->GetBufferPointer()));
        return false;
    }
    hr = CompileShaderFromFile(L"Shaders/Tonemap.hlsl", "PS", "ps_5_0", flags, psBlob, &errBlob);
    if (FAILED(hr)) {
        if (errBlob)
            Logger::Logger::GetInstance()->Error("[TonemapRenderer] Compile PS failed:\n{}",
                                                 static_cast<const char *>(errBlob->GetBufferPointer()));
        return false;
    }

    // ── 根签名：slot0 = 16 个 32bit 常量；slot1 = t0（HDR sceneColor）；slot2 = t1（适应亮度）；静态采样器 s0 ──
    {
        CD3DX12_DESCRIPTOR_RANGE srvRange0;
        srvRange0.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0); // t0
        CD3DX12_DESCRIPTOR_RANGE srvRange1;
        srvRange1.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1); // t1（自动曝光结果）
        CD3DX12_DESCRIPTOR_RANGE srvRange2;
        srvRange2.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2); // t2（Bloom）

        CD3DX12_ROOT_PARAMETER params[4];
        params[0].InitAsConstants(20, 0, 0, D3D12_SHADER_VISIBILITY_PIXEL);            // b0（20 dwords）
        params[1].InitAsDescriptorTable(1, &srvRange0, D3D12_SHADER_VISIBILITY_PIXEL); // t0
        params[2].InitAsDescriptorTable(1, &srvRange1, D3D12_SHADER_VISIBILITY_PIXEL); // t1
        params[3].InitAsDescriptorTable(1, &srvRange2, D3D12_SHADER_VISIBILITY_PIXEL); // t2

        CD3DX12_STATIC_SAMPLER_DESC sampler(0, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                            D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL; // 规则 6：静态采样器必须声明

        CD3DX12_ROOT_SIGNATURE_DESC rootDesc;
        rootDesc.Init(4, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);

        Microsoft::WRL::ComPtr<ID3DBlob> serialized, sigErrors;
        hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &sigErrors);
        if (FAILED(hr)) {
            if (sigErrors)
                Logger::Logger::GetInstance()->Error("[TonemapRenderer] SerializeRootSignature failed:\n{}",
                                                     static_cast<const char *>(sigErrors->GetBufferPointer()));
            return false;
        }
        hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                         IID_PPV_ARGS(&m_rootSig));
        if (FAILED(hr))
            return false;
    }

    // ── PSO：全屏三角形、无深度、CullMode=NONE、RTV = LDR 输出格式（backBufferFormat）──
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
        psoDesc.pRootSignature = m_rootSig.Get();
        psoDesc.VS = {vsBlob->GetBufferPointer(), vsBlob->GetBufferSize()};
        psoDesc.PS = {psBlob->GetBufferPointer(), psBlob->GetBufferSize()};
        psoDesc.InputLayout = {nullptr, 0};

        psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
        psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; // 规则 5
        psoDesc.RasterizerState.DepthClipEnable = TRUE;

        psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT); // 不透明覆盖 LDR 靶
        psoDesc.DepthStencilState.DepthEnable = FALSE;
        psoDesc.DepthStencilState.StencilEnable = FALSE;
        psoDesc.SampleMask = UINT_MAX;
        psoDesc.SampleDesc.Count = 1; // 与 LDR 靶一致（缺此 → INVALID_SAMPLE_DESC）
        psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        psoDesc.NumRenderTargets = 1;
        psoDesc.RTVFormats[0] = m_context->GetBackBufferFormat(); // LDR 输出
        psoDesc.DSVFormat = DXGI_FORMAT_UNKNOWN;

        hr = device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_pso));
        if (FAILED(hr)) {
            Logger::Logger::GetInstance()->Error("[TonemapRenderer] CreateGraphicsPipelineState failed hr=0x{:X}",
                                                 static_cast<unsigned>(hr));
            return false;
        }
    }

    Logger::Logger::GetInstance()->Info("[TonemapRenderer] initialized (LDR fmt=DXGI_FORMAT {})",
                                        static_cast<int>(m_context->GetBackBufferFormat()));
    return true;
}

void TonemapRenderer::Render(CommandList &cmdList, D3D12_GPU_DESCRIPTOR_HANDLE hdrSRV,
                             D3D12_GPU_DESCRIPTOR_HANDLE adaptedSRV, D3D12_GPU_DESCRIPTOR_HANDLE bloomSRV,
                             D3D12_CPU_DESCRIPTOR_HANDLE ldrRTV, uint32_t width, uint32_t height,
                             uint32_t tonemapOperator) {
    if (!IsInitialized() || !m_context)
        return;
    ID3D12GraphicsCommandList *cmd = cmdList.Get();
    if (!cmd)
        return;

    cmd->SetGraphicsRootSignature(m_rootSig.Get());
    cmd->SetPipelineState(m_pso.Get());

    // 描述符堆：t0/t1 都是描述符表，必须先 SetDescriptorHeaps（否则 #708 SET_DESCRIPTOR_TABLE_INVALID）
    if (!m_descriptorHeaps)
        return;
    ID3D12DescriptorHeap *heaps[] = {m_descriptorHeaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, m_heapTag)};
    if (!heaps[0])
        return;
    cmd->SetDescriptorHeaps(1, heaps);

    // HDR / 自动曝光 / 泛光参数**不在设备上下文**（2026-12-05 迁出）：
    //   色调映射·曝光 → `HdrManager`（数据 = Resource::HdrDesc，HDR 是场景数据的效果）
    //   自动曝光 / 泛光 → 各自管理器（独立效果、独立着色器）
    auto &hdrMgr = DX12Engine::World::HdrManager::GetInstance();
    const auto &hdrParams = hdrMgr.GetParams();
    const auto &aeParams = AutoExposureManager::GetInstance().GetParams();
    const auto &bloomParams = BloomManager::GetInstance().GetParams();

    // 20×32bit root constants（对应 Tonemap.hlsl 的 cbuffer）：
    // 曝光/算子/饱和/对比度 | sRGB 编码/过曝调试/pad×2 | 自动曝光开关/key/min/max | Bloom 开关/强度/pad×2 | pad×4
    const float params[20] = {hdrMgr.GetEffectiveExposure(),
                              static_cast<float>(tonemapOperator),
                              hdrParams.saturation,
                              hdrParams.contrast,
                              hdrParams.srgbEncode ? 1.0f : 0.0f,
                              hdrParams.debugOverRange ? 1.0f : 0.0f,
                              0.0f,
                              0.0f,
                              aeParams.enabled ? 1.0f : 0.0f,
                              aeParams.key,
                              aeParams.minScale,
                              aeParams.maxScale,
                              bloomParams.enabled ? 1.0f : 0.0f,
                              bloomParams.intensity,
                              0.0f,
                              0.0f,
                              0.0f,
                              0.0f,
                              0.0f,
                              0.0f};
    cmd->SetGraphicsRoot32BitConstants(0, 20, params, 0);
    cmd->SetGraphicsRootDescriptorTable(1, hdrSRV);
    // t1：自动曝光关闭时调用方会传 hdrSRV 占位（着色器不会采样），保证表永远有有效句柄
    cmd->SetGraphicsRootDescriptorTable(2, adaptedSRV.ptr ? adaptedSRV : hdrSRV);
    // t2：Bloom 关闭时同理用占位
    cmd->SetGraphicsRootDescriptorTable(3, bloomSRV.ptr ? bloomSRV : hdrSRV);

    cmd->OMSetRenderTargets(1, &ldrRTV, FALSE, nullptr);

    // 规则 4：新分配的命令列表没有默认视口/裁剪矩形，全屏 pass 必须显式设置
    D3D12_VIEWPORT vp = {0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    D3D12_RECT scissor = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    cmd->RSSetViewports(1, &vp);
    cmd->RSSetScissorRects(1, &scissor);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    cmd->DrawInstanced(3, 1, 0, 0);
}

} // namespace DX12Engine::Renderer
