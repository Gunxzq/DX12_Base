#pragma once

#include "Boot/GameContext.h"
#include "Renderer/WindowFrameResources.h"
#include <d3d12.h>
#include <wrl/client.h>

namespace DX12Engine::ECS {
class Registry;
}
namespace DX12Engine::Renderer {
class SkyRenderer;
}
namespace DX12Engine::Scheduler {
struct MessageContext;
}

// ========================================================================
// EditorViewport — 编辑器视口预览渲染器
//
// 职责：
//   - 管理离屏 RT（通过 WindowFrameResources 统一管理）
//   - 分配 ImGui 输出 SRV
//   - 注册 SkyboxRenderSystem + GridRenderSystem
//
// 注意：离屏 RT 依赖窗口尺寸，resize 时通过 WindowFrameResources 统一重建，
//       使用直接 CreateCommittedResource 模式（不经过 RenderTargetPool）。
//       RenderTargetPool 仅适用于尺寸无关的持久资源（如阴影贴图、反射探针）。
// ========================================================================

class EditorViewport {
public:
    explicit EditorViewport(DX12Engine::Boot::GameContext *context);
    ~EditorViewport();

    EditorViewport(const EditorViewport &) = delete;
    EditorViewport &operator=(const EditorViewport &) = delete;

    bool Initialize();
    void Shutdown();

    void OnResize(uint32_t width, uint32_t height);

    /// 获取输出 SRV（供 EditorLayout::DrawViewport 使用）
    D3D12_GPU_DESCRIPTOR_HANDLE GetOutputSRV() const { return m_outputSRV; }

    // ── HDR LDR 输出靶（Tonemap pass 的 RTV 与 ImGui 采样源）──
    ID3D12Resource *GetLdrOutputResource() const { return m_ldrColor.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE GetLdrOutputRTV() const { return m_ldrRtvHandle; }
    D3D12_GPU_DESCRIPTOR_HANDLE GetLdrOutputSRV() const { return m_ldrSrvHandle; }

    /// 获取 SceneColor SRV（EditorViewport 堆——水面反射交点采样等 PS 用；注意与 GetOutputSRV 不同：
    /// m_outputSRV 由 DebugUIManager（ImGui 堆）分配，仅用于 ImGui 显示；本方法返回 WindowFrameResources
    /// 的 SceneColor SRV（EditorViewport 堆），供渲染系统绑定（规则 17：句柄必须与 SetDescriptorHeaps 同堆））
    D3D12_GPU_DESCRIPTOR_HANDLE GetSceneColorSRV() const {
        return m_windowResources ? m_windowResources->GetSceneColorSRV() : D3D12_GPU_DESCRIPTOR_HANDLE{};
    }

    /// 获取预水场景颜色快照资源（SSR 采样源拷贝目标，屏障用；EditorViewport 堆，2026-08-12）
    ID3D12Resource *GetPreWaterSceneColorResource() const {
        return m_windowResources ? m_windowResources->GetPreWaterSceneColorResource() : nullptr;
    }

    /// 获取预水场景颜色快照 SRV（水面 SSR 反射采样源——水画前从 SceneColor 拷贝，断开自反馈回响）
    D3D12_GPU_DESCRIPTOR_HANDLE GetPreWaterSceneColorSRV() const {
        return m_windowResources ? m_windowResources->GetPreWaterSceneColorSRV() : D3D12_GPU_DESCRIPTOR_HANDLE{};
    }

    // ── 以下方法委托给 WindowFrameResources ──

    /// 获取场景颜色 RTV 句柄（供渲染管线系统使用）
    D3D12_CPU_DESCRIPTOR_HANDLE GetRTVHandle() const {
        return m_windowResources ? m_windowResources->GetSceneColorRTV() : D3D12_CPU_DESCRIPTOR_HANDLE{};
    }

    /// 获取深度缓冲 DSV 句柄（供渲染管线系统使用）
    D3D12_CPU_DESCRIPTOR_HANDLE GetDSVHandle() const {
        return m_windowResources ? m_windowResources->GetDSV() : D3D12_CPU_DESCRIPTOR_HANDLE{};
    }

    /// 获取场景颜色资源指针（供 ResourceBarrier 使用）
    ID3D12Resource *GetSceneColorResource() const {
        return m_windowResources ? m_windowResources->GetSceneColorResource() : nullptr;
    }

    /// 获取深度缓冲资源指针（供 ResourceBarrier 使用）
    ID3D12Resource *GetDepthResource() const {
        return m_windowResources ? m_windowResources->GetDepthResource() : nullptr;
    }

    /// 获取深度缓冲 SRV GPU 句柄（供水渲染岸线渐隐等采样）
    D3D12_GPU_DESCRIPTOR_HANDLE GetDepthSRV() const {
        return m_windowResources ? m_windowResources->GetDepthSRV() : D3D12_GPU_DESCRIPTOR_HANDLE{};
    }

    /// 获取 G-buffer RTV 句柄数组（供 OpaqueRenderSystem 绑定）
    const D3D12_CPU_DESCRIPTOR_HANDLE *GetGBufferRTVs() const { return m_gbufferRtvHandles; }

    /// 获取 G-buffer 资源指针数组（供 ResourceBarrier 使用）
    ID3D12Resource *GetGBufferResource(int i) const {
        return m_windowResources ? m_windowResources->GetGBufferResource(i) : nullptr;
    }

    /// 获取 G-buffer SRV GPU 句柄（供 LightingRenderer 绑定）
    D3D12_GPU_DESCRIPTOR_HANDLE GetGBufferSRV(int i) const {
        return m_windowResources ? m_windowResources->GetGBufferSRV(i) : D3D12_GPU_DESCRIPTOR_HANDLE{};
    }

    uint32_t GetWidth() const { return m_width; }
    uint32_t GetHeight() const { return m_height; }

private:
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

    DX12Engine::Boot::GameContext *m_context;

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
    D3D12_CPU_DESCRIPTOR_HANDLE m_gbufferRtvHandles[6] = {}; // G-buffer 6 槽（含 Velocity，P3）

    // ── 渲染器 ──
    std::unique_ptr<DX12Engine::Renderer::SkyRenderer> m_skyRenderer;

    uint32_t m_width = 0;
    uint32_t m_height = 0;

    // ── 防抖 resize（等子窗口调整事件停止后再重建） ──
    uint32_t m_pendingWidth = 0;
    uint32_t m_pendingHeight = 0;

    bool m_initialized = false;
};
