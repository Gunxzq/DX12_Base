#include "WaterManager.h"
#include "ECS/Core/Components/Water.h"
#include "ECS/Core/Registry.h"
#include "Logger/Logger.h"
#include "Resource/GpuResourceManager.h"
#include <cmath>

using namespace DX12Engine::World;
using namespace DX12Engine::Renderer; // 仍使用 Renderer 侧类型（RingBuffer / WaterConstants 等）
using namespace DX12Engine::Resource;

namespace DX12Engine::World {

static constexpr uint32_t WATER_BUFFER_SIZE = 64 * 1024; // 64KB
// 2026-12-02：扩容硬上限（对齐 Frame.md 的"有界增长"策略——历史 bug 是 ×2 无上限膨胀到 1GB → TDR）
static constexpr uint32_t WATER_BUFFER_MAX_SIZE = 1024 * 1024; // 1MB

WaterManager &WaterManager::GetInstance() {
    static WaterManager instance;
    return instance;
}

void WaterManager::Initialize(ID3D12Device *device) {
    m_device = device;
    m_waveParams.clear();
    m_envMapSRV = {};

    // 初始化内部 RingBuffer
    m_waterBuffer.Initialize(device, WATER_BUFFER_SIZE, L"WaterManager_Buffer");
    m_initialized = true;
}

void WaterManager::Shutdown() {
    m_waveParams.clear();
    m_envMapSRV = {};
    m_waterBuffer.Shutdown();
    m_waterCBAddress = 0;
    m_device = nullptr;
    m_initialized = false;
}

uint32_t WaterManager::RegisterWaveParams(const WaveParams &params) {
    m_waveParams.push_back(params);
    return static_cast<uint32_t>(m_waveParams.size() - 1);
}

const WaveParams &WaterManager::GetWaveParams(uint32_t index) const {
    static WaveParams defaultParams;
    if (index >= m_waveParams.size())
        return defaultParams;
    return m_waveParams[index];
}

void WaterManager::CollectFromECS(ECS::Registry *registry) {
    if (!registry)
        return;

    // 重建 m_waveParams（清空后逐个从 ECS WaterComponent 收集）
    m_waveParams.clear();

    auto view = registry->view<ECS::WaterComponent>();
    for (auto entity : view) {
        const auto &wc = view.get<ECS::WaterComponent>(entity);

        WaveParams wp;
        wp.amplitude = wc.amplitude;
        wp.frequency = wc.frequency;
        wp.speed = wc.speed;
        wp.direction = wc.direction;

        uint32_t idx = static_cast<uint32_t>(m_waveParams.size());
        m_waveParams.push_back(wp);
    }
}

void WaterManager::UpdateAndUpload(uint64_t fence, uint64_t completedFence) {
    if (!m_initialized)
        return;

    // 更新波浪偏移
    float deltaTime = 1.0f / 60.0f;
    for (auto &wp : m_waveParams) {
        float dx = cosf(wp.direction) * wp.speed * deltaTime;
        float dy = sinf(wp.direction) * wp.speed * deltaTime;
        wp.waveOffset.x += dx;
        wp.waveOffset.y += dy;
    }

    // 填充 WaterConstants（使用第一个水体的波浪参数，或默认值）
    WaterConstants waterCB = {};
    waterCB.Time = 0;
    if (!m_waveParams.empty()) {
        const auto &wp = m_waveParams[0];
        waterCB.WaveAmplitude = wp.amplitude;
        waterCB.WaveSpeed = wp.speed;
        waterCB.WaveFrequency = wp.frequency;
    } else {
        waterCB.WaveAmplitude = 0.5f;
        waterCB.WaveSpeed = 1.5f;
        waterCB.WaveFrequency = 2.0f;
    }
    // 折射扰动强度（water.hlsl 屏幕空间折射：UV 偏移 = 滚动正弦梯度 × 本值 × 0.04）
    // 0.45 → 最大约 1.8% 屏宽（1920 下 ≈35px），从水面外观察时扰动明显；
    // 调小更写实、调大更夸张。WaterComponent 暂无对应字段，故先作为 CB 侧常量。
    waterCB.RefractionStrength = 0.45f;
    waterCB.FresnelPower = 2.0f;
    waterCB.FoamIntensity = 0.5f;
    waterCB.FadeRange = m_fadeRange; // 岸线渐隐距离（water.hlsl gFadeRange；0=禁用降级）
    waterCB.UVTiling = m_uvTiling;   // 世界 UV 平铺（water.hlsl gUVTiling；纹理跨块连续）

    // 上传到 RingBuffer
    // 2026-12-02 修复（长跑设备丢失链路的根因）：
    //   此前**从不调用 Reclaim** → `tail` 恒为 0，64B/帧只进不出：64KB 环约 17s 撑满，
    //   失败分支把环翻倍重建（实测日志 65536 → 131072），再过 ~35s 又满 →
    //   AllocateUpload 返回 0 → 水面 pass 以 **CBV 地址 0** 绑定 → GPU 读地址 0 → DEVICE_REMOVED(0x887A0005)。
    //   现在：①分配前按已完成 fence 回收；②失败先再回收重试一次；③仍失败才扩容，且有硬上限；
    //   ④彻底失败时打印 Error 并保持 0，由消费端**跳过水面绘制**（绝不绑地址 0）。
    m_waterBuffer.Reclaim(completedFence);
    m_waterCBAddress = m_waterBuffer.AllocateUpload(&waterCB, sizeof(WaterConstants), fence);
    if (m_waterCBAddress == 0) {
        m_waterBuffer.Reclaim(completedFence); // 完成 fence 可能刚推进（本帧回收晚了一步）
        m_waterCBAddress = m_waterBuffer.AllocateUpload(&waterCB, sizeof(WaterConstants), fence);
    }
    if (m_waterCBAddress == 0 && m_waterBuffer.GetSize() < WATER_BUFFER_MAX_SIZE) {
        uint32_t newSize = m_waterBuffer.GetSize() * 2u;
        if (newSize > WATER_BUFFER_MAX_SIZE)
            newSize = WATER_BUFFER_MAX_SIZE;
        if (newSize <= m_waterBuffer.GetSize())
            newSize = m_waterBuffer.GetSize() + WATER_BUFFER_SIZE;
        Logger::Logger::GetInstance()->Warn(
            "[WaterManager] WaterManager_Buffer 已满（{} B）→ 扩容到 {} B 重试（硬上限 {} B）", m_waterBuffer.GetSize(),
            newSize, WATER_BUFFER_MAX_SIZE);
        m_waterBuffer.Initialize(m_device, newSize, L"WaterManager_Buffer");
        m_waterCBAddress = m_waterBuffer.AllocateUpload(&waterCB, sizeof(WaterConstants), fence);
    }
    if (m_waterCBAddress == 0) {
        static bool s_allocFailedWarned = false;
        if (!s_allocFailedWarned) {
            s_allocFailedWarned = true;
            Logger::Logger::GetInstance()->Error(
                "[WaterManager] 水面常量缓冲分配失败（fence={} completedFence={} ringSize={} allocated={}）→ "
                "跳过水面绘制，直到分配恢复（不再以地址 0 绑定，避免 GPU 页错误）",
                fence, completedFence, m_waterBuffer.GetSize(), m_waterBuffer.GetAllocatedSize());
        }
    }
}

void WaterManager::SetEnvironmentMap(D3D12_GPU_DESCRIPTOR_HANDLE envMapSRV) { m_envMapSRV = envMapSRV; }

} // namespace DX12Engine::World
