#pragma once

#include "Panels/IEditorPanel.h"

namespace DX12Engine::Renderer {
class D3D12DeviceContext;
}

namespace DX12Engine::Boot {
class GameContext;
}

// ========================================================================
// EnvironmentPanel — 渲染参数面板（2026-12-02）
//
// 职责：
//   - 把此前只能手改 renderer.json 的参数搬到编辑器里，**改完即时生效**
//   - 分区：曝光/色调映射、自动曝光、Bloom、TAA、SSR
// 约束：
//   - HDR 与 TAA 已锁死（恒开启），面板只暴露参数、不提供总开关
//   - 控件 ID 一律硬编码 "##xxx"（规则 22），显示文本走 EditorStrings（规则 18）
//   - 每帧把当前值推给各管理器（Params 热更新），无需重启
// ========================================================================

class EnvironmentPanel : public EditorUI::IEditorPanel {
public:
    EnvironmentPanel() = default;
    ~EnvironmentPanel() override = default;

    EnvironmentPanel(const EnvironmentPanel &) = delete;
    EnvironmentPanel &operator=(const EnvironmentPanel &) = delete;

    // ── IEditorPanel ──
    const char *GetWindowName() const override { return "Environment###Environment"; }
    const char *GetWindowLabelKey() const override { return "environment"; }
    EditorUI::DockWindowId GetDockWindowId() const override { return EditorUI::DockWindowId::Environment; }
    EditorUI::DockZone GetDockZone() const override { return EditorUI::DockZone::Right; }
    void Draw(float deltaTime) override;

    bool IsVisible() const override { return m_visible; }
    void SetVisible(bool visible) override { m_visible = visible; }

    // ── 依赖注入（Editor 初始化时设置） ──
    void SetDeviceContext(DX12Engine::Renderer::D3D12DeviceContext *ctx) { m_context = ctx; }

    /// 场景上下文（2026-12-05 Step 1）：每帧把面板编辑后的服务现场同步回 `SceneEnvironment` 数据块。
    ///   指针每次读取（`m_gameContext->SceneMgr`），因此切 Tab 换绑管理器时无需重新注入。
    void SetGameContext(DX12Engine::Boot::GameContext *ctx) { m_gameContext = ctx; }

private:
    /// 把当前参数推给各管理器（AE/Bloom/TAA/SSR），每帧调用即"即时生效"
    void SyncManagers();

    DX12Engine::Renderer::D3D12DeviceContext *m_context = nullptr;
    DX12Engine::Boot::GameContext *m_gameContext = nullptr; ///< 取当前活跃 SceneMgr（每次现取，避免悬空）
    bool m_visible = true;       // 默认展开（重建后即可在右侧看到；可用标题栏 × 关闭）
    float m_ssrConeScale = 0.5f; // SSR 锥抖动强度（SsrManager 侧保存）
};
