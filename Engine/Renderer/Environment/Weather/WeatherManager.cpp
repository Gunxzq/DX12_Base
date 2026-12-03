#include "WeatherManager.h"
#include <algorithm>
#include <cmath>

namespace DX12Engine::Renderer {

WeatherManager &WeatherManager::GetInstance() {
    static WeatherManager instance;
    return instance;
}

float WeatherManager::TickLightning(float deltaTime) {
    if (!m_lightning.enabled) {
        m_lightningFactor = 1.0f;
        return 1.0f;
    }

    m_lightningTimer += (deltaTime > 0.0f ? deltaTime : 0.0f);

    // 到点触发一次（间隔由 LCG 在 [minInterval, maxInterval] 内取，避免固定节奏）
    if (m_flashRemaining <= 0.0f && m_lightningTimer >= m_nextStrike) {
        m_flashRemaining = (std::max)(m_lightning.flashDuration, 0.01f);
        m_lightningTimer = 0.0f;
        m_rngState = m_rngState * 1664525u + 1013904223u;
        const float rnd = static_cast<float>((m_rngState >> 8) & 0xFFFFu) / 65535.0f;
        m_nextStrike = m_lightning.minInterval + (m_lightning.maxInterval - m_lightning.minInterval) * rnd;
    }

    float factor = 1.0f;
    if (m_flashRemaining > 0.0f) {
        m_flashRemaining -= (deltaTime > 0.0f ? deltaTime : 0.0f);
        const float duration = (std::max)(m_lightning.flashDuration, 0.01f);
        const float phase = 1.0f - (std::max)(m_flashRemaining, 0.0f) / duration; // 0..1
        // 快起 + 指数衰减（略带"双闪"观感：前 25% 上升，之后指数衰减）
        const float envelope = (phase < 0.25f) ? (phase / 0.25f) : std::exp(-(phase - 0.25f) * 6.0f);
        const float peak = (std::max)(m_lightning.intensityMul, 1.0f);
        factor = 1.0f + (peak - 1.0f) * (std::max)(envelope, 0.0f);
    }

    m_lightningFactor = factor;
    return factor;
}

} // namespace DX12Engine::Renderer
