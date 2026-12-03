#pragma once

#include "Common/d3dUtil.h"
#include "IRenderer.h"
#include "Renderer/Environment/Weather/WeatherManager.h" // Params 单一来源（sceneEnvironment.weather.rain）
#include "Renderer/RHI/Command/CommandList/CommandList.h"
#include "Resource/GpuResourceManager.h"
#include <DirectXMath.h>
#include <wrl/client.h>

namespace DX12Engine::Renderer {

class D3D12DeviceContext;

// ============================================================================
// RainRenderer — 实例化雨丝（T1，2026-12-03）
//
// 设计要点（详见 `Docs/architecture/rendering/VfxRoadmap.md` §二/§三）：
//   · **无纹理资产**：雨丝轮廓在 PS 里解析生成（横向软边 + 首尾淡出）；
//   · **零 CPU 模拟**：实例只在初始化时生成一次（种子位置/速度/尺寸），竖直方向的循环在 VS 里
//     用 `frac(seed - t*speed/boxH)` 完成 → 不需要每帧上传实例数据；
//   · 盒跟随相机 → 雨丝始终铺满视野；盒尺寸/速度/风倾角都是参数；
//   · soft particle：采样主深度做 NDC 深度差淡出（避免穿地面硬切）；
//   · 参与解析雾（`cbFog` b3），与 lighting/sky/water 同一套参数。
//   · 相位：`RenderPhase::Transparent`（水之后），深度测试开 / 深度写关，HDR 场景色上 alpha 混合。
// ============================================================================
class RainRenderer : public IRenderer {
public:
    RainRenderer() = default;
    ~RainRenderer() = default;

    void SetDeviceContext(D3D12DeviceContext *context);

    void Initialize();
    void OnResize(uint32_t width, uint32_t height);
    void Update(float deltaTime);

    // ── 参数（后续可接 sceneEnvironment.weather；当前用默认值 + 代码调节）──
    // ── 参数：**单一来源 = `WeatherManager::RainParams`**（对应 sceneEnvironment.weather.rain）──
    //   编辑器雨系统每帧把 WeatherManager 的参数拉过来，避免两份字段各改一边、互相漂移。
    using Params = WeatherManager::RainParams;

    void SetParams(const Params &params) { m_params = params; }
    const Params &GetParams() const { return m_params; }
    Params &GetMutableParams() { return m_params; }

    void SetCameraPos(const DirectX::XMFLOAT3 &pos) { m_cameraPos = pos; }
    void SetTime(float seconds) { m_time = seconds; }

    /// 镜头水滴（screen-space 实例化贴片，2026-12-03）：与雨丝同一个 pass，不读场景色、不新增 pass。
    struct LensParams {
        bool enabled = true;
        uint32_t count = 28;      // 水滴数量
        float size = 0.055f;      // NDC 半径
        float opacity = 0.55f;    // 不透明度
        float vignette = 0.55f;   // 湿镜头暗角/通光下降强度（0 = 关闭，2026-12-03）
    };
    void SetLensParams(const LensParams &params) { m_lens = params; }
    const LensParams &GetLensParams() const { return m_lens; }
    LensParams &GetMutableLensParams() { return m_lens; }

    /// 绑定：rain 常量（内部上传）+ 实例缓冲根 SRV + 深度 SRV + 雾常量（b3）
    void BeginFrame(CommandList &cmdList, const DirectX::XMMATRIX &viewProj,
                    D3D12_GPU_DESCRIPTOR_HANDLE depthSRV, D3D12_GPU_VIRTUAL_ADDRESS fogCBAddress);
    void Draw(CommandList &cmdList);
    /// 镜头水滴：必须在 Draw 之后调用（同一 pass、同一根签名，只切 PSO）
    void DrawLensDrops(CommandList &cmdList);
    /// 湿镜头暗角/通光下降：全屏 quad，同样在 Draw 之后（同一 pass，只多一次 draw）
    void DrawWetLensOverlay(CommandList &cmdList);
    void EndFrame();

    bool IsReady() const { return m_pso && m_rootSignature && m_instanceBufferAddress != 0; }

private:
    void LoadShaders();
    void CreateRootSignature();
    void CreatePSO();
    bool CreateInstanceBuffer();
    bool CreateParamBuffer();

    D3D12DeviceContext *m_context = nullptr;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pso;
    Microsoft::WRL::ComPtr<ID3DBlob> m_vsBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> m_psBlob;

    // 镜头水滴（screen-space 贴片）：独立 PSO（不做深度测试），与雨丝共用根签名/常量
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_lensPso;
    Microsoft::WRL::ComPtr<ID3DBlob> m_lensVsBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> m_lensPsBlob;
    LensParams m_lens;

    // 湿镜头暗角（全屏 quad，同 pass 再切一次 PSO）
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_vignettePso;
    Microsoft::WRL::ComPtr<ID3DBlob> m_vignetteVsBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> m_vignettePsBlob;

    Resource::GpuResourceHandle m_instanceBuffer;              // 持久 UPLOAD 实例数据
    D3D12_GPU_VIRTUAL_ADDRESS m_instanceBufferAddress = 0;
    uint32_t m_instanceCount = 0;

    Resource::GpuResourceHandle m_paramBuffer;                 // 持久 UPLOAD 常量（128B）
    void *m_paramMapped = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS m_paramAddress = 0;

    Params m_params;
    DirectX::XMFLOAT3 m_cameraPos = {};
    float m_time = 0.0f;
    uint32_t m_viewportWidth = 0;
    uint32_t m_viewportHeight = 0;
};

} // namespace DX12Engine::Renderer
