// PSOFactory.h
#pragma once

#include "Renderer/PipelineLayer/BindSlot.h"
#include <d3d12.h>
#include <string>
#include <unordered_map>
#include <vector>
#include <wrl/client.h>

namespace DX12Engine::Renderer {

class D3D12DeviceContext;

// ========================================================================
// PSO 工厂 — renderer.schema.json 描述 → PSO 集合缓存
//
// 设计来源：RendererDataDriven.md §2.1（渲染器差异 = PSO 集合）、§6.2 Step 4（L2 试点）
//
// 职责：
//   - LoadRenderer：解析 renderer.schema.json 描述 → RendererDesc 结构
//   - GetOrCreatePSO：描述 → 着色器编译（d3dUtil::CompileShader）+ D3D12_GRAPHICS_PIPELINE_STATE_DESC
//     → CreateGraphicsPipelineState → 缓存（rendererName+variant 键）
//   - 输入布局按 geometryConditions.requireSkinned 选择（§2.6a 顶点布局统一：
//     头部 44B 恒定，蒙皮仅尾部追加骨骼字段）
//
// 注意：RootParamDesc 定义于 BindSlot.h（§2.2 静态根参数描述，含 visibility），此处复用
// ========================================================================

// 着色器变体描述（PSO 集合成员，§2.1）
struct VariantDesc {
    std::string name;          // 变体名（gbuffer/shadow/...）
    std::string vsFile;        // 顶点着色器（相对 Shaders/）
    std::string psFile;        // 像素着色器
    std::string gsFile;        // 几何着色器（可选）
    std::string vsEntry = "VS"; // 顶点入口名（color.hlsl 的 "VS"）
    std::string psEntry = "PS"; // 像素入口名（color.hlsl 的 "PS_GBuffer"）

    uint32_t numRenderTargets = 1;
    DXGI_FORMAT rtvFormats[8] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN,
                                 DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;

    // 混合：0=opaque 1=alphaBlend 2=additive
    uint32_t blendMode = 0;
    bool depthEnable = true;
    bool depthWrite = true;
    D3D12_COMPARISON_FUNC depthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    D3D12_CULL_MODE cullMode = D3D12_CULL_MODE_BACK;
    D3D12_FILL_MODE fillMode = D3D12_FILL_MODE_SOLID;

    std::vector<RootParamDesc> rootParams; // 根签名槽位映射
};

// 渲染器描述（对应 renderer.schema.json）
struct RendererDesc {
    std::string name;               // 渲染器名（opaque/skinned/...）
    std::string vsFile;             // 顶层着色器（变体可覆盖）
    std::string psFile;
    bool requireSkinned = false;    // 几何条件（硬）：输入布局选型
    std::vector<VariantDesc> variants;
};

// ========================================================================
// PSO 工厂
// ========================================================================

class PSOFactory {
public:
    PSOFactory() = default;
    ~PSOFactory() = default;

    PSOFactory(const PSOFactory &) = delete;
    PSOFactory &operator=(const PSOFactory &) = delete;

    /// 绑定设备上下文（Initialize 前调用）
    void SetDeviceContext(D3D12DeviceContext *ctx) { m_deviceContext = ctx; }

    /// 设置项目根目录（资源相对路径解析，如 "D:/project/DX12_Base"）。
    /// 描述文件约定位于 {contentRoot}/Content/Renderers/{name}.renderer.json
    void SetContentRoot(const std::string &root) { m_contentRoot = root; }

    /// 获取项目根目录（供调用方拼接描述文件路径，如 RendererManager）
    const std::string &GetContentRoot() const { return m_contentRoot; }

    /// 解析 renderer.schema.json 描述文件（支持绝对路径或相对项目根）
    /// @param jsonPath 描述文件路径
    /// @param outDesc 输出解析结果
    /// @return 解析成功
    bool LoadRenderer(const std::string &jsonPath, RendererDesc &outDesc);

    /// 获取/创建 PSO（rendererName + variant 键缓存）
    /// @return 缓存的 PSO 指针；失败返回 nullptr
    ID3D12PipelineState *GetOrCreatePSO(const std::string &rendererName, const std::string &variant,
                                        ID3D12RootSignature *rootSignature);

    /// 获取/创建线框变体 PSO（2026-08-09 错乱诊断：同渲染器描述但 FillMode=WIREFRAME + CullMode=NONE。
    /// D3D12 ID3D12PipelineState 无 GetDesc（D3D11 才有），无法克隆——由工厂按变体描述重建线框变体，
    /// key 加 "_wf" 后缀独立缓存）
    /// @return 缓存的线框 PSO 指针；失败返回 nullptr
    ID3D12PipelineState *GetOrCreateWireframePSO(const std::string &rendererName, const std::string &variant,
                                                 ID3D12RootSignature *rootSignature);

    /// 获取/创建根签名（rendererName 键缓存；§2.2a 根签名数据驱动化）
    /// 从描述 JSON 的 rootSignature.params（RootParamDesc）构建，含默认静态采样器
    /// @return 缓存的根签名指针；失败返回 nullptr
    ID3D12RootSignature *GetOrCreateRootSignature(const std::string &rendererName);

    /// 清空缓存（热重载/场景切换时）
    void ClearCache();

private:
    // JSON 辅助
    DXGI_FORMAT ParseFormat(const std::string &fmtStr) const;

    // 创建单个变体 PSO（wireframe=true 时覆盖 FillMode=WIREFRAME + CullMode=NONE，线框诊断变体）
    ID3D12PipelineState *CreateVariantPSO(const RendererDesc &renderer, const VariantDesc &variant,
                                          ID3D12RootSignature *rootSignature, bool wireframe = false);

    // 从描述参数构建根签名（§2.2a：RootParamDesc → CD3DX12_ROOT_PARAMETER + 静态采样器）
    ID3D12RootSignature *BuildRootSignature(const RendererDesc &renderer);

    // 输入布局（§2.6a：静态 4 元素 / 蒙皮 6 元素）
    void BuildInputLayout(bool requireSkinned, D3D12_INPUT_ELEMENT_DESC *outLayout, uint32_t &outCount);

    D3D12DeviceContext *m_deviceContext = nullptr;
    std::string m_contentRoot; // 项目根目录（描述文件解析基准）
    std::unordered_map<std::string, Microsoft::WRL::ComPtr<ID3D12PipelineState>> m_psoCache;    // key: "renderer/variant"
    std::unordered_map<std::string, Microsoft::WRL::ComPtr<ID3D12RootSignature>> m_rootSigCache; // key: rendererName
};

} // namespace DX12Engine::Renderer
