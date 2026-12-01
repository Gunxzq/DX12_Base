#include "OpaqueRenderer.h"
#include "Common/d3dUtil.h"
#include "ECS/Core/Components.h"
#include "Logger/Logger.h" // 诊断日志完整定义（2026-08-09；RendererInstance 无 GetLogging 接口）
#include "Renderer/PipelineLayer/BindSlot.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/RHI/DepthConvention.h" // Reversed-Z 投影封装（禁止直接调 XMMatrix*LH）
#include "Renderer/RenderItemBuilder/OpaqueRenderItemBuilder.h" // OpaqueIndirectCommand + BuildOpaqueIndirectCommandSignatureDesc（2026-08-18 无桶流程：命令结构归属构建器）
#include "Renderer/Utils/GeometryGenerator.h"
#include "Renderer/Utils/ShaderUtils.h"
#include "Resource/Geometry/TriangleMesh.h"
#include "Resource/GpuResourceManager.h"
#include "Resource/Manager/GeometryResourceManager.h"
#include <DirectXMath.h>
#include <entt/entt.hpp>

using namespace DirectX;
using namespace DX12Engine::ECS;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;

namespace DX12Engine::Renderer {

// ========================================================================
// 生命周期管理
// ========================================================================

void OpaqueRenderer::SetDeviceContext(D3D12DeviceContext *context) {
    m_context = context;
    m_rendererMgr.SetDeviceContext(context); // §2.2b：渲染器管理器绑定设备
}

void OpaqueRenderer::Initialize() {
    if (!m_context) {
        throw std::runtime_error("OpaqueRenderer: Device context not set before Initialize");
    }

    // §2.2b：渲染器管理器读取配置 → 初始化 → 驻留（opaque.renderer.json → RendererInstance）
    m_rendererInstance = m_rendererMgr.AddRenderer("opaque");
    if (!m_rendererInstance) {
        ErrorReporter::Fatal("OpaqueRenderer: RendererManager failed to AddRenderer(\"opaque\") "
                             "(Content/Renderers/opaque.renderer.json)");
        return;
    }

    // 编译顶点着色器（G-buffer PSO 共用）
    {
        UINT compileFlags =
            D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION | D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES;
        Microsoft::WRL::ComPtr<ID3DBlob> errors = nullptr;
        HRESULT hr = CompileShaderFromFile(L"Shaders/color.hlsl", "VS", "vs_5_1", compileFlags, m_vsBlob, &errors);
        if (FAILED(hr)) {
            if (errors) {
                const char *errMsg = reinterpret_cast<const char *>(errors->GetBufferPointer());
                OutputDebugStringA("=== VS COMPILATION ERROR ===\n");
                OutputDebugStringA(errMsg);
                OutputDebugStringA("============================\n");
            }
            throw std::runtime_error("OpaqueRenderer: Failed to compile Vertex Shader");
        }
    }

    LoadGBufferShader();

    if (!m_vsBlob || !m_psGBufferBlob) {
        ErrorReporter::Fatal("OpaqueRenderer: Failed to load shaders");
    }

    CreateGBufferRootSignature();
    CreateGBufferPSO();
    CreateIndirectCommandSignature();

    const auto &viewport = m_context->GetViewport();
    OnResize(static_cast<uint32_t>(viewport.Width), static_cast<uint32_t>(viewport.Height));

    OutputDebugStringW(L"[INFO] OpaqueRenderer initialized (GBuffer only)\n");
}

void OpaqueRenderer::OnResize(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) {
        return;
    }

    float aspectRatio = static_cast<float>(width) / static_cast<float>(height);
    m_projectionMatrix = Depth::PerspectiveFovLH(XM_PIDIV4, aspectRatio, 1.0f, 1000.0f);
}

void OpaqueRenderer::Update(float deltaTime) {
    // 当前示例中不需要每帧更新逻辑
}

// ========================================================================
// G-buffer 渲染接口
// ========================================================================

void OpaqueRenderer::BeginFrameGBuffer(CommandList &cmdList, D3D12_GPU_VIRTUAL_ADDRESS passConstantsAddress,
                                       D3D12_GPU_DESCRIPTOR_HANDLE materialBufferSRV,
                                       D3D12_GPU_DESCRIPTOR_HANDLE textureHeapStart) {
    if (!m_gbufferPSO || !m_gbufferRootSignature)
        return;

    // 线框诊断模式（2026-08-09）：m_wireframeMode=true 时用线框变体 PSO——
    // 保持着色器/拓扑，仅光栅化画线框（验证"实体丢失 vs 材质错误"）
    cmdList.Get()->SetPipelineState(m_wireframeMode && m_wireframePSO ? m_wireframePSO.Get() : m_gbufferPSO.Get());
    cmdList.Get()->SetGraphicsRootSignature(m_gbufferRootSignature.Get());

    // L2 落地（§2.2 passBinds）：静态绑定列表 + 应用
    BindList passBinds;
    passBinds.Add(BindValue::CBV(BindSlot::PassConstants, passConstantsAddress));
    if (materialBufferSRV.ptr != 0)
        passBinds.Add(BindValue::Table(BindSlot::MaterialBuffer, materialBufferSRV));
    if (textureHeapStart.ptr != 0)
        passBinds.Add(BindValue::Table(BindSlot::TextureHeap, textureHeapStart));
    m_rendererInstance->ApplyBindList(cmdList, passBinds);
}

void OpaqueRenderer::DrawInstancedGBuffer(CommandList &cmdList, GeometryHandle geometryHandle,
                                          D3D12_GPU_VIRTUAL_ADDRESS instanceBufferAddress, uint32_t instanceCount,
                                          uint32_t startIndex, int32_t startVertex, uint32_t indexCount,
                                          D3D12_GPU_VIRTUAL_ADDRESS vbAddress, uint32_t vbStride, uint32_t vbSizeBytes,
                                          D3D12_GPU_VIRTUAL_ADDRESS ibAddress, uint32_t ibSizeBytes,
                                          DXGI_FORMAT indexFormat, D3D12_PRIMITIVE_TOPOLOGY topology) {
    // §4.2 渲染项自包含：Builder 已固化 VB/IB 地址时零查询直接消费（无 GetGeometry/GetResource）
    if (vbAddress != 0 && ibAddress != 0) {
        D3D12_VERTEX_BUFFER_VIEW vbView = {vbAddress, vbSizeBytes, vbStride};
        D3D12_INDEX_BUFFER_VIEW ibView = {ibAddress, ibSizeBytes, indexFormat};
        cmdList.Get()->IASetVertexBuffers(0, 1, &vbView);
        cmdList.Get()->IASetIndexBuffer(&ibView);
        cmdList.Get()->IASetPrimitiveTopology(topology);

        // L2 落地（§2.2 itemBinds）：Draw 级差异绑定
        BindList itemBinds;
        itemBinds.Add(BindValue::SRV(BindSlot::InstanceBuffer, instanceBufferAddress));
        m_rendererInstance->ApplyBindList(cmdList, itemBinds);

        uint32_t actualIndexCount =
            indexCount > 0 ? indexCount : (ibSizeBytes / (indexFormat == DXGI_FORMAT_R32_UINT ? 4u : 2u));
        // BaseVertexLocation 恒为 0：dxmesh 索引已绝对化，startVertex 仅记录不参与绘制（见 SubMeshMaterialSlots.md
        // §2.3）
        (void)startVertex;
        cmdList.Get()->DrawIndexedInstanced(actualIndexCount, instanceCount, startIndex, 0, 0);
        return;
    }

    // 过渡兼容：vbAddress == 0（旧调用方未传渲染项字段）→ 回退旧查询路径
    if (!m_geometryManager)
        return;

    const auto *base = m_geometryManager->GetGeometryBase(geometryHandle);
    if (!base || !base->isGpuReady)
        return;

    auto &gpuMgr = GpuResourceManager::GetInstance();
    ID3D12Resource *vb = gpuMgr.GetResource(base->vertexBufferHandle);
    ID3D12Resource *ib = gpuMgr.GetResource(base->indexBufferHandle);
    if (!vb || !ib)
        return;

    D3D12_VERTEX_BUFFER_VIEW vbView = {vb->GetGPUVirtualAddress(), (UINT)(base->vertexCount * base->vertexStride),
                                       base->vertexStride};
    D3D12_INDEX_BUFFER_VIEW ibView = {ib->GetGPUVirtualAddress(),
                                      (UINT)(base->indexCount * (base->indexFormat == DXGI_FORMAT_R32_UINT ? 4 : 2)),
                                      base->indexFormat};
    cmdList.Get()->IASetVertexBuffers(0, 1, &vbView);
    cmdList.Get()->IASetIndexBuffer(&ibView);
    cmdList.Get()->IASetPrimitiveTopology(base->topology);

    // L2 落地（§2.2 itemBinds）：Draw 级差异绑定
    BindList itemBinds;
    itemBinds.Add(BindValue::SRV(BindSlot::InstanceBuffer, instanceBufferAddress));
    m_rendererInstance->ApplyBindList(cmdList, itemBinds);

    uint32_t actualIndexCount = indexCount > 0 ? indexCount : base->indexCount;
    // BaseVertexLocation 恒为 0：dxmesh 索引已绝对化，startVertex 仅记录不参与绘制（见 SubMeshMaterialSlots.md §2.3）
    (void)startVertex;
    cmdList.Get()->DrawIndexedInstanced(actualIndexCount, instanceCount, startIndex, 0, 0);
}

void OpaqueRenderer::DrawInstancedGBufferIndirect(CommandList &cmdList, ID3D12Resource *indirectArgsResource,
                                                  uint64_t indirectArgsByteOffset, uint32_t cmdCount,
                                                  D3D12_GPU_VIRTUAL_ADDRESS instanceBufferAddress) {

    if (m_indirectCmdSignature && indirectArgsResource) {

        cmdList.Get()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        // 2026-08-20 TDR 修复（git 历史实证 83707ab 旧版绑定 slot 3）：ExecuteIndirect 消费的命令
        // 需要 t12 space1 已绑定——此前无桶重构丢失此绑定 → VS 读未初始化 root SRV 地址 → GPU 挂起/TDR。
        // 此处对齐直接路径（132 行）绑定实例段地址。
        // 2026-11-01 更正：VS 现在读的是 t12 的 gCompactInstanceList[gStartInstance + instanceID]
        //   （gStartInstance 来自命令签名 CONSTANT → b4），不再是"StartInstanceLocation + gInstanceData"。
        if (instanceBufferAddress != 0) {
            BindList itemBinds;
            itemBinds.Add(BindValue::SRV(BindSlot::InstanceBuffer, instanceBufferAddress));
            m_rendererInstance->ApplyBindList(cmdList, itemBinds);
        }

        cmdList.ExecuteIndirect(m_indirectCmdSignature.Get(), cmdCount, indirectArgsResource, indirectArgsByteOffset,
                                nullptr, 0);
    }
    return;
}

void OpaqueRenderer::EndFrameGBuffer() {}

// ========================================================================
// G-buffer 着色器加载（PS_GBuffer, 复用同一 VS）
// ========================================================================
void OpaqueRenderer::LoadGBufferShader() {
    UINT compileFlags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION | D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES;

    Microsoft::WRL::ComPtr<ID3DBlob> errors = nullptr;
    HRESULT hr;

    hr = CompileShaderFromFile(L"Shaders/color.hlsl", "PS_GBuffer", "ps_5_1", compileFlags, m_psGBufferBlob, &errors);
    if (FAILED(hr)) {
        if (errors) {
            const char *errMsg = reinterpret_cast<const char *>(errors->GetBufferPointer());
            OutputDebugStringA("=== PS_GBuffer COMPILATION ERROR ===\n");
            OutputDebugStringA(errMsg);
            OutputDebugStringA("=====================================\n");
        }
        throw std::runtime_error("OpaqueRenderer: Failed to compile PS_GBuffer");
    }

    OutputDebugStringW(L"[INFO] OpaqueRenderer: PS_GBuffer compiled successfully\n");
}

// ========================================================================
// G-buffer 根签名（简化版）
//   slot 0: b1  cbPass          (CBV)
//   slot 1: t0,space1            StructuredBuffer<MaterialData> (SRV 描述符表)
//   slot 2: t0                   纹理 SRV (描述符表)
//   slot 3: t12,space1           StructuredBuffer<InstanceData> (SRV)
// ========================================================================
// G-buffer 根签名（§2.2b 渲染器管理器：RendererInstance 已构建，直接取）
// ========================================================================
void OpaqueRenderer::CreateGBufferRootSignature() {
    if (!m_rendererInstance || !m_rendererInstance->rootSig) {
        ErrorReporter::Fatal("OpaqueRenderer: RendererInstance root signature missing (opaque.renderer.json)");
        return;
    }
    m_gbufferRootSignature = m_rendererInstance->rootSig.Get();
    OutputDebugStringW(L"[INFO] OpaqueRenderer: G-buffer root signature via RendererManager\n");
}

// ========================================================================
// G-buffer PSO（§2.2b 渲染器管理器：RendererInstance 默认变体 PSO）
// ========================================================================
void OpaqueRenderer::CreateGBufferPSO() {
    if (!m_rendererInstance) {
        ErrorReporter::Fatal("OpaqueRenderer: RendererInstance missing (opaque.renderer.json)");
        return;
    }
    ID3D12PipelineState *pso = m_rendererInstance->GetDefaultPSO();
    if (!pso) {
        ErrorReporter::Fatal("OpaqueRenderer: RendererInstance default PSO missing (opaque.renderer.json)");
        return;
    }
    m_gbufferPSO = pso;
    OutputDebugStringW(L"[INFO] OpaqueRenderer: G-buffer PSO via RendererManager\n");

    // 线框变体（2026-08-09 错乱诊断）：D3D12 ID3D12PipelineState 无 GetDesc（D3D11 才有），
    // 无法从已有 PSO 克隆——由 PSOFactory 按变体描述重建线框 PSO（FillMode=WIREFRAME +
    // CullMode=NONE，保持三角形拓扑/着色器，仅光栅化画线框）。
    // 验证"实体丢失 vs 材质错误"：线框可见=材质问题（实体已绘制），不可见=实体未绘制。
    if (m_rendererInstance && !m_rendererInstance->desc.variants.empty()) {
        const auto &v = m_rendererInstance->desc.variants.front(); // 默认变体（与 GetDefaultPSO 对齐）
        m_wireframePSO =
            m_rendererMgr.GetPSOFactory().GetOrCreateWireframePSO("opaque", v.name, m_rendererInstance->rootSig.Get());
        if (!m_wireframePSO)
            OutputDebugStringW(L"[WARN] OpaqueRenderer: wireframe PSO creation failed\n");
    }
}

// ========================================================================
// 间接绘制命令签名（2026-08-18 无桶流程定案——命令结构归属构建器）
//   命令缓冲 = OpaqueIndirectCommand[]（56B/条：VBV 16B + IBV 16B + DRAW_INDEXED 20B，
//   微操作数据包——ExecuteIndirect 逐条解析，顺序严格）。
//   3 参数 [VBV→IBV→DRAW_INDEXED]：VB/IB 入命令（构建器已固化 GPU 地址），渲染器不再 CPU 每桶绑定；
//   InstanceCount 由剔除 CS 原子累计（从 0 递增）；MaxCommandCount = 命令总数（构建器批次命令计数）。
//   命令签名与构建器 BuildOpaqueIndirectCommandSignatureDesc 同构（引擎佐证：FlaxEngine
//   CommandSignatureDX12::Finalize() 同布局）。
// ========================================================================
void OpaqueRenderer::CreateIndirectCommandSignature() {
    if (!m_context || !m_gbufferRootSignature)
        return;
    ID3D12Device *device = m_context->GetDevice();
    if (!device)
        return;

    // 复用构建器的命令签名描述（同一 OpaqueIndirectCommand 布局，避免双份定义漂移）
    const D3D12_COMMAND_SIGNATURE_DESC sigDesc = BuildOpaqueIndirectCommandSignatureDesc();

    // D3D12 #743：pRootSignature 仅当命令签名会修改 root 参数时才需指定——本签名含
    // D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT（每命令设置 root constant cbInstanceStart.b4，
    // 把 startInst 作为组起始偏移传给 VS），因此**必须**传根签名；
    // 本机驱动下 SV_InstanceID 不含 StartInstanceLocation（Libc_Todo §7.4 三次实测），
    // 偏移只能走这条根常量通道（Docs/todos/archived/InstanceCulling_L2c_Todo.md §7.4）。
    HRESULT hr =
        device->CreateCommandSignature(&sigDesc, m_gbufferRootSignature.Get(), IID_PPV_ARGS(&m_indirectCmdSignature));
    if (FAILED(hr)) {
        ErrorReporter::Fatal("OpaqueRenderer: CreateCommandSignature failed (indirect draw, 56B "
                             "VBV/IBV/CONSTANT/DRAW_INDEXED, descs=%u, stride=%u) hr=0x%08X",
                             static_cast<unsigned>(sigDesc.NumArgumentDescs), static_cast<unsigned>(sigDesc.ByteStride),
                             static_cast<unsigned>(hr));
        return;
    }
    OutputDebugStringW(L"[INFO] OpaqueRenderer: indirect command signature created (56B x4 args)\n");
}

} // namespace DX12Engine::Renderer
