#pragma once

#include "Renderer/FrameResources/Struct/FrameResourceTypes.h"
#include "Renderer/RenderItemBuilder/RenderItemCommon.h"
#include <DirectXMath.h>
#include <d3d12.h>

namespace DX12Engine::Renderer {

// ============================================================================
// 蒙皮渲染项 — 走独立 SkinnedRenderer，带骨骼缓冲区地址
// §4.2a 组合约束：公共字段在 RenderItemCommon，差异字段（boneBufferAddress）留在本类型
// ============================================================================
struct SkinnedRenderItem : RenderItemCommon {

    D3D12_GPU_VIRTUAL_ADDRESS boneBufferAddress = 0; // 骨骼矩阵 GPU 地址（差异字段）

    bool IsValid() const { return geometryHandle.IsValid() && instanceCount > 0; }

    static SkinnedRenderItem Create(Resource::GeometryHandle geometry, uint32_t materialIdx,
                                    D3D12_GPU_VIRTUAL_ADDRESS instBuffer, D3D12_GPU_VIRTUAL_ADDRESS boneBufferAddr,
                                    uint32_t instCount, uint32_t idxCount = 0, uint32_t startIdx = 0,
                                    int32_t startVtx = 0) {
        SkinnedRenderItem item;
        item.geometryHandle = geometry;
        item.materialIndex = materialIdx;
        item.instanceBuffer = instBuffer;
        item.boneBufferAddress = boneBufferAddr;
        item.instanceCount = instCount;
        item.indexCount = idxCount;
        item.startIndex = startIdx;
        item.startVertex = startVtx;
        return item;
    }
};

} // namespace DX12Engine::Renderer
