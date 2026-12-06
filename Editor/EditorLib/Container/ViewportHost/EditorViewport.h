#pragma once

#include "Boot/GameContext.h"
#include "Renderer/FrameResources/WindowFrameResources.h" // 过渡期保留：部分消费方依赖此头里的 kGBufferCount 等定义
#include <cstdint>
#include <d3d12.h>

// ========================================================================
// EditorViewport — 视口位置（过渡形态，V1b）
//
// 3D 渲染能力已整体迁移到 `Viewports/Scene3DViewport` 单例（V1a）。本类只保留：
//   - 位置与尺寸（供 ImGui 布局 / 工具栏定位）
//   - resize 通知（转发给单例，单例内部做防抖）
//   - 全部句柄 getter **原样转发** → 因此 ~10 处渲染系统的调用点**零改动**
//
// 与用户定案的关系（Docs/architecture/editor/EditorAbstraction.md §四）：
//   视口 = 位置；3D 视口是**单例**，`SceneEditor` 与 `CharacterEditor` 共用同一个实例，
//   切换会话只改它渲染哪个 World（W1 落地时接 `SetWorld`）。
//
// 下一步（V2）：本类进一步退化为 `ViewportHost`（只保位置/尺寸/焦点），
//   内容按介质由 `IViewportContent` 提供（3D / 文本 / 音频）。
// ========================================================================

namespace EditorUI {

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
    D3D12_GPU_DESCRIPTOR_HANDLE GetOutputSRV() const;

    // ── HDR LDR 输出靶（Tonemap pass 的 RTV 与 ImGui 采样源）──
    ID3D12Resource *GetLdrOutputResource() const;
    D3D12_CPU_DESCRIPTOR_HANDLE GetLdrOutputRTV() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetLdrOutputSRV() const;

    /// SceneColor SRV（EditorViewport 堆——供渲染系统绑定；注意与 GetOutputSRV 不同堆）
    D3D12_GPU_DESCRIPTOR_HANDLE GetSceneColorSRV() const;

    /// 预水场景颜色快照资源 / SRV（SSR 采样源）
    ID3D12Resource *GetPreWaterSceneColorResource() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetPreWaterSceneColorSRV() const;

    // ── 以下句柄透传给渲染管线系统 ──
    D3D12_CPU_DESCRIPTOR_HANDLE GetRTVHandle() const;
    D3D12_CPU_DESCRIPTOR_HANDLE GetDSVHandle() const;
    ID3D12Resource *GetSceneColorResource() const;
    ID3D12Resource *GetDepthResource() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetDepthSRV() const;

    const D3D12_CPU_DESCRIPTOR_HANDLE *GetGBufferRTVs() const;
    ID3D12Resource *GetGBufferResource(int i) const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetGBufferSRV(int i) const;

    uint32_t GetWidth() const;
    uint32_t GetHeight() const;

private:
    DX12Engine::Boot::GameContext *m_context;
};

} // namespace EditorUI
