#include "EnvironmentPanel.h"

#include "Config/EditorStrings.h"
#include "Boot/GameContext.h"       // 取当前活跃 SceneMgr（数据块同步）
#include "Renderer/World/WorldController.h"     // SceneEnvironment 数据块 + 捕获入口
#include "Renderer/Effects/AutoExposure/AutoExposureManager.h"
#include "Renderer/Effects/Bloom/BloomManager.h"
#include "Renderer/Effects/SSR/SsrManager.h"
#include "Renderer/Effects/Taa/TaaManager.h"
#include "Renderer/World/Environment/Fog/FogManager.h"
#include "Renderer/World/Environment/Weather/WeatherManager.h"
#include "Renderer/World/Environment/Hdr/HdrManager.h"
#include "Renderer/World/Scene/Water/WaterManager.h"      // 大气环境层（雾/天气统一入口）
#include "Renderer/World/Environment/Hdr/HdrManager.h"         // HDR 参数（数据主权；设备上下文已不再持有）
#include "Renderer/World/Environment/Fog/FogManager.h"        // 雾参数（数据主权 = Resource::FogDesc）
#include "Renderer/World/Environment/Weather/WeatherManager.h" // 天气参数（数据主权 = RainDesc/LightningDesc/LensDesc）
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/World/Scene/LightManager/LightManager.h"    // 环境光（SetAmbientLight 会置脏）
#include "ThirdParty/imgui/imgui.h"
#include <cmath>

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::World; // 环境管理器（Fog/Weather/Hdr/Skybox/AutoExposure/Bloom）在此命名空间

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

    // ── 自动曝光 / 泛光：参数主权已在各自管理器（Bootstrap 从 renderer.json 灌入），
    //    2026-12-05 起不再从设备上下文搬运，此段删除 ──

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

    // ── 0. 光照与大气（环境光：写入 LightManager 并置脏，上传发生在场景数据同步点）──
    SectionHeader("env_section_lighting", "Lighting & Atmosphere");
    {
        auto &lightMgr = LightManager::GetInstance();
        const DirectX::XMFLOAT4 ambient = lightMgr.GetAmbientLight();
        float rgb[3] = {ambient.x, ambient.y, ambient.z};
        ImGui::TextUnformatted(S("env_ambient", "Ambient light"));
        if (ImGui::ColorEdit3("##env_ambient_color", rgb, ImGuiColorEditFlags_NoLabel))
            lightMgr.SetAmbientLight({rgb[0], rgb[1], rgb[2], ambient.w});

        float intensity = ambient.w;
        if (RowFloat("env_ambient_intensity", "Ambient intensity", "##env_ambient_intensity", &intensity, 0.01f, 0.0f,
                     8.0f, "%.2f"))
            lightMgr.SetAmbientLight({ambient.x, ambient.y, ambient.z, intensity});

        ImGui::TextDisabled("%s", S("env_ambient_note",
                                    "Applies via LightManager (dirty-marked); uploaded at the scene-data sync point."));
    }

    // ── 0b. 雾（含第二层高度雾与贴地雾；数据归 FogManager，随场景保存）──
    SectionHeader("env_section_fog", "Fog");
    {
        auto &fogMgr = DX12Engine::World::FogManager::GetInstance();
        DX12Engine::Resource::FogDesc p = fogMgr.GetParams(); // 值拷贝：逐项编辑后一次性 SetParams
        bool changed = false;

        // color 的数据侧是 vector<float>(3)（资源层 FogDesc）；缺失时用默认雾色兜底
        float color[3] = {0.55f, 0.60f, 0.68f};
        if (p.color.size() >= 3) {
            color[0] = p.color[0];
            color[1] = p.color[1];
            color[2] = p.color[2];
        }
        ImGui::TextUnformatted(S("env_fog_color", "Fog color"));
        if (ImGui::ColorEdit3("##env_fog_color", color, ImGuiColorEditFlags_NoLabel)) {
            p.color = {color[0], color[1], color[2]};
            changed = true;
        }

        changed |= RowFloat("env_fog_density", "Density", "##env_fog_density", &p.density, 0.001f, 0.0f, 0.2f, "%.3f");
        changed |= RowFloat("env_fog_start", "Start distance", "##env_fog_start", &p.startDistance, 0.5f, 0.0f, 500.0f,
                            "%.1f");
        changed |= RowFloat("env_fog_end", "End distance", "##env_fog_end", &p.endDistance, 1.0f, 1.0f, 2000.0f,
                            "%.1f");
        changed |= RowFloat("env_fog_hbase", "Height base", "##env_fog_hbase", &p.heightBase, 0.5f, -50.0f, 500.0f,
                            "%.1f");
        changed |= RowFloat("env_fog_hfall", "Height falloff", "##env_fog_hfall", &p.heightFalloff, 0.005f, 0.0f, 1.0f,
                            "%.3f");
        changed |= RowFloat("env_fog_hscale", "Height density x", "##env_fog_hscale", &p.heightDensityScale, 0.01f,
                            0.0f, 2.0f, "%.2f");
        changed |= RowFloat("env_fog_sun", "Sun scatter", "##env_fog_sun", &p.sunScatter, 0.01f, 0.0f, 4.0f, "%.2f");
        changed |= RowFloat("env_fog_aniso", "Anisotropy g", "##env_fog_aniso", &p.anisotropy, 0.01f, -0.95f, 0.95f,
                            "%.2f");
        changed |= RowFloat("env_fog_maxview", "Max view distance", "##env_fog_maxview", &p.maxViewDistance, 1.0f, 0.0f,
                            5000.0f, "%.0f");

        changed |= RowCheckbox("env_fog_mist", "Ground mist", "##env_fog_mist", &p.mistEnabled);
        if (p.mistEnabled) {
            changed |= RowFloat("env_fog_mist_h", "  Mist height", "##env_fog_mist_h", &p.mistHeight, 0.1f, 0.1f, 20.0f,
                                "%.1f");
            changed |= RowFloat("env_fog_mist_d", "  Mist density", "##env_fog_mist_d", &p.mistDensity, 0.05f, 0.0f,
                                6.0f, "%.2f");
            changed |= RowFloat("env_fog_mist_s", "  Mist noise scale", "##env_fog_mist_s", &p.mistNoiseScale, 0.01f,
                                0.01f, 2.0f, "%.2f");
        }

        changed |= RowCheckbox("env_fog_layer", "Second height layer", "##env_fog_layer", &p.mistLayerEnabled);
        if (p.mistLayerEnabled) {
            changed |= RowFloat("env_fog_layer_d", "  Layer density", "##env_fog_layer_d", &p.mistLayerDensity, 0.005f,
                                0.0f, 0.5f, "%.3f");
            changed |= RowFloat("env_fog_layer_f", "  Layer falloff", "##env_fog_layer_f", &p.mistLayerFalloff, 0.01f,
                                0.0f, 1.0f, "%.2f");
            changed |= RowFloat("env_fog_layer_c", "  Layer tint", "##env_fog_layer_c", &p.mistLayerColorMix, 0.01f, 0.0f,
                                1.0f, "%.2f");
        }

        if (changed)
            fogMgr.SetParams(p);
        ImGui::TextDisabled("%s", S("env_fog_note", "Saved with the scene (sceneEnvironment.fog)."));
    }

    // ── 0c. 天气（雨 / 地表湿度 / 闪电；数据归 WeatherManager，随场景保存）──
    SectionHeader("env_section_weather", "Weather");
    {
        auto &weatherMgr = DX12Engine::World::WeatherManager::GetInstance();
        DX12Engine::Resource::RainDesc rain = weatherMgr.GetRainParams();
        bool rainChanged = false;
        rainChanged |= RowCheckbox("env_rain", "Rain", "##env_rain", &rain.enabled);
        rainChanged |= RowFloat("env_rain_intensity", "Rain intensity", "##env_rain_intensity", &rain.intensity, 0.01f,
                                0.0f, 1.0f, "%.2f");
        rainChanged |= RowFloat("env_rain_speed", "Fall speed", "##env_rain_speed", &rain.fallSpeed, 0.5f, 1.0f, 60.0f,
                                "%.1f");
        rainChanged |= RowFloat("env_rain_wind", "Wind angle", "##env_rain_wind", &rain.windAngle, 0.01f, 0.0f, 1.5f,
                                "%.2f");
        rainChanged |= RowFloat("env_rain_len", "Streak length", "##env_rain_len", &rain.streakLength, 0.05f, 0.1f, 10.0f,
                                "%.2f");
        rainChanged |= RowFloat("env_rain_opacity", "Rain opacity", "##env_rain_opacity", &rain.opacity, 0.01f, 0.0f,
                                1.0f, "%.2f");
        if (rainChanged)
            weatherMgr.SetRainParams(rain);

        float wetness = weatherMgr.GetWetness();
        if (RowFloat("env_wetness", "Surface wetness", "##env_wetness", &wetness, 0.01f, 0.0f, 1.0f, "%.2f"))
            weatherMgr.SetWetness(wetness);

        // 闪电：参数是状态机输入（每帧 TickLightning 消费），就地修改即可
        auto &lightning = weatherMgr.GetMutableLightningParams();
        RowCheckbox("env_lightning", "Lightning", "##env_lightning", &lightning.enabled);
        if (lightning.enabled) {
            RowFloat("env_lightning_mul", "  Intensity x", "##env_lightning_mul", &lightning.intensityMul, 0.05f, 1.0f,
                     6.0f, "%.2f");
            RowFloat("env_lightning_min", "  Min interval (s)", "##env_lightning_min", &lightning.minInterval, 0.5f, 1.0f,
                     120.0f, "%.1f");
            RowFloat("env_lightning_max", "  Max interval (s)", "##env_lightning_max", &lightning.maxInterval, 0.5f, 1.0f,
                     300.0f, "%.1f");
        }
        // 积水阈值（2026-12-03 P2-1）：光照 PS 的 smoothstep 下界，越大积水越少
        float puddle = weatherMgr.GetPuddleThreshold();
        if (RowFloat("env_puddle", "Puddle threshold", "##env_puddle", &puddle, 0.01f, 0.0f, 0.95f, "%.2f"))
            weatherMgr.SetPuddleThreshold(puddle);

        // 镜头雨效（2026-12-03 P2-1）：水滴贴片 + 湿镜头暗角；数据在同一 WeatherManager 里随场景保存
        ImGui::SeparatorText(S("env_lens", "Wet lens & drops"));
        auto &lens = weatherMgr.GetMutableLensParams();
        RowCheckbox("env_lens_enabled", "Drops on lens", "##env_lens_enabled", &lens.enabled);
        if (lens.enabled) {
            float count = static_cast<float>(lens.count);
            if (RowFloat("env_lens_count", "  Drop count", "##env_lens_count", &count, 1.0f, 0.0f, 256.0f, "%.0f"))
                lens.count = static_cast<uint32_t>(count < 0.0f ? 0.0f : count);
            RowFloat("env_lens_size", "  Drop size (NDC)", "##env_lens_size", &lens.size, 0.002f, 0.005f, 0.3f, "%.3f");
            RowFloat("env_lens_opacity", "  Drop opacity", "##env_lens_opacity", &lens.opacity, 0.01f, 0.0f, 1.0f, "%.2f");
            RowFloat("env_lens_vignette", "  Wet vignette", "##env_lens_vignette", &lens.vignette, 0.01f, 0.0f, 1.0f,
                     "%.2f");
        }

        ImGui::TextDisabled("%s", S("env_weather_note", "Saved with the scene (sceneEnvironment.weather)."));
    }

    // ── 1. 曝光与色调映射（HDR 已锁死，无开关）──
    //   数据主权 = `Resource::HdrDesc`（HdrManager）；设备上下文不再持有（2026-12-05）
    SectionHeader("rs_section_exposure", "Exposure & Tonemap (HDR locked on)");
    {
        auto &hdrMgr = DX12Engine::World::HdrManager::GetInstance();
        Resource::HdrDesc hdr = hdrMgr.GetParams();
        bool changed = false;

        // exposure 就是线性倍率本体：不再用"有效曝光 / 2^EV"反算
        changed |= RowFloat("rs_exposure", "Exposure", "##rs_exposure", &hdr.exposure, 0.01f, 0.02f, 8.0f);
        changed |= RowFloat("rs_ev", "EV compensation", "##rs_ev", &hdr.ev, 0.05f, -6.0f, 6.0f, "%.2f");

        int op = static_cast<int>(hdrMgr.GetTonemapOperator());
        const char *ops[] = {"ACES (fitted)", "Reinhard", "Clamp (debug)"};
        if (RowCombo("rs_tonemap", "Tonemap operator", "##rs_tonemap", &op, ops, 3)) {
            hdr.tonemap = TonemapStringFromOp(static_cast<uint32_t>(op));
            changed = true;
        }

        changed |= RowFloat("rs_saturation", "Saturation", "##rs_saturation", &hdr.saturation, 0.01f, 0.0f, 2.0f);
        changed |= RowFloat("rs_contrast", "Contrast", "##rs_contrast", &hdr.contrast, 0.01f, 0.5f, 2.0f);
        changed |= RowCheckbox("rs_srgb", "sRGB encode", "##rs_srgb", &hdr.srgbEncode);
        changed |= RowCheckbox("rs_debug_over", "Over-range debug", "##rs_debug_over", &hdr.debugOverRange);

        if (changed)
            hdrMgr.SetParams(hdr);
    }

    // ── 2. 自动曝光（独立效果：自己的管理器 + 着色器，不属于 HDR 结构）──
    SectionHeader("rs_section_ae", "Auto Exposure");
    {
        auto &ae = AutoExposureManager::GetInstance();
        Resource::AutoExposureDesc desc = ae.GetParams();
        bool changed = false;

        changed |= RowCheckbox("rs_ae_enabled", "Enabled", "##rs_ae_enabled", &desc.enabled);
        ImGui::BeginDisabled(!desc.enabled);
        changed |= RowFloat("rs_ae_key", "Target key (mid-grey)", "##rs_ae_key", &desc.key, 0.005f, 0.02f, 1.0f);
        changed |= RowFloat("rs_ae_min", "Min scale", "##rs_ae_min", &desc.minScale, 0.01f, 0.05f, 2.0f);
        changed |= RowFloat("rs_ae_max", "Max scale", "##rs_ae_max", &desc.maxScale, 0.01f, 1.0f, 8.0f);
        changed |= RowFloat("rs_ae_speed_up", "Adapt speed (brighten)", "##rs_ae_speed_up", &desc.speedBrighten, 0.02f,
                            0.05f, 6.0f);
        changed |= RowFloat("rs_ae_speed_down", "Adapt speed (darken)", "##rs_ae_speed_down", &desc.speedDarken, 0.02f,
                            0.05f, 6.0f);
        changed |= RowFloat("rs_ae_deadband", "Deadband (EV)", "##rs_ae_deadband", &desc.deadbandEV, 0.005f, 0.0f, 0.5f,
                            "%.2f");
        changed |= RowFloat("rs_ae_step", "Max step per frame (EV)", "##rs_ae_step", &desc.maxStepEV, 0.005f, 0.01f, 1.0f,
                            "%.2f");
        ImGui::EndDisabled();

        if (changed)
            ae.SetParams(desc);
    }

    // ── 3. Bloom ──
    //   数据主权 = `Resource::BloomDesc`（BloomManager）；设备上下文不再持有（2026-12-05）
    SectionHeader("rs_section_bloom", "Bloom");
    {
        auto &bloomMgr = DX12Engine::World::BloomManager::GetInstance();
        Resource::BloomDesc bloom = bloomMgr.GetParams();
        bool changed = false;

        changed |= RowCheckbox("rs_bloom_enabled", "Enabled", "##rs_bloom_enabled", &bloom.enabled);
        ImGui::BeginDisabled(!bloom.enabled);
        changed |= RowFloat("rs_bloom_threshold", "Threshold", "##rs_bloom_threshold", &bloom.threshold, 0.01f, 0.0f,
                            8.0f);
        changed |= RowFloat("rs_bloom_knee", "Soft knee", "##rs_bloom_knee", &bloom.softKnee, 0.01f, 0.0f, 2.0f);
        changed |= RowFloat("rs_bloom_intensity", "Intensity", "##rs_bloom_intensity", &bloom.intensity, 0.01f, 0.0f,
                            2.0f);
        changed |= RowFloat("rs_bloom_upweight", "Upsample weight", "##rs_bloom_upweight", &bloom.upsampleWeight, 0.01f,
                            0.0f, 1.0f);
        ImGui::EndDisabled();

        if (changed)
            bloomMgr.SetParams(bloom);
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

    // 2026-12-05 Step 1：管理器现场 → 会话数据块（数据是唯一真相，服务只是缓存）
    //   控件直接写服务，这里每帧把现场收回 `SceneEnvironment`，
    //   保证导出 / 切 Tab / 序列化读到的都是最新编辑值。每次现取 `SceneMgr`（切 Tab 会换绑）。
    if (m_gameContext) {
        if (auto *sceneMgr = m_gameContext->SceneMgr) {
            // 就地更新（整块拷贝会连 `precomputed` 的逐实体烘焙数据一起复制，不能每帧做）
            DX12Engine::World::CaptureEnvironmentFromServices(sceneMgr->GetMutableEnvironment());
        }
    }
}
