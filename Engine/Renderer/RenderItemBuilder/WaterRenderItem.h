#pragma once

#include "Resource/Struct/GeometryHandle.h"
#include <DirectXMath.h>
#include <d3d12.h>

namespace DX12Engine::Renderer {

// ============================================================================
// WaterRenderItem — 水体渲染项
//
// 由 WaterRenderItemBuilder 在 PreRender 阶段构建。
// objectCBAddress 由 FrameSync 回调每帧上传回填（§10.5 数据上传铁律：
// Builder 只填 CPU 侧 worldMatrix/materialIndex，不分配 GPU 资源）。
// waveParamIndex 引用 WaterManager 中的波浪参数。
// ============================================================================
struct WaterRenderItem {
    Resource::GeometryHandle geometryHandle;
    D3D12_GPU_VIRTUAL_ADDRESS objectCBAddress = 0; // FrameSync 上传回填
    DirectX::XMMATRIX worldMatrix;
    uint32_t waveParamIndex = UINT32_MAX;
    uint32_t materialIndex = 0;
    float depth = 0.0f;

    bool IsValid() const { return geometryHandle.IsValid(); }
};

} // namespace DX12Engine::Renderer
