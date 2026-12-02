#pragma once

#include "Core/IEditorPanel.h"

namespace DX12Engine::Renderer {
class D3D12DeviceContext;
}

// ========================================================================
// RenderSettingsPanel — 渲染参数面板（2026-12-02）
//
// 职责：
//   - 把此前只能手改 renderer.json 的参数搬到编辑器里，**改完即时生效**
//   - 分区：曝光/色调映射、自动曝光、Bloom、TAA、SSR
// 约束：
//   - HDR 与 TAA 已锁死（恒开启），面板只暴露参数、不提供总开关
//   - 控件 ID 一律硬编码 "##xxx"（规则 22），显示文本走 EditorStrings（规则 18）
//   - 每帧把当前值推给各管理器（Params 热更新），无需重启
// ========================================================================

class RenderSettingsPanel : public IEditorPanel {
public:
    RenderSettingsPanel() = default;
    ~RenderSettingsPanel() override = default;

    RenderSettingsPanel(const RenderSettingsPanel &) = delete;
    RenderSettingsPanel &operator=(const RenderSettingsPanel &) = delete;

    // ── IEditorPanel ──
    const char *GetWindowName() const override { return "Render Settings###RenderSettings"; }
    const char *GetWindowLabelKey() const override { return "render_settings"; }
    DockWindowId GetDockWindowId() const override { return DockWindowId::RenderSettings; }
    DockZone GetDockZone() const override { return DockZone::Right; }
    void Draw(float deltaTime) override;

    bool IsVisible() const override { return m_visible; }
    void SetVisible(bool visible) override { m_visible = visible; }

    // ── 依赖注入（Editor 初始化时设置） ──
    void SetDeviceContext(DX12Engine::Renderer::D3D12DeviceContext *ctx) { m_context = ctx; }

private:
    /// 把当前参数推给各管理器（AE/Bloom/TAA/SSR），每帧调用即"即时生效"
    void SyncManagers();

    DX12Engine::Renderer::D3D12DeviceContext *m_context = nullptr;
    bool m_visible = true;       // 默认展开（重建后即可在右侧看到；可用标题栏 × 关闭）
    float m_ssrConeScale = 0.5f; // SSR 锥抖动强度（SsrManager 侧保存）
};
