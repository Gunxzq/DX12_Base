#pragma once

#include "Common/d3dUtil.h"
#include "ECS/Core/Registry.h"
#include "IRenderer.h"
#include "Renderer/PipelineLayer/RendererManager.h"
#include "Renderer/RHI/Command/CommandList/CommandList.h"
#include "Renderer/RenderItemBuilder/RenderItemCommon.h"
#include "Resource/GpuResourceManager.h"
#include "Resource/Struct/GeometryHandle.h"
#include <array>
#include <memory>
#include <wrl/client.h>

namespace DX12Engine::ECS {
struct MeshComponent;
struct TransformComponent;
} // namespace DX12Engine::ECS

namespace DX12Engine::Resource {
class GeometryResourceManager;
class MaterialManager;
} // namespace DX12Engine::Resource

namespace DX12Engine::Renderer {

class D3D12DeviceContext;

class OpaqueRenderer : public IRenderer {
public:
    OpaqueRenderer() = default;
    ~OpaqueRenderer() = default;

    // ========================================================================
    // 生命周期管理
    // ========================================================================

    void SetDeviceContext(D3D12DeviceContext *context);
    /// 设置项目根目录（PSO 描述文件解析基准，转发给 RendererManager）
    void SetContentRoot(const std::string &root) { m_rendererMgr.SetContentRoot(root); }
    /// 线框模式开关（2026-08-09 错乱诊断：切换实体渲染器到线框 PSO——线框可见=材质问题，不可见=实体未绘制）
    void SetWireframeMode(bool on) { m_wireframeMode = on; }
    void Initialize();
    void OnResize(uint32_t width, uint32_t height);
    void Update(float deltaTime);
    void EndFrame() override {}

    // ========================================================================
    // 依赖注入
    // ========================================================================

    void SetGeometryResourceManager(Resource::GeometryResourceManager *mgr) { m_geometryManager = mgr; }
    void SetMaterialManager(Resource::MaterialManager *mgr) { m_materialManager = mgr; }

    // ── G-buffer 输出（延迟渲染） ──
    // 2026-08-18 无桶流程：CullParamsL2c（b4）已随 color.hlsl gL2cEnabled 分支移除（路径一直接索引）
    void BeginFrameGBuffer(CommandList &cmdList, D3D12_GPU_VIRTUAL_ADDRESS passConstantsAddress,
                           D3D12_GPU_DESCRIPTOR_HANDLE materialBufferSRV, D3D12_GPU_DESCRIPTOR_HANDLE textureHeapStart);
    // §4.2 渲染项自包含：vbAddress 非 0 时零查询直接消费（Builder 已固化）；0 = 回退旧查询路径（过渡兼容）
    void DrawInstancedGBuffer(CommandList &cmdList, DX12Engine::Resource::GeometryHandle geometryHandle,
                              D3D12_GPU_VIRTUAL_ADDRESS instanceBufferAddress, uint32_t instanceCount,
                              uint32_t startIndex = 0, int32_t startVertex = 0, uint32_t indexCount = 0,
                              D3D12_GPU_VIRTUAL_ADDRESS vbAddress = 0, uint32_t vbStride = 0, uint32_t vbSizeBytes = 0,
                              D3D12_GPU_VIRTUAL_ADDRESS ibAddress = 0, uint32_t ibSizeBytes = 0,
                              DXGI_FORMAT indexFormat = DXGI_FORMAT_UNKNOWN,
                              D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    void DrawInstancedGBufferIndirect(CommandList &cmdList, ID3D12Resource *indirectArgsResource,
                                      uint64_t indirectArgsByteOffset, uint32_t cmdCount,
                                      D3D12_GPU_VIRTUAL_ADDRESS instanceBufferAddress = 0);
    void EndFrameGBuffer();

private:
    // ========================================================================
    // 内部初始化
    // ========================================================================

    void LoadGBufferShader();
    void CreateGBufferRootSignature();
    void CreateGBufferPSO();
    /// 创建 L2c 间接绘制命令签名（D3D12_DRAW_INDEXED_ARGUMENTS 布局，ExecuteIndirect 消费）
    void CreateIndirectCommandSignature();

    // ========================================================================
    // 成员变量
    // ========================================================================

    D3D12DeviceContext *m_context = nullptr;

    // G-buffer 根签名 & PSO
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_gbufferRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_gbufferPSO;
    // 线框变体 PSO（2026-08-09 错乱诊断：FillMode=WIREFRAME 克隆，验证"实体丢失 vs 材质错误"——
    // 线框下实体若可见 → 材质问题；不可见 → 实体未绘制）
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_wireframePSO;
    bool m_wireframeMode = false; // 线框模式开关（SetWireframeMode 切换，诊断用）
    // L2c
    // 间接绘制命令签名（D3D12_DRAW_INDEXED_ARGUMENTS：IndexCount/InstanceCount/StartIndex/BaseVertex/StartInstance， 与
    // gIndirectArgs 每桶段布局一致；ExecuteIndirect 消费）
    Microsoft::WRL::ComPtr<ID3D12CommandSignature> m_indirectCmdSignature;

    // §2.2b 数据驱动：渲染器管理器（渲染器本体 + PSO 集合 + 绑定映射）
    RendererManager m_rendererMgr;
    const RendererInstance *m_rendererInstance = nullptr; // AddRenderer("opaque") 结果

    Resource::GeometryResourceManager *m_geometryManager = nullptr;
    Resource::MaterialManager *m_materialManager = nullptr;

    // 着色器字节码
    Microsoft::WRL::ComPtr<ID3DBlob> m_vsBlob;        // 顶点着色器（G-buffer PSO 复用）
    Microsoft::WRL::ComPtr<ID3DBlob> m_psGBufferBlob; // G-buffer 像素着色器

    // 投影矩阵（窗口 Resize 时更新）
    DirectX::XMMATRIX m_projectionMatrix;
};

} // namespace DX12Engine::Renderer
