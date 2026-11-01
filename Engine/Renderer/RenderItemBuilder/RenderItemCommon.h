// RenderItemCommon.h
#pragma once

#include "Resource/Struct/GeometryHandle.h"
#include <cstdint>
#include <d3d12.h>

namespace DX12Engine::Renderer {

// ============================================================================
// 渲染项公共字段（§4.2a 组合约束定案：公共字段提升 + 类型隔离）
//
// 设计来源：RendererDataDriven.md §4.2（渲染项自包含）、§4.2a（组合约束）
//
// 说明：
//   - 所有渲染项（Opaque/Skinned/...）共享的公共字段提升到本基类
//   - §4.2 自包含字段（VB/IB 地址/格式）在基类：ApplyBindList/Draw 辅助只依赖公共字段，泛型复用
//   - 差异字段（probeIndex/boneBufferAddress）留在各自派生类型——类型隔离 = 组合约束
//   - 组合约束双保险：TRenderQueue<T> 类型层（编译期）+ RendererPairing 配对表（注册期，§4.2a）
// ============================================================================

struct RenderItemCommon {
    // 子网格区间（该材质槽覆盖的索引段；定案 7.2a：同材质多段聚合到一桶，ExecuteIndirect 多命令一次提交）
    struct SubMeshRange {
        uint32_t startIndex = 0;
        uint32_t indexCount = 0;
    };

    Resource::GeometryHandle geometryHandle;      // 校验/诊断，Draw 不依赖
    uint32_t materialIndex = 0;                   // 材质 GPU 索引
    D3D12_GPU_VIRTUAL_ADDRESS instanceBuffer = 0; // InstanceData 数组 GPU 地址（FrameSync 填充）
    uint32_t instanceCount = 0;                   // 实例数量（单物体=1）
    uint32_t startIndex = 0;                      // 首段索引缓冲起始偏移（兼容单段路径）
    int32_t startVertex = 0;                      // 仅记录（恒 0，§2.3），不参与绘制
    uint32_t indexCount = 0;                      // 首段绘制索引数（0 = 使用 mesh->indexCount）

    // ── §4.2 渲染项自包含：Builder 构建时解析，Draw 阶段零查询 ──
    D3D12_GPU_VIRTUAL_ADDRESS vbAddress = 0; // VertexBuffer GPU 地址
    uint32_t vbStride = 0;                   // 顶点步长
    uint32_t vbSizeBytes = 0;                // 顶点缓冲字节数（vertexCount × stride）
    D3D12_GPU_VIRTUAL_ADDRESS ibAddress = 0; // IndexBuffer GPU 地址
    uint32_t ibSizeBytes = 0;                // 索引缓冲字节数
    DXGI_FORMAT indexFormat = DXGI_FORMAT_UNKNOWN;
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
};

} // namespace DX12Engine::Renderer
