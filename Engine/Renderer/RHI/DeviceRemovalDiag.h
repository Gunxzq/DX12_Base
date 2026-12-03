#pragma once

// 2026-12-02：设备移除（DXGI_ERROR_DEVICE_REMOVED = 0x887A0005）第一因诊断。
//
// 背景：`engine.log` 出现 10580 条 `Map failed: hr=0x887A0005`，但**代码里从未记录
//   `ID3D12Device::GetDeviceRemovedReason()`** → 只能看到"已移除"，看不到"为什么移除"。
//   而一旦设备移除，后续所有 Map/GBV 报错都是**后果噪声**，会把排查引向错误方向。
//
// 用法：在任何 FAILED(hr) 且 hr 可能是移除的分支里调用一次：
//     if (hr == DXGI_ERROR_DEVICE_REMOVED) LogDeviceRemovedReasonOnce(device, "CullingResourceManager/ZeroCounts");

#include <d3d12.h>
#include <dxgi.h>
#include <mutex>
#include <string>

#include "Logger/Logger.h"

namespace DX12Engine::Renderer::Detail {

inline const char *DeviceRemovedReasonName(HRESULT reason) {
    switch (reason) {
    case S_OK:
        return "S_OK(未被移除)";
    case DXGI_ERROR_DEVICE_HUNG:
        return "DEVICE_HUNG(GPU 挂起：命令死循环/越界读/等待永不满足)";
    case DXGI_ERROR_DEVICE_REMOVED:
        return "DEVICE_REMOVED(已被重置)";
    case DXGI_ERROR_DEVICE_RESET:
        return "DEVICE_RESET(驱动重置)";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
        return "DRIVER_INTERNAL_ERROR(驱动内部错误)";
    case DXGI_ERROR_INVALID_CALL:
        return "INVALID_CALL(非法调用：非法 API 参数/状态)";
    case E_OUTOFMEMORY:
        return "OUT_OF_MEMORY(显存/内存不足)";
    case E_INVALIDARG:
        return "INVALID_ARG(非法参数)";
    default:
        return "未知";
    }
}

/// 只打印**第一次**（后续重复的设备移除不再刷屏）。
/// `site` 传调用点名称，便于定位是哪一处最先发现移除。
inline void LogDeviceRemovedReasonOnce(ID3D12Device *device, const char *site) {
    static std::once_flag once;
    std::call_once(once, [device, site]() {
        HRESULT reason = (device != nullptr) ? device->GetDeviceRemovedReason() : E_FAIL;
        Logger::Logger::GetInstance()->Error(
            "[DeviceRemoved][第一因] site={} GetDeviceRemovedReason=0x{:08X} → {}（此后的 Map/GBV 报错均为后果噪声，"
            "请以此条为准排查首次故障点）",
            site, static_cast<unsigned>(reason), DeviceRemovedReasonName(reason));
    });
}

} // namespace DX12Engine::Renderer::Detail
