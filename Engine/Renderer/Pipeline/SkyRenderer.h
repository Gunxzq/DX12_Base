#pragma once

#include "Common/d3dUtil.h"
#include "IRenderer.h"
#include "Renderer/RHI/Command/CommandList/CommandList.h"
#include "Resource/Struct/GeometryHandle.h"
#include <wrl/client.h>

namespace DX12Engine::Resource {
class GeometryResourceManager;
}

namespace DX12Engine::Renderer {

class D3D12DeviceContext;

class SkyRenderer : public IRenderer {
public:
    SkyRenderer() = default;
    ~SkyRenderer() = default;

    // ========================================================================
    // 生命周期管理
    // ========================================================================

    void SetDeviceContext(D3D12DeviceContext *context);
    void SetGeometryResourceManager(Resource::GeometryResourceManager *mgr) { m_geometryManager = mgr; }
    void Initialize();
    void OnResize(uint32_t width, uint32_t height);
    void Update(float deltaTime);

    // ========================================================================
    // 渲染辅助接口
    // ========================================================================

    void BeginFrame(CommandList &cmdList, D3D12_GPU_VIRTUAL_ADDRESS passConstantsAddress,
                    D3D12_GPU_DESCRIPTOR_HANDLE envMapSRV, D3D12_GPU_VIRTUAL_ADDRESS fogCBAddress = 0);

    void DrawSky(CommandList &cmdList, DX12Engine::Resource::GeometryHandle skyboxGeometry,
                 D3D12_GPU_VIRTUAL_ADDRESS objectCBAddress);

    void EndFrame();

    /// 天空亮度乘子（2026-12-02）：LDR 天空 ≤1，乘上后进入 HDR 区间；由场景 skybox.intensity 驱动
    void SetIntensity(float intensity) { m_intensity = intensity; }
    float GetIntensity() const { return m_intensity; }

private:
    // ========================================================================
    // 内部初始化
    // ========================================================================

    void CreateRootSignature();
    void CreatePSO();
    void LoadShaders();

    // ========================================================================
    // 成员变量
    // ========================================================================

    D3D12DeviceContext *m_context = nullptr;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pso;

    Resource::GeometryResourceManager *m_geometryManager = nullptr;
    float m_intensity = 1.0f; // 天空亮度乘子（skybox.intensity，2026-12-02；接口在 public 段）

    Microsoft::WRL::ComPtr<ID3DBlob> m_vsBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> m_psBlob;
};

} // namespace DX12Engine::Renderer