#include "EnvironmentLayer.h"

#include "Renderer/Environment/Fog/FogManager.h"
#include "Renderer/Environment/Weather/WeatherManager.h"
#include "Renderer/Environment/Water/WaterManager.h"

namespace DX12Engine::Renderer::Environment {

EnvironmentLayer &EnvironmentLayer::Get() {
    static EnvironmentLayer layer;
    return layer;
}

// 三家仍是各自单例：层只是统一的取用入口，不接管生命周期与状态
FogManager &EnvironmentLayer::Fog() {
    return FogManager::GetInstance();
}

WeatherManager &EnvironmentLayer::Weather() {
    return WeatherManager::GetInstance();
}

WaterManager &EnvironmentLayer::Water() {
    return WaterManager::GetInstance();
}

AtmosphereParams EnvironmentLayer::GetParams() const {
    AtmosphereParams params;
    const auto &fog = FogManager::GetInstance();
    params.fogDensity = fog.GetCurrentDensity();
    params.maxViewDistance = fog.GetMaxViewDistance();
    params.wetness = fog.GetSurfaceWetness();
    params.lightningFlash = fog.GetLightningFlash();
    params.rainIntensity = WeatherManager::GetInstance().GetRainParams().intensity;
    return params;
}

void EnvironmentLayer::Initialize(ID3D12Device *device) {
    if (m_initialized)
        return;

    // 层负责其内部模块的初始化（2026-12-03 定案）：上层不再逐个初始化成员
    (void)FogManager::GetInstance().Initialize(device); // 雾：每帧 CB 上传用的 UPLOAD 环缓冲
    WaterManager::GetInstance().Initialize(device);     // 水：波浪常量环缓冲
    // WeatherManager 为纯数据管理器（无 GPU 资源），无需初始化

    m_initialized = true;
}

void EnvironmentLayer::Shutdown() {
    if (!m_initialized)
        return;
    WaterManager::GetInstance().Shutdown();
    FogManager::GetInstance().Shutdown();
    m_initialized = false;
}

} // namespace DX12Engine::Renderer::Environment
