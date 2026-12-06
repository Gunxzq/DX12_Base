#include "SsrRenderer.h"

#include "Common/d3dUtil.h" // windows.h + CD3DX12 辅助
#include "Logger/Logger.h"
#include "Renderer/RHI/Command/CommandList/CommandList.h"
#include "Renderer/Utils/ShaderUtils.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include "Common/d3dx12.h"

namespace DX12Engine {
namespace Renderer {

bool SsrRenderer::Initialize() {
    if (m_initialized)
        return true;
    if (!m_device || !m_descriptorHeaps)
        return false;

    if (!CreatePipeline()) {
        Logger::Logger::GetInstance()->Error("[SsrRenderer] pipeline creation failed");
        return false;
    }

    m_initialized = true;
    Logger::Logger::GetInstance()->Info("[SsrRenderer] SSR fullscreen-quad pipeline created");
    return true;
}

void SsrRenderer::Shutdown() {
    m_pso.Reset();
    m_compositePso.Reset();
    m_mipPso.Reset();
    m_mipRootSig.Reset();
    m_rootSig.Reset();
    m_device = nullptr;
    m_descriptorHeaps = nullptr;
    m_initialized = false;
}

// ========================================================================
// 根签名 + 全屏 Quad PSO
// ========================================================================

bool SsrRenderer::CreatePipeline() {
    // ── 编译 SSR shader（vs_5_0 + ps_5_0，全屏 quad） ──
    UINT flags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
    Microsoft::WRL::ComPtr<ID3DBlob> vsBlob, psBlob, errors;
    HRESULT hr = CompileShaderFromFile(L"Shaders/SSR.hlsl", "VS", "vs_5_0", flags, vsBlob, &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA(static_cast<const char *>(errors->GetBufferPointer()));
        Logger::Logger::GetInstance()->Error("[SsrRenderer] Compile SSR.hlsl VS failed: {:#x}", (unsigned)hr);
        // HLSL 诊断必须进日志：OutputDebugStringA 只在调试器可见，engine.log 里否则只剩 HRESULT
        if (errors)
            Logger::Logger::GetInstance()->Error("[SsrRenderer] HLSL diagnostics (VS):\n{}",
                                                 static_cast<const char *>(errors->GetBufferPointer()));
        return false;
    }
    hr = CompileShaderFromFile(L"Shaders/SSR.hlsl", "PS", "ps_5_0", flags, psBlob, &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA(static_cast<const char *>(errors->GetBufferPointer()));
        Logger::Logger::GetInstance()->Error("[SsrRenderer] Compile SSR.hlsl PS failed: {:#x}", (unsigned)hr);
        if (errors)
            Logger::Logger::GetInstance()->Error("[SsrRenderer] HLSL diagnostics (PS):\n{}",
                                                 static_cast<const char *>(errors->GetBufferPointer()));
        return false;
    }

    // ── 根签名：b0 cbSSR（CBV）+ t0..t4 SRV（SSR 生成）+ t13/t14 SRV（合成输入）
    //    + t12 环境 Cubemap SRV（未命中/出屏补偿，2026-12-01） ──
    {
        CD3DX12_ROOT_PARAMETER params[9];
        params[0].InitAsConstantBufferView(0); // b0: cbSSR（CBV，SsrManager UPLOAD 缓冲）

        CD3DX12_DESCRIPTOR_RANGE ranges[8];
        ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);  // t0: G-buffer 法线
        ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1);  // t1: G-buffer 深度
        ranges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2);  // t2: G-buffer 材质（粗糙度）
        ranges[3].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3);  // t3: HZB（层级步进）
        ranges[4].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 4);  // t4: 场景颜色（反射交点采样）
        ranges[5].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 13); // t13: 合成基底（sceneColor 拷贝）
        ranges[6].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 14); // t14: 反射图（mip 链）
        ranges[7].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 12); // t12: 环境 Cubemap（补偿）

        params[1].InitAsDescriptorTable(1, &ranges[0]);
        params[2].InitAsDescriptorTable(1, &ranges[1]);
        params[3].InitAsDescriptorTable(1, &ranges[2]);
        params[4].InitAsDescriptorTable(1, &ranges[3]);
        params[5].InitAsDescriptorTable(1, &ranges[4]);
        params[6].InitAsDescriptorTable(1, &ranges[5]);
        params[7].InitAsDescriptorTable(1, &ranges[6]);
        params[8].InitAsDescriptorTable(1, &ranges[7]);

        // 静态采样器：s1 PointClamp（深度/HZB 精确采样）、s3 LinearClamp（场景颜色/反射图/Cubemap）
        CD3DX12_STATIC_SAMPLER_DESC staticSamplers[2];
        staticSamplers[0].Init(1, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                               D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
        staticSamplers[1].Init(3, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                               D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);

        CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc;
        rootSigDesc.Init(9, params, 2, staticSamplers, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);

        Microsoft::WRL::ComPtr<ID3DBlob> serialized, sigErrors;
        hr = D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &sigErrors);
        if (FAILED(hr) || !serialized) {
            if (sigErrors)
                OutputDebugStringA(static_cast<const char *>(sigErrors->GetBufferPointer()));
            Logger::Logger::GetInstance()->Error("[SsrRenderer] SerializeRootSignature failed: {:#x}", (unsigned)hr);
            return false;
        }
        hr = m_device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                           IID_PPV_ARGS(&m_rootSig));
        if (FAILED(hr))
            return false;
    }

    // ── PSO：全屏 quad，无深度/模板、CullMode=NONE（规则 5：SV_VertexID 三角形绕序逆时针） ──
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
        psoDesc.pRootSignature = m_rootSig.Get();
        psoDesc.VS = {vsBlob->GetBufferPointer(), vsBlob->GetBufferSize()};
        psoDesc.PS = {psBlob->GetBufferPointer(), psBlob->GetBufferSize()};

        psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
        psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; // 规则 5
        psoDesc.RasterizerState.DepthClipEnable = TRUE;

        psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT); // 不透明输出反射图
        psoDesc.DepthStencilState.DepthEnable = FALSE;
        psoDesc.DepthStencilState.StencilEnable = FALSE;
        psoDesc.SampleMask = UINT_MAX;
        psoDesc.SampleDesc.Count = 1; // 对齐 LightingRenderer（缺此 → #685 INVALID_SAMPLE_DESC → PSO 创建失败 → Initialize false → SSR 系统守卫拦截）
        psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        psoDesc.NumRenderTargets = 1;
        psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; // 半分辨率反射图

        hr = m_device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_pso));
        if (FAILED(hr))
            return false;
    }

    // ── 合成 PSO（2026-08-12 全场景光滑表面）：CompositePS 输出全分辨率 sceneColor ──
    {
        Microsoft::WRL::ComPtr<ID3DBlob> compositePs, compErrors;
        hr = CompileShaderFromFile(L"Shaders/SSR.hlsl", "CompositePS", "ps_5_0", flags, compositePs, &compErrors);
        if (FAILED(hr)) {
            if (compErrors)
                OutputDebugStringA(static_cast<const char *>(compErrors->GetBufferPointer()));
            Logger::Logger::GetInstance()->Error("[SsrRenderer] Compile SSR.hlsl CompositePS failed: {:#x}",
                                                 (unsigned)hr);
            if (compErrors)
                Logger::Logger::GetInstance()->Error("[SsrRenderer] HLSL diagnostics (CompositePS):\n{}",
                                                     static_cast<const char *>(compErrors->GetBufferPointer()));
            return false;
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC compDesc = {};
        compDesc.pRootSignature = m_rootSig.Get();
        compDesc.VS = {vsBlob->GetBufferPointer(), vsBlob->GetBufferSize()};
        compDesc.PS = {compositePs->GetBufferPointer(), compositePs->GetBufferSize()};

        compDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
        compDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; // 规则 5
        compDesc.RasterizerState.DepthClipEnable = TRUE;

        compDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT); // 不透明覆盖 sceneColor
        compDesc.DepthStencilState.DepthEnable = FALSE;
        compDesc.DepthStencilState.StencilEnable = FALSE;
        compDesc.SampleMask = UINT_MAX;
        compDesc.SampleDesc.Count = 1;
        compDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        compDesc.NumRenderTargets = 1;
        compDesc.RTVFormats[0] = m_sceneColorFormat; // 全分辨率 sceneColor（跟随 HDR 开关）

        hr = m_device->CreateGraphicsPipelineState(&compDesc, IID_PPV_ARGS(&m_compositePso));
        if (FAILED(hr))
            return false;
    }

    // ── mip 链降采样（SsrMip.cs.hlsl）：独立根签名 + compute PSO ──
    //  b0 root constants（srcW/srcH/dstLevel/pad）+ u0 目标 mip + u1 源 mip（规则 12：全部 Init）
    {
        Microsoft::WRL::ComPtr<ID3DBlob> mipCs, mipErrors;
        hr = CompileShaderFromFile(L"Shaders/SsrMip.cs.hlsl", "CSMain", "cs_5_1", flags, mipCs, &mipErrors);
        if (FAILED(hr)) {
            if (mipErrors)
                OutputDebugStringA(static_cast<const char *>(mipErrors->GetBufferPointer()));
            Logger::Logger::GetInstance()->Error("[SsrRenderer] Compile SsrMip.cs.hlsl failed: {:#x}", (unsigned)hr);
            if (mipErrors)
                Logger::Logger::GetInstance()->Error("[SsrRenderer] HLSL diagnostics (SsrMip):\n{}",
                                                     static_cast<const char *>(mipErrors->GetBufferPointer()));
            return false;
        }

        CD3DX12_ROOT_PARAMETER mipParams[3];
        mipParams[0].InitAsConstants(4, 0); // b0: srcW, srcH, dstLevel, pad
        CD3DX12_DESCRIPTOR_RANGE mipRanges[2];
        mipRanges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0); // u0: 目标 mip
        mipRanges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1); // u1: 源 mip
        mipParams[1].InitAsDescriptorTable(1, &mipRanges[0]);
        mipParams[2].InitAsDescriptorTable(1, &mipRanges[1]);

        CD3DX12_ROOT_SIGNATURE_DESC mipSigDesc;
        mipSigDesc.Init(3, mipParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE);

        Microsoft::WRL::ComPtr<ID3DBlob> mipSerialized, mipSigErrors;
        hr = D3D12SerializeRootSignature(&mipSigDesc, D3D_ROOT_SIGNATURE_VERSION_1, &mipSerialized, &mipSigErrors);
        if (FAILED(hr) || !mipSerialized) {
            if (mipSigErrors)
                OutputDebugStringA(static_cast<const char *>(mipSigErrors->GetBufferPointer()));
            Logger::Logger::GetInstance()->Error("[SsrRenderer] SerializeRootSignature(mip) failed: {:#x}",
                                                 (unsigned)hr);
            return false;
        }
        hr = m_device->CreateRootSignature(0, mipSerialized->GetBufferPointer(), mipSerialized->GetBufferSize(),
                                           IID_PPV_ARGS(&m_mipRootSig));
        if (FAILED(hr))
            return false;

        D3D12_COMPUTE_PIPELINE_STATE_DESC mipPsoDesc{};
        mipPsoDesc.pRootSignature = m_mipRootSig.Get();
        mipPsoDesc.CS = {mipCs->GetBufferPointer(), mipCs->GetBufferSize()};
        hr = m_device->CreateComputePipelineState(&mipPsoDesc, IID_PPV_ARGS(&m_mipPso));
        if (FAILED(hr))
            return false;
    }

    return true;
}

// ========================================================================
// SSR 执行（RenderPhase::SSR 阶段）：绑定输入 + 全屏 quad 绘制到半分辨率反射图
// ========================================================================

void SsrRenderer::Execute(Renderer::CommandList &cmd, D3D12_GPU_DESCRIPTOR_HANDLE normalSRV,
                          D3D12_GPU_DESCRIPTOR_HANDLE depthSRV, D3D12_GPU_DESCRIPTOR_HANDLE materialSRV,
                          D3D12_GPU_DESCRIPTOR_HANDLE hzbSRV, D3D12_GPU_DESCRIPTOR_HANDLE sceneColorSRV,
                          D3D12_GPU_VIRTUAL_ADDRESS cbAddr) {
    // hzbSRV：射线链 SRV（t3）。着色器仅在 gHzbMipCount > 0.5 时才采样，
    // 因此链未就绪时传空句柄也安全（不会访问未初始化描述符）。
    if (!m_initialized || normalSRV.ptr == 0 || depthSRV.ptr == 0 || materialSRV.ptr == 0 || sceneColorSRV.ptr == 0)
        return;
    if (cbAddr == 0)
        return;

    ID3D12GraphicsCommandList *native = cmd.Get();
    if (!native)
        return;

    // 描述符堆：全部输入与反射图同堆域（规则 17）
    ID3D12DescriptorHeap *heaps[] = {m_descriptorHeaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, m_heapTag)};
    if (!heaps[0])
        return;
    native->SetDescriptorHeaps(1, heaps);

    // 视口/裁剪/RTV 由 SsrManager::Execute 在调用本函数前设置（半分辨率反射图，规则 4）——
    // 本函数只负责绑定根签名/PSO/描述符与绘制。

    native->SetGraphicsRootSignature(m_rootSig.Get());
    native->SetPipelineState(m_pso.Get());

    // b0: cbSSR（CBV——SsrManager 已在 Execute 前写入 UPLOAD 缓冲，此处直接绑 GPU 地址；
    // 2026-08-12 从 root constants 改 CBV：RenderDoc 可见内容，便于核对 gScreenSize/gViewProj 值）
    native->SetGraphicsRootConstantBufferView(0, cbAddr);

    native->SetGraphicsRootDescriptorTable(1, normalSRV);
    native->SetGraphicsRootDescriptorTable(2, depthSRV);
    native->SetGraphicsRootDescriptorTable(3, materialSRV);
    // t3 射线链 SRV：仅在有效时绑定（着色器侧由 gHzbMipCount 门控是否采样）
    if (hzbSRV.ptr != 0)
        native->SetGraphicsRootDescriptorTable(4, hzbSRV);
    native->SetGraphicsRootDescriptorTable(5, sceneColorSRV);

    // 命令列表拓扑必须与 PSO PrimitiveTopologyType（TRIANGLE）匹配且不能 UNDEFINED——
    // 全屏 quad 用 4 顶点 TRIANGLESTRIP（SV_VertexID，无 IA）
    native->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    native->DrawInstanced(4, 1, 0, 0); // 全屏 quad（SV_VertexID，4 顶点 TRIANGLESTRIP）
}

// ========================================================================
// SSR 合成（2026-08-12 全场景光滑表面）：CompositePS → sceneColor（全分辨率 RTV）
// 视口/RTV 由 SsrManager::Composite 设置（sceneColor RTV + 全分辨率视口）；此处只绑绘制
// ========================================================================

void SsrRenderer::ExecuteComposite(Renderer::CommandList &cmd, D3D12_CPU_DESCRIPTOR_HANDLE sceneRTV,
                                   D3D12_GPU_DESCRIPTOR_HANDLE baseSRV, D3D12_GPU_DESCRIPTOR_HANDLE reflectionSRV,
                                   D3D12_GPU_DESCRIPTOR_HANDLE normalSRV, D3D12_GPU_DESCRIPTOR_HANDLE depthSRV,
                                   D3D12_GPU_DESCRIPTOR_HANDLE materialSRV, D3D12_GPU_DESCRIPTOR_HANDLE envMapSRV,
                                   D3D12_GPU_VIRTUAL_ADDRESS cbAddr, uint32_t screenW, uint32_t screenH) {
    if (!m_initialized || !m_compositePso || sceneRTV.ptr == 0 || baseSRV.ptr == 0 || reflectionSRV.ptr == 0 ||
        normalSRV.ptr == 0 || depthSRV.ptr == 0 || materialSRV.ptr == 0)
        return;
    if (cbAddr == 0 || screenW == 0 || screenH == 0)
        return;

    ID3D12GraphicsCommandList *native = cmd.Get();
    if (!native)
        return;

    // 描述符堆：全部输入与 sceneColor 同堆域（规则 17）
    ID3D12DescriptorHeap *heaps[] = {m_descriptorHeaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, m_heapTag)};
    if (!heaps[0])
        return;
    native->SetDescriptorHeaps(1, heaps);

    // 绑定 sceneColor RTV + 全分辨率视口
    native->OMSetRenderTargets(1, &sceneRTV, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0, 0, (float)screenW, (float)screenH, 0, 1};
    D3D12_RECT sr = {0, 0, (LONG)screenW, (LONG)screenH};
    native->RSSetViewports(1, &vp);
    native->RSSetScissorRects(1, &sr);

    native->SetGraphicsRootSignature(m_rootSig.Get());
    native->SetPipelineState(m_compositePso.Get());
    native->SetGraphicsRootConstantBufferView(0, cbAddr);

    // 合成输入：t0 法线 / t1 深度 / t2 粗糙度 / t13 基底 / t14 反射图（mip 链）/ t12 环境 Cubemap
    native->SetGraphicsRootDescriptorTable(1, normalSRV);
    native->SetGraphicsRootDescriptorTable(2, depthSRV);
    native->SetGraphicsRootDescriptorTable(3, materialSRV);
    native->SetGraphicsRootDescriptorTable(6, baseSRV);       // t13
    native->SetGraphicsRootDescriptorTable(7, reflectionSRV); // t14
    // t12 仅在有效时绑定：空句柄时 shader 侧由 gEnvEnabled=0 跳过采样（避免未初始化描述符访问）
    if (envMapSRV.ptr != 0)
        native->SetGraphicsRootDescriptorTable(8, envMapSRV);

    native->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    native->DrawInstanced(4, 1, 0, 0); // 全屏 quad
}

// ========================================================================
// mip 链生成：mip0（渲染输出）→ mip1..N-1（逐级 2×2 盒式降采样）
// 屏障：入口 COMMON→UNORDERED_ACCESS、出口 →COMMON（规则 10 对称）；级间 UAV 屏障
// ========================================================================

void SsrRenderer::GenerateMips(Renderer::CommandList &cmd, ID3D12Resource *reflectionRes,
                               const std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> &mipUAVs, uint32_t mipCount,
                               uint32_t baseWidth, uint32_t baseHeight) {
    // 守卫必须在任何屏障之前（规则 26 同源原则：早退不留半截状态）
    if (!m_initialized || !m_mipPso || !reflectionRes || mipCount < 2 || baseWidth == 0 || baseHeight == 0)
        return;
    if (mipUAVs.size() < static_cast<size_t>(mipCount))
        return;

    ID3D12GraphicsCommandList *native = cmd.Get();
    if (!native)
        return;

    ID3D12DescriptorHeap *heaps[] = {m_descriptorHeaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, m_heapTag)};
    if (!heaps[0])
        return;
    native->SetDescriptorHeaps(1, heaps);

    D3D12_RESOURCE_BARRIER mipIn = CD3DX12_RESOURCE_BARRIER::Transition(
        reflectionRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    native->ResourceBarrier(1, &mipIn);

    native->SetComputeRootSignature(m_mipRootSig.Get());
    native->SetPipelineState(m_mipPso.Get());

    for (uint32_t i = 1; i < mipCount; ++i) {
        const uint32_t srcW = MipSize(baseWidth, i - 1); // 源 = 上一级
        const uint32_t srcH = MipSize(baseHeight, i - 1);
        const uint32_t dstW = MipSize(baseWidth, i); // 目标 = 本级（floor 减半）
        const uint32_t dstH = MipSize(baseHeight, i);

        struct SsrMipConstants {
            uint32_t srcW, srcH, dstLevel, pad;
        } cbc{srcW, srcH, i, 0u};
        native->SetComputeRoot32BitConstants(0, 4, &cbc, 0);
        native->SetComputeRootDescriptorTable(1, mipUAVs[i]);     // u0 目标
        native->SetComputeRootDescriptorTable(2, mipUAVs[i - 1]); // u1 源

        native->Dispatch((dstW + 7) / 8, (dstH + 7) / 8, 1);

        // 级间 UAV 屏障：下一级读本级的写（同资源读写可见性）
        if (i + 1 < mipCount) {
            D3D12_RESOURCE_BARRIER uavBarrier = CD3DX12_RESOURCE_BARRIER::UAV(reflectionRes);
            native->ResourceBarrier(1, &uavBarrier);
        }
    }

    D3D12_RESOURCE_BARRIER mipOut = CD3DX12_RESOURCE_BARRIER::Transition(
        reflectionRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    native->ResourceBarrier(1, &mipOut);

    // 一次性诊断（2026-12-01）：确认 mip 链真的被录制。
    // 前车之鉴：UAV 数量比 mipCount 少一个时，上面的守卫恒假 → 整条链静默不生成，
    // RenderDoc 只能看到「mip1+ 全空 + SSR pass 后没有 Dispatch」，日志里却没有任何线索。
    {
        static bool s_mipLogged = false;
        if (!s_mipLogged) {
            s_mipLogged = true;
            Logger::Logger::GetInstance()->Info(
                "[SsrRenderer][Diag] mip chain recorded: levels={} {}x{} → {}x{} dispatches={}", mipCount,
                MipSize(baseWidth, 0), MipSize(baseHeight, 0), MipSize(baseWidth, mipCount - 1),
                MipSize(baseHeight, mipCount - 1), mipCount - 1);
        }
    }
}

} // namespace Renderer
} // namespace DX12Engine
