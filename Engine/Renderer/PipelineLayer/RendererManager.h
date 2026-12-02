// RendererManager.h
#pragma once

#include "Renderer/PipelineLayer/PSOFactory.h"
#include "Renderer/RHI/Command/CommandList/CommandList.h"
#include <array>
#include <d3d12.h>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Renderer {

class D3D12DeviceContext;

// ========================================================================
// 渲染器管理器 — 数据驱动渲染器本体（RendererDataDriven.md §2.2b）
//
// 与描述堆同构（DescriptorHeapCollection::AddPartition 的"读配置→初始化→驻留"模板）：
//   - AddRenderer(name)：读 Content/Renderers/{name}.renderer.json
//     → PSOFactory 构建根签名 + 各变体 PSO → 构建 RendererInstance → 注册（驻留）
//   - Get(name)：驻留查询
//   - Reload(name)：热重载（重读 JSON/着色器 → 重建，fence 同步细节见 L4）
//   - 与世界状态机协作（§7.11）：OnScenePreload 预初始化场景需要的渲染器（L5 落地）
//
// 组合约束（§4.2a）：渲染项 ↔ 渲染器配对由 RendererPairing 表显式声明
// ========================================================================

// 数据驱动渲染器（取代手写类的目标形态）
struct RendererInstance {
    RendererDesc desc;                          // JSON 描述（变体集合/根签名/绑定/几何条件）
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSig; // 工厂构建（§2.2a）
    // 各变体 PSO（工厂缓存管理生命周期，实例仅持有引用语义的裸指针）
    std::vector<Microsoft::WRL::ComPtr<ID3D12PipelineState>> psoSet;

    // ── §2.2b 步 2：绑定描述提升到渲染器级（通用执行引擎） ──
    std::array<uint32_t, (size_t)BindSlot::Count> slotToIndex; // 语义槽位 → 物理根参数索引（UINT32_MAX=未用）
    bool hasBindings = false;                    // BuildBindings 是否已构建

    /// 按变体名查 PSO；未命中返回 nullptr
    ID3D12PipelineState *GetPSO(const std::string &variantName) const;
    /// 默认变体 PSO（首个变体）
    ID3D12PipelineState *GetDefaultPSO() const { return psoSet.empty() ? nullptr : psoSet.front().Get(); }

    /// 构建语义槽位 → 物理索引映射（desc.rootSignature.params 遍历，AddRenderer 时调用）
    void BuildBindings();
    /// 应用绑定列表（§2.2 passBinds/itemBinds；由 desc 绑定描述驱动，无手写类差异）
    void ApplyBindList(CommandList &cmdList, const BindList &binds) const;
};

class RendererManager {
public:
    RendererManager() = default;
    ~RendererManager() = default;

    RendererManager(const RendererManager &) = delete;
    RendererManager &operator=(const RendererManager &) = delete;

    /// 绑定设备上下文（转发给 PSOFactory）
    void SetDeviceContext(D3D12DeviceContext *ctx) { m_psoFactory.SetDeviceContext(ctx); }
    /// 设置项目根目录（转发给 PSOFactory，描述文件解析基准）
    void SetContentRoot(const std::string &root) { m_psoFactory.SetContentRoot(root); }

    /// 读取配置 → 初始化 → 驻留（§2.2b 核心流程）
    /// @param name 渲染器名（Content/Renderers/{name}.renderer.json）
    /// @return 成功注册返回渲染器实例指针；失败返回 nullptr
    RendererInstance *AddRenderer(const std::string &name);

    /// 驻留查询（未注册返回 nullptr）
    RendererInstance *Get(const std::string &name);
    const RendererInstance *Get(const std::string &name) const;

    /// 热重载：重读 JSON/着色器 → 重建 PSO 集合（fence 同步细节见 §5/L4）
    bool Reload(const std::string &name);

    /// 清空缓存（场景切换时释放不用的渲染器）
    void ClearCache();

    /// 已注册渲染器数量
    size_t Count() const { return m_renderers.size(); }

    /// 访问内部 PSOFactory（供外部创建根签名/PSO 或热重载）
    PSOFactory &GetPSOFactory() { return m_psoFactory; }

private:
    PSOFactory m_psoFactory;
    std::unordered_map<std::string, std::unique_ptr<RendererInstance>> m_renderers; // key: rendererName
};

} // namespace DX12Engine::Renderer
