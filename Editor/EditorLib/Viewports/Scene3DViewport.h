#pragma once

#include "Boot/GameContext.h"
#include "Renderer/FrameResources/WindowFrameResources.h"
#include <d3d12.h>
#include <cstdint>
#include <memory>
#include <wrl/client.h>

namespace DX12Engine::Renderer {
class SkyRenderer;
}

// ========================================================================
// Scene3DViewport — 3D 视口（**单例**，V1：视口位置化第一步）
//
// 定位（见 Docs/architecture/editor/EditorAbstraction.md §四）：
//   视口 = **位置**，按内容介质分（3D / 文本 / 音频）。3D 视口持有全部 3D 渲染能力，
//   **与编辑器无关** —— `SceneEditor` 与 `CharacterEditor` 共用同一个实例，
//   切换会话只改它渲染哪个 World（后续 W1 落地时接 `SetWorld`）。
//
// 为什么是单例（用户 2026-12-04 定案）：
//   - RT 只有一份 → 无论开几个会话，显存占用恒定；
//   - resize 只有一处；
//   - 相机状态因此**必须**存在 session 快照里（不再随编辑器实例）。
//
// 本类职责（从原 EditorViewport 整体搬入）：
//   - 离屏 RT（`WindowFrameResources`：G-buffer 6 槽 / SceneColor / Depth）
//   - HDR → LDR 输出靶 + ImGui 输出 SRV
//   - `SkyRenderer` + 渲染系统注册（Clear / Skybox）
//   - resize 防抖
//
// 过渡期说明（V1b）：`EditorViewport` 退化为薄壳并把全部 getter 转发到这里，
//   因此 ~10 处渲染系统的 `GetRTVHandle()/GetGBufferRTVs()/...` 调用点**零改动**。
// ========================================================================

class Scene3DViewport {
public:
    /// 进程唯一实例（多窗口安全：单进程只有一套 3D 输出靶）
    static Scene3DViewport &Get();

    Scene3DViewport(const Scene3DViewport &) = delete;
    Scene3DViewport &operator=(const Scene3DViewport &) = delete;

    /// 初始化（幂等：已初始化则直接返回 true）
    bool Initialize(DX12Engine::Boot::GameContext *context, uint32_t width = 1280, uint32_t height = 720);
    void Shutdown();
    bool IsInitialized() const { return m_initialized; }

    /// 视口尺寸变化（防抖：连续两次同尺寸请求才重建）
    void OnResize(uint32_t width, uint32_t height);

    // ── 输出 ──
    /// 获取输出 SRV（供 EditorLayout::DrawViewport 使用）
    D3D12_GPU_DESCRIPTOR_HANDLE GetOutputSRV() const { return m_outputSRV; }

    // ── HDR LDR 输出靶（Tonemap pass 的 RTV 与 ImGui 采样源）──
    ID3D12Resource *GetLdrOutputResource() const { return m_ldrColor.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE GetLdrOutputRTV() const { return m_ldrRtvHandle; }
    D3D12_GPU_DESCRIPTOR_HANDLE GetLdrOutputSRV() const { return m_ldrSrvHandle; }

    /// SceneColor SRV（EditorViewport 堆——水面反射交点采样等 PS 用；与 GetOutputSRV 不同：
    /// m_outputSRV 由 DebugUIManager（ImGui 堆）分配，仅用于 ImGui 显示）
    D3D12_GPU_DESCRIPTOR_HANDLE GetSceneColorSRV() const {
        return m_windowResources ? m_windowResources->GetSceneColorSRV() : D3D12_GPU_DESCRIPTOR_HANDLE{};
    }

    /// 预水场景颜色快照资源（SSR 采样源拷贝目标，屏障用）
    ID3D12Resource *GetPreWaterSceneColorResource() const {
        return m_windowResources ? m_windowResources->GetPreWaterSceneColorResource() : nullptr;
    }

    /// 预水场景颜色快照 SRV（水面 SSR 反射采样源）
    D3D12_GPU_DESCRIPTOR_HANDLE GetPreWaterSceneColorSRV() const {
        return m_windowResources ? m_windowResources->GetPreWaterSceneColorSRV() : D3D12_GPU_DESCRIPTOR_HANDLE{};
    }

    // ── 以下委托给 WindowFrameResources ──
    D3D12_CPU_DESCRIPTOR_HANDLE GetRTVHandle() const {
        return m_windowResources ? m_windowResources->GetSceneColorRTV() : D3D12_CPU_DESCRIPTOR_HANDLE{};
    }
    D3D12_CPU_DESCRIPTOR_HANDLE GetDSVHandle() const {
        return m_windowResources ? m_windowResources->GetDSV() : D3D12_CPU_DESCRIPTOR_HANDLE{};
    }
    ID3D12Resource *GetSceneColorResource() const {
        return m_windowResources ? m_windowResources->GetSceneColorResource() : nullptr;
    }
    ID3D12Resource *GetDepthResource() const {
        return m_windowResources ? m_windowResources->GetDepthResource() : nullptr;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE GetDepthSRV() const {
        return m_windowResources ? m_windowResources->GetDepthSRV() : D3D12_GPU_DESCRIPTOR_HANDLE{};
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE *GetGBufferRTVs() const { return m_gbufferRtvHandles; }
    ID3D12Resource *GetGBufferResource(int i) const {
        return m_windowResources ? m_windowResources->GetGBufferResource(i) : nullptr;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE GetGBufferSRV(int i) const {
        return m_windowResources ? m_windowResources->GetGBufferSRV(i) : D3D12_GPU_DESCRIPTOR_HANDLE{};
    }

    uint32_t GetWidth() const { return m_width; }
    uint32_t GetHeight() const { return m_height; }

private:
    Scene3DViewport() = default;
    ~Scene3DViewport() = default; // 不在此 Shutdown：静态析构可能晚于 D3D 拆除，由显式调用负责

    bool CreateRenderTarget(uint32_t width, uint32_t height);
    void DestroyRenderTarget();
    void AllocateOutputSRV();
    void FreeOutputSRV();
    bool CreateLdrOutput(uint32_t width, uint32_t height);
    void ReleaseLdrOutput();
    bool CreateRenderResources();
    void DestroyRenderResources();
    void RegisterRenderSystems();
    void SyncGbufferRtvHandles();

    DX12Engine::Boot::GameContext *m_context = nullptr;

    // ── 窗口帧资源（统一管理 G-buffer、SceneColor、DepthStencil）──
    std::unique_ptr<DX12Engine::Renderer::WindowFrameResources> m_windowResources;

    // ── ImGui 输出 SRV（Editor 特有，不由 WindowFrameResources 管理）──
    D3D12_CPU_DESCRIPTOR_HANDLE m_srvCpu = {};
    D3D12_GPU_DESCRIPTOR_HANDLE m_srvGpu = {};
    D3D12_GPU_DESCRIPTOR_HANDLE m_outputSRV = {};

    Microsoft::WRL::ComPtr<ID3D12Resource> m_ldrColor;
    uint32_t m_ldrRtvSlot = UINT32_MAX;
    uint32_t m_ldrSrvSlot = UINT32_MAX;
    D3D12_CPU_DESCRIPTOR_HANDLE m_ldrRtvHandle = {};
    D3D12_GPU_DESCRIPTOR_HANDLE m_ldrSrvHandle = {};

    // ── G-buffer RTV 句柄缓存（供 GetGBufferRTVs() 返回数组指针）──
    D3D12_CPU_DESCRIPTOR_HANDLE m_gbufferRtvHandles[6] = {};

    // ── 天空渲染器 ──
    std::unique_ptr<DX12Engine::Renderer::SkyRenderer> m_skyRenderer;

    uint32_t m_width = 0;
    uint32_t m_height = 0;

    // ── 防抖 resize（等子窗口调整事件停止后再重建） ──
    uint32_t m_pendingWidth = 0;
    uint32_t m_pendingHeight = 0;

    bool m_initialized = false;
};
