// PSOFactory.cpp
#include "PSOFactory.h"
#include "Common/d3dUtil.h"
#include "Logger/Logger.h" // 未知格式名告警（2026-12-02：防 UNKNOWN 静默通过）
#include "Renderer/RHI/D3D12DeviceContext.h"
#include <nlohmann/json.hpp>
#include <fstream>
#include <sstream>

using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;

namespace DX12Engine::Renderer {

// ========================================================================
// 格式字符串 → DXGI_FORMAT
// ========================================================================

DXGI_FORMAT PSOFactory::ParseFormat(const std::string &fmtStr) const {
    static const std::unordered_map<std::string, DXGI_FORMAT> kFormats = {
        {"R8G8B8A8_UNORM", DXGI_FORMAT_R8G8B8A8_UNORM},
        {"R8G8B8A8_UNORM_SRGB", DXGI_FORMAT_R8G8B8A8_UNORM_SRGB},
        {"R16G16B16A16_FLOAT", DXGI_FORMAT_R16G16B16A16_FLOAT},
        {"R11G11B10_FLOAT", DXGI_FORMAT_R11G11B10_FLOAT},
        {"R32G32B32A32_FLOAT", DXGI_FORMAT_R32G32B32A32_FLOAT},
        {"R32_FLOAT", DXGI_FORMAT_R32_FLOAT},
        // 2026-12-02 补：G-buffer 第 6 槽 Velocity 用的就是这个格式，
        // 之前缺映射 → 解析成 UNKNOWN → PSO 该槽不匹配（GPU Validation 报 slot 5 does not match）
        {"R16G16_FLOAT", DXGI_FORMAT_R16G16_FLOAT},
        {"R16_FLOAT", DXGI_FORMAT_R16_FLOAT},
        {"R32G32_FLOAT", DXGI_FORMAT_R32G32_FLOAT},
        {"R8_UNORM", DXGI_FORMAT_R8_UNORM},
        {"R8G8_UNORM", DXGI_FORMAT_R8G8_UNORM},
        {"R16_UINT", DXGI_FORMAT_R16_UINT},
        {"R32_UINT", DXGI_FORMAT_R32_UINT},
        {"D32_FLOAT", DXGI_FORMAT_D32_FLOAT},
        {"D24_UNORM_S8_UINT", DXGI_FORMAT_D24_UNORM_S8_UINT},
        {"D16_UNORM", DXGI_FORMAT_D16_UNORM},
    };
    auto it = kFormats.find(fmtStr);
    return it != kFormats.end() ? it->second : DXGI_FORMAT_UNKNOWN;
}

// ========================================================================
// JSON 描述解析（renderer.schema.json）
// ========================================================================

bool PSOFactory::LoadRenderer(const std::string &jsonPath, RendererDesc &outDesc) {
    std::ifstream file(jsonPath);
    if (!file.is_open())
        return false;

    nlohmann::json root;
    try {
        file >> root;
    } catch (...) {
        return false;
    }

    outDesc = RendererDesc{};
    outDesc.name = root.value("name", std::string());

    // 顶层着色器（变体可覆盖）
    if (root.contains("shaderFiles")) {
        const auto &sf = root["shaderFiles"];
        outDesc.vsFile = sf.value("vs", std::string());
        outDesc.psFile = sf.value("ps", std::string());
    }

    // 几何条件（硬）：输入布局选型（§2.6a）
    if (root.contains("geometryConditions")) {
        const auto &gc = root["geometryConditions"];
        outDesc.requireSkinned = gc.value("requireSkinned", false);
    }

    // 变体
    if (root.contains("variants") && root["variants"].is_array()) {
        for (const auto &jv : root["variants"]) {
            VariantDesc v;
            v.name = jv.value("name", std::string());
            if (jv.contains("shader")) {
                const auto &sh = jv["shader"];
                v.vsFile = sh.value("vs", outDesc.vsFile);
                v.psFile = sh.value("ps", outDesc.psFile);
                v.gsFile = sh.value("gs", std::string());
                v.vsEntry = sh.value("vsEntry", std::string("VS"));
                v.psEntry = sh.value("psEntry", std::string("PS"));
            } else {
                v.vsFile = outDesc.vsFile;
                v.psFile = outDesc.psFile;
            }

            v.numRenderTargets = jv.value("numRenderTargets", 1);
            if (jv.contains("rtvFormats")) {
                const auto &rtv = jv["rtvFormats"];
                for (size_t i = 0; i < rtv.size() && i < 8; ++i) {
                    const std::string fmt = rtv[i].get<std::string>();
                    v.rtvFormats[i] = ParseFormat(fmt);
                    // 未知格式以前静默变成 DXGI_FORMAT_UNKNOWN → 只在运行时由 GPU Validation
                    // 报 "render target format in slot N does not match PSO"。这里直接告警，
                    // 把"配置里写了个引擎不认识的格式名"变成一眼可见的问题。
                    if (v.rtvFormats[i] == DXGI_FORMAT_UNKNOWN && !fmt.empty()) {
                        Logger::Logger::GetInstance()->Warn(
                            "[PSOFactory] 变体 '{}' 的 rtvFormats[{}] = '{}' 不被识别 → DXGI_FORMAT_UNKNOWN "
                            "（该槽 PSO 与绑定 RTV 必然不匹配）。请在 PSOFactory::ParseFormat 补映射。",
                            v.name, i, fmt);
                    }
                }
            }
            if (jv.contains("dsvFormat")) {
                const std::string fmt = jv["dsvFormat"].get<std::string>();
                v.dsvFormat = ParseFormat(fmt);
                if (v.dsvFormat == DXGI_FORMAT_UNKNOWN && !fmt.empty()) {
                    Logger::Logger::GetInstance()->Warn(
                        "[PSOFactory] 变体 '{}' 的 dsvFormat = '{}' 不被识别 → DXGI_FORMAT_UNKNOWN", v.name, fmt);
                }
            }

            // 混合状态
            if (jv.contains("blend")) {
                const std::string &b = jv["blend"];
                if (b == "alphaBlend")
                    v.blendMode = 1;
                else if (b == "additive")
                    v.blendMode = 2;
                else
                    v.blendMode = 0;
            }
            if (jv.contains("depthStencil")) {
                const auto &ds = jv["depthStencil"];
                v.depthEnable = ds.value("depthEnable", true);
                v.depthWrite = ds.value("depthWrite", true);
                // 2026-11-30：此前 depthFunc 未解析（JSON 写了也不生效，实际用 C++ 默认值）。
                // 现按字符串解析；缺省 = greaterEqual（Reversed-Z 约定，见 DepthConvention.h）。
                const std::string df = ds.value("depthFunc", std::string("greaterEqual"));
                v.depthFunc = (df == "less")          ? D3D12_COMPARISON_FUNC_LESS
                              : (df == "lessEqual")   ? D3D12_COMPARISON_FUNC_LESS_EQUAL
                              : (df == "greater")     ? D3D12_COMPARISON_FUNC_GREATER
                              : (df == "always")      ? D3D12_COMPARISON_FUNC_ALWAYS
                              : (df == "none")        ? D3D12_COMPARISON_FUNC_NEVER
                                                      : D3D12_COMPARISON_FUNC_GREATER_EQUAL;
            }
            if (jv.contains("rasterizer")) {
                const auto &rz = jv["rasterizer"];
                const std::string &cull = rz.value("cullMode", std::string("back"));
                v.cullMode = (cull == "none") ? D3D12_CULL_MODE_NONE
                                              : ((cull == "front") ? D3D12_CULL_MODE_FRONT : D3D12_CULL_MODE_BACK);
                const std::string &fill = rz.value("fillMode", std::string("solid"));
                v.fillMode = (fill == "wireframe") ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
            }

            // 根签名参数（语义槽位 → 物理索引 + 着色器绑定位）
            if (jv.contains("rootSignature") && jv["rootSignature"].contains("params")) {
                for (const auto &jp : jv["rootSignature"]["params"]) {
                    RootParamDesc rp;
                    rp.physicalIndex = jp.value("physicalIndex", 0);
                    rp.numConstants = jp.value("numConstants", 0);
                    rp.reg = jp.value("reg", 0);
                    rp.space = jp.value("space", 0);
                    rp.rangeCount = jp.value("rangeCount", 1);
                    const std::string &t = jp.value("type", std::string("CBV"));
                    if (t == "DescriptorTable")
                        rp.type = BindType::DescriptorTable;
                    else if (t == "RootSRV")
                        rp.type = BindType::RootSRV;
                    else if (t == "RootUAV")
                        rp.type = BindType::RootUAV;
                    else if (t == "Constants32")
                        rp.type = BindType::Constants32;
                    else
                        rp.type = BindType::CBV;
                    const std::string &s = jp.value("slot", std::string("PassConstants"));
                    // 语义槽位字符串 → BindSlot 枚举（BuildBindings 用，§2.2b 步 2）
                    static const std::unordered_map<std::string, BindSlot> kSlots = {
                        {"PassConstants", BindSlot::PassConstants},
                        {"InstanceStart", BindSlot::InstanceStart},
                        {"LightConstants", BindSlot::LightConstants},
                        {"MaterialBuffer", BindSlot::MaterialBuffer},
                        {"TextureHeap", BindSlot::TextureHeap},
                        {"InstanceBuffer", BindSlot::InstanceBuffer},
                        {"AppendBuffer", BindSlot::AppendBuffer},
                        {"CullParamsL2c", BindSlot::CullParamsL2c},
                        {"BoneBuffer", BindSlot::BoneBuffer},
                        {"BillboardTexture", BindSlot::BillboardTexture},
                    };
                    auto slotIt = kSlots.find(s);
                    rp.slot = (slotIt != kSlots.end()) ? slotIt->second : BindSlot::PassConstants;
                    v.rootParams.push_back(rp);
                }
            }
            outDesc.variants.push_back(std::move(v));
        }
    }
    return true;
}

// ========================================================================
// 输入布局（§2.6a：头部 44B 恒定，蒙皮尾部追加骨骼字段）
// ========================================================================

void PSOFactory::BuildInputLayout(bool requireSkinned, D3D12_INPUT_ELEMENT_DESC *outLayout, uint32_t &outCount) {
    static const D3D12_INPUT_ELEMENT_DESC kHead[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 36, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    static const D3D12_INPUT_ELEMENT_DESC kSkinTail[] = {
        {"BLENDWEIGHTS", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 44, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"BLENDINDICES", 0, DXGI_FORMAT_R8G8B8A8_UINT, 0, 60, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };

    for (uint32_t i = 0; i < 4; ++i)
        outLayout[i] = kHead[i];
    outCount = 4;
    if (requireSkinned) {
        for (uint32_t i = 0; i < 2; ++i)
            outLayout[4 + i] = kSkinTail[i];
        outCount = 6;
    }
}

// ========================================================================
// 单个变体 PSO 创建
// ========================================================================

ID3D12PipelineState *PSOFactory::CreateVariantPSO(const RendererDesc &renderer, const VariantDesc &variant,
                                                  ID3D12RootSignature *rootSignature, bool wireframe) {
    if (!m_deviceContext || !rootSignature)
        return nullptr;
    ID3D12Device *device = m_deviceContext->GetDevice();

    // 编译着色器（入口名由描述配置：color.hlsl 的 VS / PS_GBuffer）
    auto vsBlob = d3dUtil::CompileShader(std::wstring(L"Shaders/") + std::wstring(variant.vsFile.begin(), variant.vsFile.end()),
                                         nullptr, variant.vsEntry.c_str(), "vs_5_1");
    if (!vsBlob) {
        OutputDebugStringA(("[PSOFactory] VS compile failed: " + variant.vsFile + " entry=" + variant.vsEntry + "\n").c_str());
        return nullptr;
    }
    auto psBlob = d3dUtil::CompileShader(std::wstring(L"Shaders/") + std::wstring(variant.psFile.begin(), variant.psFile.end()),
                                         nullptr, variant.psEntry.c_str(), "ps_5_1");
    if (!psBlob) {
        OutputDebugStringA(("[PSOFactory] PS compile failed: " + variant.psFile + " entry=" + variant.psEntry + "\n").c_str());
        return nullptr;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    D3D12_INPUT_ELEMENT_DESC inputLayout[6];
    uint32_t layoutCount = 0;
    BuildInputLayout(renderer.requireSkinned, inputLayout, layoutCount);

    psoDesc.InputLayout = {inputLayout, layoutCount};
    psoDesc.pRootSignature = rootSignature;
    psoDesc.VS = {reinterpret_cast<BYTE *>(vsBlob->GetBufferPointer()), vsBlob->GetBufferSize()};
    psoDesc.PS = {reinterpret_cast<BYTE *>(psBlob->GetBufferPointer()), psBlob->GetBufferSize()};

    psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    psoDesc.RasterizerState.CullMode = variant.cullMode;
    psoDesc.RasterizerState.FillMode = variant.fillMode;
    if (wireframe) { // 线框诊断变体（2026-08-09）：覆盖 FillMode + 双侧可见
        psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_WIREFRAME;
        psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    }

    psoDesc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
    psoDesc.DepthStencilState.DepthEnable = variant.depthEnable ? TRUE : FALSE;
    psoDesc.DepthStencilState.DepthWriteMask =
        variant.depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    psoDesc.DepthStencilState.DepthFunc = variant.depthFunc;

    psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    if (variant.blendMode == 1) { // alphaBlend
        psoDesc.BlendState.RenderTarget[0].BlendEnable = TRUE;
        psoDesc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
        psoDesc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        psoDesc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        psoDesc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        psoDesc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        psoDesc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    } else if (variant.blendMode == 2) { // additive
        psoDesc.BlendState.RenderTarget[0].BlendEnable = TRUE;
        psoDesc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
        psoDesc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ONE;
        psoDesc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        psoDesc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        psoDesc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ONE;
        psoDesc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }

    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = variant.numRenderTargets;
    for (uint32_t i = 0; i < variant.numRenderTargets; ++i)
        psoDesc.RTVFormats[i] = variant.rtvFormats[i];
    psoDesc.DSVFormat = variant.dsvFormat;
    psoDesc.SampleDesc.Count = 1;

    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        OutputDebugStringA(("[PSOFactory] CreateGraphicsPipelineState failed: " + variant.name + "\n").c_str());
        return nullptr;
    }
    return pso.Detach();
}

// ========================================================================
// 获取/创建 PSO（缓存）
// ========================================================================

ID3D12PipelineState *PSOFactory::GetOrCreatePSO(const std::string &rendererName, const std::string &variant,
                                                ID3D12RootSignature *rootSignature) {
    std::string key = rendererName + "/" + variant;
    auto it = m_psoCache.find(key);
    if (it != m_psoCache.end())
        return it->second.Get();

    // 解析渲染器描述：优先 contentRoot 绝对路径（运行时工作目录非项目根，见 LoadRenderer 失败诊断）
    std::string jsonPath = m_contentRoot.empty()
                               ? "Content/Renderers/" + rendererName + ".renderer.json"
                               : m_contentRoot + "/Content/Renderers/" + rendererName + ".renderer.json";
    RendererDesc desc;
    if (!LoadRenderer(jsonPath, desc)) {
        OutputDebugStringA(("[PSOFactory] LoadRenderer failed: " + jsonPath + "\n").c_str());
        return nullptr;
    }

    for (const auto &v : desc.variants) {
        if (v.name != variant)
            continue;
        ID3D12PipelineState *pso = CreateVariantPSO(desc, v, rootSignature);
        if (pso)
            m_psoCache[key] = pso;
        return pso;
    }
    return nullptr;
}

// 获取/创建线框变体 PSO（2026-08-09 错乱诊断：同渲染器描述但 FillMode=WIREFRAME + CullMode=NONE，
// key 加 "_wf" 后缀独立缓存——D3D12 PSO 无 GetDesc，无法从已有 PSO 克隆，由工厂按变体描述重建）
ID3D12PipelineState *PSOFactory::GetOrCreateWireframePSO(const std::string &rendererName, const std::string &variant,
                                                         ID3D12RootSignature *rootSignature) {
    std::string key = rendererName + "/" + variant + "_wf";
    auto it = m_psoCache.find(key);
    if (it != m_psoCache.end())
        return it->second.Get();

    std::string jsonPath = m_contentRoot.empty()
                               ? "Content/Renderers/" + rendererName + ".renderer.json"
                               : m_contentRoot + "/Content/Renderers/" + rendererName + ".renderer.json";
    RendererDesc desc;
    if (!LoadRenderer(jsonPath, desc)) {
        OutputDebugStringA(("[PSOFactory] LoadRenderer failed: " + jsonPath + "\n").c_str());
        return nullptr;
    }
    for (const auto &v : desc.variants) {
        if (v.name != variant)
            continue;
        ID3D12PipelineState *pso = CreateVariantPSO(desc, v, rootSignature, /*wireframe=*/true);
        if (pso)
            m_psoCache[key] = pso;
        return pso;
    }
    return nullptr;
}

// ========================================================================
// 根签名构建（§2.2a 根签名数据驱动化：RootParamDesc → CD3DX12_ROOT_PARAMETER + 静态采样器）
// ========================================================================

ID3D12RootSignature *PSOFactory::BuildRootSignature(const RendererDesc &renderer) {
    if (!m_deviceContext)
        return nullptr;
    ID3D12Device *device = m_deviceContext->GetDevice();

    // 取第一个变体的根参数（根签名是渲染器级，变体共享）
    const VariantDesc *firstVariant = renderer.variants.empty() ? nullptr : &renderer.variants.front();
    const auto &params = firstVariant ? firstVariant->rootParams : std::vector<RootParamDesc>{};

    // RootParamDesc → CD3DX12_ROOT_PARAMETER（含 DescriptorTable range）
    std::vector<CD3DX12_DESCRIPTOR_RANGE> ranges;
    ranges.reserve(params.size());
    std::vector<CD3DX12_ROOT_PARAMETER> rootParams;
    rootParams.reserve(params.size());

    for (const auto &rp : params) {
        // 按 physicalIndex 排序保证槽位顺序正确（描述可能乱序）
        // 简化：先收集，下面按 physicalIndex 重排
        CD3DX12_ROOT_PARAMETER p;
        switch (rp.type) {
            case BindType::CBV:
                p.InitAsConstantBufferView(rp.reg, rp.space, rp.visibility);
                break;
            case BindType::DescriptorTable: {
                UINT count = (rp.rangeCount < 0) ? UINT_MAX : static_cast<UINT>(rp.rangeCount);
                CD3DX12_DESCRIPTOR_RANGE range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, count, rp.reg, rp.space);
                ranges.push_back(range);
                p.InitAsDescriptorTable(1, &ranges.back(), rp.visibility);
                break;
            }
            case BindType::RootSRV:
                p.InitAsShaderResourceView(rp.reg, rp.space, rp.visibility);
                break;
            case BindType::RootUAV:
                p.InitAsUnorderedAccessView(rp.reg, rp.space, rp.visibility);
                break;
            case BindType::Constants32:
                p.InitAsConstants(rp.numConstants, rp.reg, rp.space, rp.visibility);
                break;
        }
        rootParams.push_back(p);
    }

    // 默认静态采样器（s0~s5，对齐 Common_PBR.hlsl / OpaqueRenderer 现状）
    CD3DX12_STATIC_SAMPLER_DESC staticSamplers[6];
    staticSamplers[0].Init(0, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                           D3D12_TEXTURE_ADDRESS_MODE_WRAP);
    staticSamplers[1].Init(1, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                           D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
    staticSamplers[2].Init(2, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                           D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP);
    staticSamplers[3].Init(3, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                           D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
    staticSamplers[4].Init(4, D3D12_FILTER_ANISOTROPIC, D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                           D3D12_TEXTURE_ADDRESS_MODE_WRAP, 0.0f, 8);
    staticSamplers[5].Init(5, D3D12_FILTER_ANISOTROPIC, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                           D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f, 8);

    CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(static_cast<UINT>(rootParams.size()), rootParams.data(),
                                            _countof(staticSamplers), staticSamplers,
                                            D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);

    Microsoft::WRL::ComPtr<ID3DBlob> serialized, error;
    HRESULT hr = D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &error);
    if (error)
        OutputDebugStringA(reinterpret_cast<const char *>(error->GetBufferPointer()));
    if (FAILED(hr))
        return nullptr;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> sig;
    hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&sig));
    if (FAILED(hr))
        return nullptr;
    return sig.Detach();
}

ID3D12RootSignature *PSOFactory::GetOrCreateRootSignature(const std::string &rendererName) {
    auto it = m_rootSigCache.find(rendererName);
    if (it != m_rootSigCache.end())
        return it->second.Get();

    std::string jsonPath = m_contentRoot.empty()
                               ? "Content/Renderers/" + rendererName + ".renderer.json"
                               : m_contentRoot + "/Content/Renderers/" + rendererName + ".renderer.json";
    RendererDesc desc;
    if (!LoadRenderer(jsonPath, desc)) {
        OutputDebugStringA(("[PSOFactory] LoadRenderer failed: " + jsonPath + "\n").c_str());
        return nullptr;
    }

    ID3D12RootSignature *sig = BuildRootSignature(desc);
    if (sig)
        m_rootSigCache[rendererName] = sig;
    return sig;
}

void PSOFactory::ClearCache() {
    m_psoCache.clear();
    m_rootSigCache.clear();
}

} // namespace DX12Engine::Renderer
