#pragma once

#include "Renderer/FrameResources/Struct/FrameResourceTypes.h"
#include "Renderer/RenderItemBuilder/RenderItemCommon.h"
#include <DirectXMath.h>
#include <d3d12.h>

namespace DX12Engine::Renderer {

// ============================================================================
// 渲染项 - 统一实例化模式（单物体 instanceCount=1）
// §4.2 渲染项自包含：VB/IB 地址等由 Builder 构建时固化，Draw 阶段零查询
// §4.2a 组合约束：公共字段在 RenderItemCommon，差异字段（probeIndex）留在本类型
// ============================================================================
struct OpaqueRenderItem : RenderItemCommon {

    uint32_t probeIndex = UINT32_MAX; // 反射探针索引 (UINT32_MAX = 无反射)

    bool IsValid() const { return geometryHandle.IsValid() && instanceCount > 0; }

    // 工厂方法
    static OpaqueRenderItem Create(Resource::GeometryHandle geometry, uint32_t materialIdx,
                                   D3D12_GPU_VIRTUAL_ADDRESS instBuffer, uint32_t instCount,
                                   uint32_t probeIdx = UINT32_MAX, uint32_t startIdx = 0, int32_t startVtx = 0,
                                   uint32_t idxCount = 0, D3D12_GPU_VIRTUAL_ADDRESS vbAddr = 0, uint32_t vbStride_ = 0,
                                   uint32_t vbSize = 0, D3D12_GPU_VIRTUAL_ADDRESS ibAddr = 0, uint32_t ibSize = 0,
                                   DXGI_FORMAT idxFmt = DXGI_FORMAT_UNKNOWN,
                                   D3D12_PRIMITIVE_TOPOLOGY topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
        OpaqueRenderItem item;
        item.geometryHandle = geometry;
        item.materialIndex = materialIdx;
        item.instanceBuffer = instBuffer;
        item.instanceCount = instCount;
        item.probeIndex = probeIdx;
        item.startIndex = startIdx;
        item.startVertex = startVtx;
        item.indexCount = idxCount;
        item.vbAddress = vbAddr;
        item.vbStride = vbStride_;
        item.vbSizeBytes = vbSize;
        item.ibAddress = ibAddr;
        item.ibSizeBytes = ibSize;
        item.indexFormat = idxFmt;
        item.topology = topo;
        return item;
    }
};

} // namespace DX12Engine::Renderer
