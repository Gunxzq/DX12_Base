// RendererManager.cpp
#include "RendererManager.h"
#include "Logger/Logger.h" // 诊断：打印实际加载的 renderer json 与变体靶数（2026-12-02）
#include "Renderer/RHI/D3D12DeviceContext.h"
#include <sstream>

using namespace DX12Engine::Renderer;

namespace DX12Engine::Renderer {

// ========================================================================
// RendererInstance
// ========================================================================

ID3D12PipelineState *RendererInstance::GetPSO(const std::string &variantName) const {
    for (size_t i = 0; i < desc.variants.size() && i < psoSet.size(); ++i) {
        if (desc.variants[i].name == variantName)
            return psoSet[i].Get();
    }
    return nullptr;
}

// ========================================================================
// 绑定能力（§2.2b 步 2：绑定描述提升到渲染器级，通用执行引擎）
// ========================================================================

void RendererInstance::BuildBindings() {
    // 语义槽位 → 物理根参数索引：从 desc.rootSignature.params 遍历构建（替代硬编码 switch）
    slotToIndex.fill(UINT32_MAX);
    for (const auto &variant : desc.variants) {
        for (const auto &rp : variant.rootParams) {
            size_t idx = static_cast<size_t>(rp.slot);
            if (idx < slotToIndex.size())
                slotToIndex[idx] = rp.physicalIndex;
        }
    }
    hasBindings = true;
}

void RendererInstance::ApplyBindList(CommandList &cmdList, const BindList &binds) const {
    for (uint32_t i = 0; i < binds.Size(); ++i) {
        const BindValue &v = binds.values[i];
        size_t idx = static_cast<size_t>(v.slot);
        if (idx >= slotToIndex.size() || slotToIndex[idx] == UINT32_MAX)
            continue; // 语义槽位未在本渲染器描述中声明，跳过
        uint32_t phys = slotToIndex[idx];
        switch (v.type) {
            case BindType::CBV: cmdList.Get()->SetGraphicsRootConstantBufferView(phys, v.gpuAddr); break;
            case BindType::DescriptorTable: cmdList.Get()->SetGraphicsRootDescriptorTable(phys, v.gpuHandle); break;
            case BindType::RootSRV: cmdList.Get()->SetGraphicsRootShaderResourceView(phys, v.gpuAddr); break;
            case BindType::RootUAV: cmdList.Get()->SetGraphicsRootUnorderedAccessView(phys, v.gpuAddr); break;
            case BindType::Constants32: break; // 32 位常量数量在 desc，当前渲染器未使用
        }
    }
}

// ========================================================================
// 读取配置 → 初始化 → 驻留（§2.2b 核心流程）
// ========================================================================

RendererInstance *RendererManager::AddRenderer(const std::string &name) {
    // 已驻留直接返回（幂等）
    auto it = m_renderers.find(name);
    if (it != m_renderers.end())
        return it->second.get();

    // 1. 读取配置（描述文件：{contentRoot}/Content/Renderers/{name}.renderer.json，对齐 GetOrCreatePSO）
    const std::string &root = m_psoFactory.GetContentRoot();
    std::string jsonPath = root.empty() ? "Content/Renderers/" + name + ".renderer.json"
                                        : root + "/Content/Renderers/" + name + ".renderer.json";
    RendererDesc desc;
    if (!m_psoFactory.LoadRenderer(jsonPath, desc)) {
        OutputDebugStringA(("[RendererManager] LoadRenderer failed: " + jsonPath + "\n").c_str());
        return nullptr;
    }

    // 2. 构建根签名（§2.2a：描述 → 工厂）
    auto instance = std::make_unique<RendererInstance>();
    instance->desc = std::move(desc);

    // ── 诊断（2026-12-02）──
    // 打印**实际加载的 JSON 路径**与每个变体的靶数/格式：
    //   G-buffer 相关报错（"render target format in slot N does not match PSO"）的第一手证据
    //   就是这里的 numRenderTargets——若它不是 kGBufferCount，说明加载的配置与代码不同步。
    {
        Logger::Logger::GetInstance()->Info("[RendererManager] renderer '{}' ← {}", name, jsonPath);
        for (const auto &v : instance->desc.variants) {
            std::string fmts;
            for (uint32_t i = 0; i < v.numRenderTargets && i < 8u; ++i) {
                fmts += std::to_string(static_cast<int>(v.rtvFormats[i]));
                if (i + 1u < v.numRenderTargets)
                    fmts += ",";
            }
            Logger::Logger::GetInstance()->Info(
                "[RendererManager]   变体 '{}': numRenderTargets={} rtvFormats=[{}] blend={} depth={}", v.name,
                v.numRenderTargets, fmts, v.blendMode, v.depthEnable);
        }
    }

    ID3D12RootSignature *rootSig = m_psoFactory.GetOrCreateRootSignature(name);
    if (!rootSig) {
        OutputDebugStringA(("[RendererManager] Root signature creation failed: " + name + "\n").c_str());
        return nullptr;
    }
    instance->rootSig = rootSig;

    // 3. 各变体 PSO（§2.1：PSO 集合 = 变体各一）
    for (const auto &variant : instance->desc.variants) {
        ID3D12PipelineState *pso = m_psoFactory.GetOrCreatePSO(name, variant.name, rootSig);
        if (!pso) {
            OutputDebugStringA(("[RendererManager] PSO creation failed: " + name + "/" + variant.name + "\n").c_str());
            return nullptr;
        }
        instance->psoSet.push_back(pso);
    }

    // 4. 构建绑定映射（§2.2b 步 2：语义槽位 → 物理索引，desc 驱动）
    instance->BuildBindings();

    // 5. 驻留
    m_renderers[name] = std::move(instance);
    OutputDebugStringW((L"[RendererManager] registered: " + std::wstring(name.begin(), name.end()) + L"\n").c_str());
    return m_renderers[name].get();
}

// ========================================================================
// 驻留查询
// ========================================================================

RendererInstance *RendererManager::Get(const std::string &name) {
    auto it = m_renderers.find(name);
    return it != m_renderers.end() ? it->second.get() : nullptr;
}

const RendererInstance *RendererManager::Get(const std::string &name) const {
    auto it = m_renderers.find(name);
    return it != m_renderers.end() ? it->second.get() : nullptr;
}

// ========================================================================
// 热重载：重读 JSON/着色器 → 重建 PSO 集合
// （fence 同步细节见 §5/L4；当前先重建替换，GPU 引用旧 PSO 的窗口由 FrameSync 多缓冲兜底）
// ========================================================================

bool RendererManager::Reload(const std::string &name) {
    auto it = m_renderers.find(name);
    if (it == m_renderers.end())
        return false;

    // 移除旧实例（旧 PSO/根签名随工厂缓存与实例释放，引用计数管理）
    m_renderers.erase(it);
    // 工厂缓存按 renderer/variant 键仍持有旧 PSO——热重载需清掉本渲染器的工厂缓存
    m_psoFactory.ClearCache(); // 简化：全清（热重载场景少，代价可接受；L4 细化按渲染器清）

    return AddRenderer(name) != nullptr;
}

// ========================================================================
// 清空缓存（场景切换时释放不用的渲染器）
// ========================================================================

void RendererManager::ClearCache() {
    m_renderers.clear();
    m_psoFactory.ClearCache();
}

} // namespace DX12Engine::Renderer
