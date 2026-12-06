#include "Container/ViewportHost/EditorViewport.h"

#include "Viewports/Scene3DViewport.h"

using namespace DX12Engine;

namespace EditorUI {

// ========================================================================
// EditorViewport — 视口位置的薄壳（V1b）
//   全部实现转发给 `Scene3DViewport` 单例（V1a 已搬走渲染能力）。
//   这样 ~10 处渲染系统的 `GetRTVHandle()/GetGBufferRTVs()/...` 调用点**零改动**。
// ========================================================================

EditorViewport::EditorViewport(Boot::GameContext *context) : m_context(context) {}

EditorViewport::~EditorViewport() { Shutdown(); }

bool EditorViewport::Initialize() { return Scene3DViewport::Get().Initialize(m_context); }

void EditorViewport::Shutdown() { Scene3DViewport::Get().Shutdown(); }

void EditorViewport::OnResize(uint32_t width, uint32_t height) { Scene3DViewport::Get().OnResize(width, height); }

// ── 输出 ──

D3D12_GPU_DESCRIPTOR_HANDLE EditorViewport::GetOutputSRV() const { return Scene3DViewport::Get().GetOutputSRV(); }

ID3D12Resource *EditorViewport::GetLdrOutputResource() const {
    return Scene3DViewport::Get().GetLdrOutputResource();
}

D3D12_CPU_DESCRIPTOR_HANDLE EditorViewport::GetLdrOutputRTV() const {
    return Scene3DViewport::Get().GetLdrOutputRTV();
}

D3D12_GPU_DESCRIPTOR_HANDLE EditorViewport::GetLdrOutputSRV() const {
    return Scene3DViewport::Get().GetLdrOutputSRV();
}

D3D12_GPU_DESCRIPTOR_HANDLE EditorViewport::GetSceneColorSRV() const {
    return Scene3DViewport::Get().GetSceneColorSRV();
}

ID3D12Resource *EditorViewport::GetPreWaterSceneColorResource() const {
    return Scene3DViewport::Get().GetPreWaterSceneColorResource();
}

D3D12_GPU_DESCRIPTOR_HANDLE EditorViewport::GetPreWaterSceneColorSRV() const {
    return Scene3DViewport::Get().GetPreWaterSceneColorSRV();
}

// ── 渲染管线句柄 ──

D3D12_CPU_DESCRIPTOR_HANDLE EditorViewport::GetRTVHandle() const { return Scene3DViewport::Get().GetRTVHandle(); }

D3D12_CPU_DESCRIPTOR_HANDLE EditorViewport::GetDSVHandle() const { return Scene3DViewport::Get().GetDSVHandle(); }

ID3D12Resource *EditorViewport::GetSceneColorResource() const {
    return Scene3DViewport::Get().GetSceneColorResource();
}

ID3D12Resource *EditorViewport::GetDepthResource() const { return Scene3DViewport::Get().GetDepthResource(); }

D3D12_GPU_DESCRIPTOR_HANDLE EditorViewport::GetDepthSRV() const { return Scene3DViewport::Get().GetDepthSRV(); }

const D3D12_CPU_DESCRIPTOR_HANDLE *EditorViewport::GetGBufferRTVs() const {
    return Scene3DViewport::Get().GetGBufferRTVs();
}

ID3D12Resource *EditorViewport::GetGBufferResource(int i) const {
    return Scene3DViewport::Get().GetGBufferResource(i);
}

D3D12_GPU_DESCRIPTOR_HANDLE EditorViewport::GetGBufferSRV(int i) const {
    return Scene3DViewport::Get().GetGBufferSRV(i);
}

uint32_t EditorViewport::GetWidth() const { return Scene3DViewport::Get().GetWidth(); }

uint32_t EditorViewport::GetHeight() const { return Scene3DViewport::Get().GetHeight(); }

} // namespace EditorUI
