#include "EnvironmentPanel.h"

#include "EditorStrings.h"
#include "Renderer/Effects/AutoExposure/AutoExposureManager.h"
#include "Renderer/Effects/Bloom/BloomManager.h"
#include "Renderer/Effects/SSR/SsrManager.h"
#include "Renderer/Effects/Taa/TaaManager.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "ThirdParty/imgui/imgui.h"
#include <cmath>

using namespace DX12Engine::Renderer;

namespace {

const char *S(const char *key, const char *fallback) { return EditorStrings::Get(key, fallback); }

// 分区标题（带分隔线，视觉上分组）
void SectionHeader(const char *key, const char *fallback) { ImGui::SeparatorText(S(key, fallback)); }

// 统一的"标签在左、控件在右"布局（对齐属性卡规范）
// 数值项一律用**滑块 + 显式上下限**：既方便拖拽，也从控件层面挡住非法值
// （AlwaysClamp：拖出范围/键盘输入越界都会被夹回区间）。
bool RowFloat(const char *labelKey, const char *labelFallback, const char *id, float *value, float /*speed*/,
              float minV, float maxV, const char *fmt = "%.3f") {
    ImGui::Text("%s", S(labelKey, labelFallback));
    ImGui::SameLine(160.0f);
    ImGui::PushItemWidth(-1.0f);
    const bool changed = ImGui::SliderFloat(id, value, minV, maxV, fmt, ImGuiSliderFlags_AlwaysClamp);
    ImGui::PopItemWidth();
    return changed;
}

bool RowCheckbox(const char *labelKey, const char *labelFallback, const char *id, bool *value) {
    ImGui::Text("%s", S(labelKey, labelFallback));
    ImGui::SameLine(160.0f);
    return ImGui::Checkbox(id, value);
}

bool RowCombo(const char *labelKey, const char *labelFallback, const char *id, int *value, const char *const items[],
              int count) {
    ImGui::Text("%s", S(labelKey, labelFallback));
    ImGui::SameLine(160.0f);
    ImGui::PushItemWidth(-1.0f);
    const bool changed = ImGui::Combo(id, value, items, count);
    ImGui::PopItemWidth();
    return changed;
}

} // namespace

void EnvironmentPanel::SyncManagers() {
    if (!m_context)
        return;

    // ── 自动曝光：Params 热更新（enabled 由 DeviceContext 侧读取，不进 Params）──
    {
        auto &ae = AutoExposureManager::GetInstance();
        AutoExposureManager::Params p;
        p.key = m_context->GetHdrAutoKey();
        p.minScale = m_context->GetHdrAutoMinScale();
        p.maxScale = m_context->GetHdrAutoMaxScale();
        p.speedBrighten = m_context->GetHdrAutoSpeedBrighten();
        p.speedDarken = m_context->GetHdrAutoSpeedDarken();
        p.deadbandEV = m_context->GetHdrAutoDeadbandEV();
        p.maxStepEV = m_context->GetHdrAutoMaxStepEV();
        ae.SetParams(p);
    }

    // ── Bloom ──
    {
        auto &bloom = BloomManager::GetInstance();
        BloomManager::Params p;
        p.threshold = m_context->GetHdrBloomThreshold();
        p.softKnee = m_context->GetHdrBloomSoftKnee();
        p.intensity = m_context->GetHdrBloomIntensity();
        p.upsampleWeight = m_context->GetHdrBloomUpsampleWeight();
        bloom.SetParams(p);
    }

    // ── TAA（保留管理器内既有 depthTol / SSR 反光阈值，只覆盖面板上的四项）──
    {
        auto &taa = TaaManager::GetInstance();
        TaaManager::Params p = taa.GetParams();
        p.blendWeight = m_context->GetTaaBlendWeight();
        p.sharpen = m_context->GetTaaSharpen();
        p.varianceGamma = m_context->GetTaaVarianceGamma();
        p.normalTol = m_context->GetTaaNormalTol();
        taa.SetParams(p);
    }

    // ── SSR：锥抖动强度 ──
    SsrManager::GetInstance().SetConeScale(m_ssrConeScale);
}

void EnvironmentPanel::Draw(float deltaTime) {
    (void)deltaTime;
    if (!m_visible || !m_context)
        return;

    if (!ImGui::Begin(GetWindowName(), &m_visible)) {
        ImGui::End();
        return;
    }

    ImGui::TextDisabled(
        "%s", S("rs_hint_live", "Changes apply immediately and are saved into the scene file (sceneEnvironment.hdr)"));
    ImGui::Separator();

    // ── 1. 曝光与色调映射（HDR 已锁死，无开关）──
    SectionHeader("rs_section_exposure", "Exposure & Tonemap (HDR locked on)");
    {
        float exposure = m_context->GetHdrExposure() / std::exp2(m_context->GetHdrEv());
        if (RowFloat("rs_exposure", "Exposure", "##rs_exposure", &exposure, 0.01f, 0.02f, 8.0f))
            m_context->SetHdrExposure(exposure < 0.01f ? 0.01f : exposure);

        float ev = m_context->GetHdrEv();
        if (RowFloat("rs_ev", "EV compensation", "##rs_ev", &ev, 0.05f, -6.0f, 6.0f, "%.2f"))
            m_context->SetHdrEv(ev);

        int op = static_cast<int>(m_context->GetHdrTonemapOperator());
        const char *ops[] = {"ACES (fitted)", "Reinhard", "Clamp (debug)"};
        if (RowCombo("rs_tonemap", "Tonemap operator", "##rs_tonemap", &op, ops, 3))
            m_context->SetHdrTonemapOperator(static_cast<uint32_t>(op));

        float sat = m_context->GetHdrSaturation();
        if (RowFloat("rs_saturation", "Saturation", "##rs_saturation", &sat, 0.01f, 0.0f, 2.0f))
            m_context->SetHdrSaturation(sat);

        float con = m_context->GetHdrContrast();
        if (RowFloat("rs_contrast", "Contrast", "##rs_contrast", &con, 0.01f, 0.5f, 2.0f))
            m_context->SetHdrContrast(con);

        bool srgb = m_context->IsHdrSrgbEncode();
        if (RowCheckbox("rs_srgb", "sRGB encode", "##rs_srgb", &srgb))
            m_context->SetHdrSrgbEncode(srgb);

        bool over = m_context->IsHdrDebugOverRange();
        if (RowCheckbox("rs_debug_over", "Over-range debug", "##rs_debug_over", &over))
            m_context->SetHdrDebugOverRange(over);
    }

    // ── 2. 自动曝光 ──
    SectionHeader("rs_section_ae", "Auto Exposure");
    {
        bool enabled = m_context->IsHdrAutoExposureEnabled();
        if (RowCheckbox("rs_ae_enabled", "Enabled", "##rs_ae_enabled", &enabled))
            m_context->SetHdrAutoExposureEnabled(enabled);

        ImGui::BeginDisabled(!enabled);

        float key = m_context->GetHdrAutoKey();
        if (RowFloat("rs_ae_key", "Target key (mid-grey)", "##rs_ae_key", &key, 0.005f, 0.02f, 1.0f))
            m_context->SetHdrAutoKey(key);

        float minS = m_context->GetHdrAutoMinScale();
        if (RowFloat("rs_ae_min", "Min scale", "##rs_ae_min", &minS, 0.01f, 0.05f, 2.0f))
            m_context->SetHdrAutoMinScale(minS);

        float maxS = m_context->GetHdrAutoMaxScale();
        if (RowFloat("rs_ae_max", "Max scale", "##rs_ae_max", &maxS, 0.01f, 1.0f, 8.0f))
            m_context->SetHdrAutoMaxScale(maxS);

        float up = m_context->GetHdrAutoSpeedBrighten();
        if (RowFloat("rs_ae_speed_up", "Adapt speed (brighten)", "##rs_ae_speed_up", &up, 0.02f, 0.05f, 6.0f))
            m_context->SetHdrAutoSpeedBrighten(up);

        float down = m_context->GetHdrAutoSpeedDarken();
        if (RowFloat("rs_ae_speed_down", "Adapt speed (darken)", "##rs_ae_speed_down", &down, 0.02f, 0.05f, 6.0f))
            m_context->SetHdrAutoSpeedDarken(down);

        float dead = m_context->GetHdrAutoDeadbandEV();
        if (RowFloat("rs_ae_deadband", "Deadband (EV)", "##rs_ae_deadband", &dead, 0.005f, 0.0f, 0.5f, "%.2f"))
            m_context->SetHdrAutoDeadbandEV(dead);

        float step = m_context->GetHdrAutoMaxStepEV();
        if (RowFloat("rs_ae_step", "Max step per frame (EV)", "##rs_ae_step", &step, 0.005f, 0.01f, 1.0f, "%.2f"))
            m_context->SetHdrAutoMaxStepEV(step);

        ImGui::EndDisabled();
    }

    // ── 3. Bloom ──
    SectionHeader("rs_section_bloom", "Bloom");
    {
        bool enabled = m_context->IsHdrBloomEnabled();
        if (RowCheckbox("rs_bloom_enabled", "Enabled", "##rs_bloom_enabled", &enabled))
            m_context->SetHdrBloomEnabled(enabled);

        ImGui::BeginDisabled(!enabled);

        float thr = m_context->GetHdrBloomThreshold();
        if (RowFloat("rs_bloom_threshold", "Threshold", "##rs_bloom_threshold", &thr, 0.01f, 0.0f, 8.0f))
            m_context->SetHdrBloomThreshold(thr);

        float knee = m_context->GetHdrBloomSoftKnee();
        if (RowFloat("rs_bloom_knee", "Soft knee", "##rs_bloom_knee", &knee, 0.01f, 0.0f, 2.0f))
            m_context->SetHdrBloomSoftKnee(knee);

        float inten = m_context->GetHdrBloomIntensity();
        if (RowFloat("rs_bloom_intensity", "Intensity", "##rs_bloom_intensity", &inten, 0.01f, 0.0f, 2.0f))
            m_context->SetHdrBloomIntensity(inten);

        float upw = m_context->GetHdrBloomUpsampleWeight();
        if (RowFloat("rs_bloom_upweight", "Upsample weight", "##rs_bloom_upweight", &upw, 0.01f, 0.0f, 1.0f))
            m_context->SetHdrBloomUpsampleWeight(upw);

        ImGui::EndDisabled();
    }

    // ── 4. TAA（引擎全局：只读展示，不随场景保存）──
    SectionHeader("rs_section_taa", "Temporal AA (engine-global, read-only)");
    {
        // 2026-12-03 归属调整：TAA 是**游戏整体**的技术状态（renderer.json 的 taa 段），
        //   不属于场景美术参数 → 本卡只显示、不提供编辑，避免"改了却没被保存"的误导。
        ImGui::BeginDisabled();
        float blend = m_context->GetTaaBlendWeight();
        RowFloat("rs_taa_blend", "Blend weight", "##rs_taa_blend", &blend, 0.005f, 0.02f, 0.6f);

        float sharp = m_context->GetTaaSharpen();
        RowFloat("rs_taa_sharpen", "Sharpen", "##rs_taa_sharpen", &sharp, 0.01f, 0.0f, 1.0f);

        float gamma = m_context->GetTaaVarianceGamma();
        RowFloat("rs_taa_vargamma", "Variance clamp gamma", "##rs_taa_vargamma", &gamma, 0.01f, 0.0f, 3.0f);

        float ntol = m_context->GetTaaNormalTol();
        RowFloat("rs_taa_normaltol", "Normal threshold", "##rs_taa_normaltol", &ntol, 0.005f, 0.5f, 1.0f);
        ImGui::EndDisabled();

        ImGui::TextDisabled(
            "%s", S("rs_taa_note", "Engine-global: edit renderer.json (taa section). Not saved with the scene."));
    }

    // ── 5. SSR（引擎全局：只读展示）──
    SectionHeader("rs_section_ssr", "Screen Space Reflections (engine-global, read-only)");
    {
        ImGui::BeginDisabled();
        float cone = m_ssrConeScale;
        RowFloat("rs_ssr_cone", "Cone jitter (stochastic)", "##rs_ssr_cone", &cone, 0.01f, 0.0f, 2.0f);
        ImGui::EndDisabled();

        ImGui::TextDisabled(
            "%s", S("rs_ssr_note", "Engine-global: thickness / mip scale are compile-time constants in SSR.hlsl."));
    }

    ImGui::End();

    // 面板值 → 管理器（每帧推送，保证即时生效）
    SyncManagers();
}
