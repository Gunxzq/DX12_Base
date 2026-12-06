#include "RainRenderer.h"
#include "Logger/Logger.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Utils/ShaderUtils.h" // CompileShaderFromFile（命名空间 DX12Engine::Renderer）
#include <random>

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;

namespace DX12Engine::Renderer {

namespace {

// 与 Rain.hlsl 的 cbuffer RainParams 逐字段对应（128B，16B 对齐）
struct RainConstants {
    DirectX::XMFLOAT4X4 ViewProj; // 64B（row_major，规则 13）
    DirectX::XMFLOAT4 BoxCenter;  // xyz 盒中心；w 水平半宽
    DirectX::XMFLOAT4 Motion;     // x 下落速度；y 盒高；z 风倾角；w 时间
    DirectX::XMFLOAT4 Shape;      // x 长度；y 宽度；z 不透明度；w 长度随机上限
    DirectX::XMFLOAT4 Viewport;   // x 1/宽；y 1/高；z NDC 淡出范围；w 启用
    DirectX::XMFLOAT4 LensParams; // 镜头水滴：x 预留；y 尺寸(NDC 半径)；z 不透明度；w 启用
};
static_assert(sizeof(RainConstants) % 16 == 0, "RainConstants 必须 16B 对齐（HLSL cbuffer）");

// 与 Rain.hlsl 的 RainInstance 对应（32B）
struct RainInstanceData {
    DirectX::XMFLOAT4 SeedPos; // xyz 盒内归一化位置；w 相位
    DirectX::XMFLOAT4 Params;  // x 速度倍率；y 长度倍率；z 宽度倍率；w 随机亮度
};
static_assert(sizeof(RainInstanceData) == 32, "RainInstanceData 必须 32B（HLSL StructuredBuffer 步长）");

constexpr uint32_t kMaxRainInstances = 12288; // 每实例 4 顶点 → 24.5k 三角形，overdraw 是主要成本

} // namespace

void RainRenderer::SetDeviceContext(D3D12DeviceContext *context) { m_context = context; }

void RainRenderer::Initialize() {
    if (!m_context) {
        Logger::Logger::GetInstance()->Error("[RainRenderer] 未设置 DeviceContext，初始化中止");
        return;
    }

    LoadShaders();
    if (!m_vsBlob || !m_psBlob) {
        Logger::Logger::GetInstance()->Error("[RainRenderer] 着色器编译失败 → 雨效不可用");
        return;
    }

    CreateRootSignature();
    CreatePSO();
    m_instanceCount = CreateInstanceBuffer() ? kMaxRainInstances : 0;
    CreateParamBuffer();

    Logger::Logger::GetInstance()->Info("[RainRenderer] initialized（instances={}，程序化雨丝，无纹理依赖）",
                                        m_instanceCount);
}

void RainRenderer::OnResize(uint32_t width, uint32_t height) {
    m_viewportWidth = width;
    m_viewportHeight = height;
}

void RainRenderer::Update(float deltaTime) {
    if (m_params.enabled)
        m_time += deltaTime;
}

void RainRenderer::LoadShaders() {
    UINT compileFlags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
    compileFlags |= D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES;

    Microsoft::WRL::ComPtr<ID3DBlob> errors = nullptr;
    HRESULT hr = CompileShaderFromFile(L"Shaders/Rain.hlsl", "VS", "vs_5_1", compileFlags, m_vsBlob, &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        Logger::Logger::GetInstance()->Error("[RainRenderer] VS 编译失败");
        m_vsBlob = nullptr;
        return;
    }

    errors = nullptr;
    hr = CompileShaderFromFile(L"Shaders/Rain.hlsl", "PS", "ps_5_1", compileFlags, m_psBlob, &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        Logger::Logger::GetInstance()->Error("[RainRenderer] PS 编译失败");
        m_psBlob = nullptr;
        return;
    }

    // 镜头水滴（可选增强）：编译失败只禁用该效果，不影响雨丝
    errors = nullptr;
    hr = CompileShaderFromFile(L"Shaders/Rain.hlsl", "LensDropVS", "vs_5_1", compileFlags, m_lensVsBlob, &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        Logger::Logger::GetInstance()->Warn("[RainRenderer] LensDropVS 编译失败 → 关闭镜头水滴");
        m_lensVsBlob = nullptr;
    }
    errors = nullptr;
    hr = CompileShaderFromFile(L"Shaders/Rain.hlsl", "LensDropPS", "ps_5_1", compileFlags, m_lensPsBlob, &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        Logger::Logger::GetInstance()->Warn("[RainRenderer] LensDropPS 编译失败 → 关闭镜头水滴");
        m_lensPsBlob = nullptr;
    }

    // 湿镜头暗角（可选增强）：失败只禁用该项
    errors = nullptr;
    hr = CompileShaderFromFile(L"Shaders/Rain.hlsl", "LensVignetteVS", "vs_5_1", compileFlags, m_vignetteVsBlob,
                               &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        Logger::Logger::GetInstance()->Warn("[RainRenderer] LensVignetteVS 编译失败 → 关闭湿镜头暗角");
        m_vignetteVsBlob = nullptr;
    }
    errors = nullptr;
    hr = CompileShaderFromFile(L"Shaders/Rain.hlsl", "LensVignettePS", "ps_5_1", compileFlags, m_vignettePsBlob,
                               &errors);
    if (FAILED(hr)) {
        if (errors)
            OutputDebugStringA(reinterpret_cast<const char *>(errors->GetBufferPointer()));
        Logger::Logger::GetInstance()->Warn("[RainRenderer] LensVignettePS 编译失败 → 关闭湿镜头暗角");
        m_vignettePsBlob = nullptr;
    }
}

void RainRenderer::CreateRootSignature() {
    auto *device = m_context->GetDevice();

    // slot 0: b0 RainParams（ALL）
    // slot 1: t0 RainInstances（根 SRV，VERTEX）
    // slot 2: t1 场景深度（描述符表，PIXEL）
    // slot 3: b3 cbFog（PIXEL，复用 Fog.hlsl）
    CD3DX12_ROOT_PARAMETER params[4];
    params[0].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_ALL);
    params[1].InitAsShaderResourceView(0, 0, D3D12_SHADER_VISIBILITY_VERTEX);
    CD3DX12_DESCRIPTOR_RANGE depthRange;
    depthRange.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND);
    params[2].InitAsDescriptorTable(1, &depthRange, D3D12_SHADER_VISIBILITY_PIXEL);
    params[3].InitAsConstantBufferView(3, 0, D3D12_SHADER_VISIBILITY_PIXEL);

    // 静态采样器 s0 = PointClamp（Rain.hlsl 的 gRainPointClamp；规则 6：必须声明，否则 PSO 创建失败）
    CD3DX12_STATIC_SAMPLER_DESC staticSamplers[1];
    staticSamplers[0].Init(0, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                           D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);

    CD3DX12_ROOT_SIGNATURE_DESC desc(4, params, 1, staticSamplers,
                                     D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
    Microsoft::WRL::ComPtr<ID3DBlob> serialized, errorBlob;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errorBlob);
    if (FAILED(hr)) {
        if (errorBlob)
            OutputDebugStringA(reinterpret_cast<const char *>(errorBlob->GetBufferPointer()));
        Logger::Logger::GetInstance()->Error("[RainRenderer] 根签名序列化失败");
        return;
    }
    hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                     IID_PPV_ARGS(&m_rootSignature));
    if (FAILED(hr))
        Logger::Logger::GetInstance()->Error("[RainRenderer] 根签名创建失败: hr=0x{:08X}", static_cast<unsigned>(hr));
}

void RainRenderer::CreatePSO() {
    if (!m_rootSignature || !m_vsBlob || !m_psBlob) {
        Logger::Logger::GetInstance()->Error("[RainRenderer] PSO 前置缺失（根签名或着色器）");
        return;
    }
    auto *device = m_context->GetDevice();

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso = {};
    pso.pRootSignature = m_rootSignature.Get();
    pso.VS = {reinterpret_cast<BYTE *>(m_vsBlob->GetBufferPointer()), m_vsBlob->GetBufferSize()};
    pso.PS = {reinterpret_cast<BYTE *>(m_psBlob->GetBufferPointer()), m_psBlob->GetBufferSize()};
    pso.InputLayout = {nullptr, 0}; // 顶点由 SV_VertexID 生成，无 input layout
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.SampleMask = UINT_MAX;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = m_context->GetSceneColorFormat(); // HDR 场景色
    pso.DSVFormat = m_context->GetDepthStencilFormat();   // 必须与主深度一致（规则 16）

    // 光栅化：雨丝是双面薄片，绕序不重要 → 不剔除
    pso.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;

    // 深度：测试开（被建筑遮挡）、写关（半透明不污染深度）；**反向 Z → GREATER_EQUAL**
    pso.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;

    // 混合：标准 alpha 混合（与水 pass 同款）
    pso.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    pso.BlendState.RenderTarget[0].BlendEnable = TRUE;
    pso.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
    pso.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    pso.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    pso.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
    pso.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
    pso.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;

    pso.SampleDesc.Count = 1;
    pso.SampleDesc.Quality = 0;

    HRESULT hr = device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m_pso));
    if (FAILED(hr))
        Logger::Logger::GetInstance()->Error("[RainRenderer] PSO 创建失败: hr=0x{:08X}", static_cast<unsigned>(hr));

    // 镜头水滴：同一根签名/常量，仅把深度测试关掉（屏幕叠加），混合沿用主 PSO 的 alpha 混合
    if (m_lensVsBlob && m_lensPsBlob) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC lensPso = pso;
        lensPso.VS = {reinterpret_cast<BYTE *>(m_lensVsBlob->GetBufferPointer()), m_lensVsBlob->GetBufferSize()};
        lensPso.PS = {reinterpret_cast<BYTE *>(m_lensPsBlob->GetBufferPointer()), m_lensPsBlob->GetBufferSize()};
        lensPso.DepthStencilState.DepthEnable = FALSE;
        lensPso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        HRESULT lensHr = device->CreateGraphicsPipelineState(&lensPso, IID_PPV_ARGS(&m_lensPso));
        if (FAILED(lensHr))
            Logger::Logger::GetInstance()->Warn("[RainRenderer] 镜头水滴 PSO 创建失败: hr=0x{:08X}",
                                               static_cast<unsigned>(lensHr));
    }

    // 湿镜头暗角：全屏 quad，同样关深度测试（屏幕叠加）
    if (m_vignetteVsBlob && m_vignettePsBlob) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC vigPso = pso;
        vigPso.VS = {reinterpret_cast<BYTE *>(m_vignetteVsBlob->GetBufferPointer()),
                     m_vignetteVsBlob->GetBufferSize()};
        vigPso.PS = {reinterpret_cast<BYTE *>(m_vignettePsBlob->GetBufferPointer()),
                     m_vignettePsBlob->GetBufferSize()};
        vigPso.DepthStencilState.DepthEnable = FALSE;
        vigPso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        HRESULT vigHr = device->CreateGraphicsPipelineState(&vigPso, IID_PPV_ARGS(&m_vignettePso));
        if (FAILED(vigHr))
            Logger::Logger::GetInstance()->Warn("[RainRenderer] 湿镜头暗角 PSO 创建失败: hr=0x{:08X}",
                                               static_cast<unsigned>(vigHr));
    }
}

bool RainRenderer::CreateInstanceBuffer() {
    auto *device = m_context->GetDevice();
    auto &gpuMgr = GpuResourceManager::GetInstance();

    const uint32_t bytes = kMaxRainInstances * static_cast<uint32_t>(sizeof(RainInstanceData));
    m_instanceBuffer =
        gpuMgr.CreateBuffer(device, bytes, L"RainRenderer_Instances", D3D12_HEAP_TYPE_UPLOAD,
                            D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!m_instanceBuffer.IsValid()) {
        Logger::Logger::GetInstance()->Error("[RainRenderer] 实例缓冲创建失败（{}B）", bytes);
        return false;
    }

    ID3D12Resource *res = gpuMgr.GetResource(m_instanceBuffer);
    if (!res)
        return false;

    RainInstanceData *mapped = nullptr;
    if (FAILED(res->Map(0, nullptr, reinterpret_cast<void **>(&mapped))) || !mapped) {
        Logger::Logger::GetInstance()->Error("[RainRenderer] 实例缓冲 Map 失败");
        return false;
    }

    // 种子只生成一次：位置在盒内均匀分布，速度/长度/宽度有小幅随机，相位用于打破竖直整齐感
    std::mt19937 rng(20261203u);
    std::uniform_real_distribution<float> uni(0.0f, 1.0f);
    for (uint32_t i = 0; i < kMaxRainInstances; ++i) {
        mapped[i].SeedPos = {uni(rng), uni(rng), uni(rng), uni(rng)};
        mapped[i].Params = {0.75f + uni(rng) * 0.5f,   // 速度倍率
                            0.7f + uni(rng) * 0.6f,    // 长度倍率
                            0.6f + uni(rng) * 0.8f,    // 宽度倍率
                            uni(rng)};                 // 随机亮度
    }
    res->Unmap(0, nullptr);

    m_instanceBufferAddress = res->GetGPUVirtualAddress();
    return m_instanceBufferAddress != 0;
}

bool RainRenderer::CreateParamBuffer() {
    auto *device = m_context->GetDevice();
    auto &gpuMgr = GpuResourceManager::GetInstance();

    m_paramBuffer = gpuMgr.CreateBuffer(device, sizeof(RainConstants), L"RainRenderer_Params",
                                       D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!m_paramBuffer.IsValid()) {
        Logger::Logger::GetInstance()->Error("[RainRenderer] 参数缓冲创建失败");
        return false;
    }
    ID3D12Resource *res = gpuMgr.GetResource(m_paramBuffer);
    if (!res || FAILED(res->Map(0, nullptr, &m_paramMapped)) || !m_paramMapped) {
        Logger::Logger::GetInstance()->Error("[RainRenderer] 参数缓冲 Map 失败");
        return false;
    }
    m_paramAddress = res->GetGPUVirtualAddress();
    return m_paramAddress != 0;
}

void RainRenderer::BeginFrame(CommandList &cmdList, const DirectX::XMMATRIX &viewProj,
                              D3D12_GPU_DESCRIPTOR_HANDLE depthSRV, D3D12_GPU_VIRTUAL_ADDRESS fogCBAddress) {
    if (!IsReady() || !m_paramMapped || !m_params.enabled)
        return;

    RainConstants c{};
    DirectX::XMStoreFloat4x4(reinterpret_cast<DirectX::XMFLOAT4X4 *>(&c.ViewProj), viewProj);
    // 盒中心跟随相机（抬高半盒，让雨丝从相机上方落下）
    c.BoxCenter = {m_cameraPos.x, m_cameraPos.y + m_params.boxHeight * 0.25f, m_cameraPos.z,
                   m_params.boxHalfWidth};
    c.Motion = {m_params.fallSpeed, m_params.boxHeight, m_params.windAngle, m_time};
    c.Shape = {m_params.streakLength, m_params.streakWidth, m_params.opacity, 1.6f};
    c.Viewport = {m_viewportWidth > 0 ? 1.0f / static_cast<float>(m_viewportWidth) : 0.0f,
                  m_viewportHeight > 0 ? 1.0f / static_cast<float>(m_viewportHeight) : 0.0f,
                  m_params.fadeNDC, 1.0f};
    // 镜头水滴：x = 湿镜头暗角强度；y 尺寸；z 不透明度；w 启用
    c.LensParams = {m_lens.vignette, m_lens.size, m_lens.opacity,
                    (m_lens.enabled && m_lens.count > 0) ? 1.0f : 0.0f};
    memcpy(m_paramMapped, &c, sizeof(c));

    cmdList.Get()->SetPipelineState(m_pso.Get());
    cmdList.Get()->SetGraphicsRootSignature(m_rootSignature.Get());
    cmdList.Get()->SetGraphicsRootConstantBufferView(0, m_paramAddress);
    cmdList.Get()->SetGraphicsRootShaderResourceView(1, m_instanceBufferAddress);
    if (depthSRV.ptr != 0)
        cmdList.Get()->SetGraphicsRootDescriptorTable(2, depthSRV);
    cmdList.Get()->SetGraphicsRootConstantBufferView(3, fogCBAddress);
}

void RainRenderer::Draw(CommandList &cmdList) {
    if (!IsReady() || !m_params.enabled || m_instanceCount == 0)
        return;
    const float ratio = m_params.intensity <= 0.0f ? 0.0f : (m_params.intensity > 1.0f ? 1.0f : m_params.intensity);
    const uint32_t count = static_cast<uint32_t>(static_cast<float>(m_instanceCount) * ratio);
    if (count == 0)
        return;
    // 4 顶点 → TRIANGLESTRIP 四边形；顶点位置由 SV_VertexID 生成，无 VB/IB
    // 2026-12-03 修复（#219 COMMAND_LIST_DRAW_INVALID_PRIMITIVETOPOLOGY）：拓扑是**命令列表状态**，
    //   本渲染器此前依赖"上一条命令遗留的拓扑"（常被 SSR/Lighting 设为 TRIANGLESTRIP），
    //   一旦新命令列表/前置阶段没设过就报 D3D_PRIMITIVE_TOPOLOGY_UNDEFINED → 必须显式设置。
    cmdList.Get()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    cmdList.Get()->DrawInstanced(4, count, 0, 0);
}

void RainRenderer::DrawLensDrops(CommandList &cmdList) {
    // 镜头水滴：屏幕空间实例化贴片（每滴 4 顶点、位置由 hash 生成、无实例缓冲）。
    //   与雨丝同一个 pass / 同一根签名，只切 PSO；不读场景色 → 不需要拷贝 RT。
    if (!IsReady() || !m_lensPso || !m_params.enabled || !m_lens.enabled || m_lens.count == 0)
        return;
    cmdList.Get()->SetPipelineState(m_lensPso.Get());
    // 拓扑是命令列表状态：4 顶点四边形（SV_VertexID 生成）必须显式设 TRIANGLESTRIP
    cmdList.Get()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    // count 在数据侧是 int（<=0 表示关闭）→ 绘制实例数必须是无符号且非负
    const UINT dropCount = static_cast<UINT>(m_lens.count > 0 ? m_lens.count : 0);
    cmdList.Get()->DrawInstanced(4, dropCount, 0, 0);
}

void RainRenderer::DrawWetLensOverlay(CommandList &cmdList) {
    // 湿镜头暗角/通光下降：全屏 quad（4 顶点），强度走 LensParams.x；与雨丝同 pass、只切 PSO。
    if (!IsReady() || !m_vignettePso || !m_params.enabled)
        return;
    if (m_lens.vignette <= 0.001f)
        return;
    cmdList.Get()->SetPipelineState(m_vignettePso.Get());
    // 同上：全屏 quad 的 4 顶点 → TRIANGLESTRIP（不依赖上一条命令遗留的拓扑）
    cmdList.Get()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    cmdList.Get()->DrawInstanced(4, 1, 0, 0);
}

void RainRenderer::EndFrame() {}

} // namespace DX12Engine::Renderer
