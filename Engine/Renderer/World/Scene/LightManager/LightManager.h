#pragma once

#include "Common/Camera.h"
#include "Common/Frustum.h"
#include "LightResourceTypes.h"
#include "Renderer/FrameResources/RingBuffer.h"
#include "Renderer/FrameResources/FrameResourceTypes.h"
#include "Resource/Core/GpuHandlePool.h"
#include "Resource/Pool/DepthStencilPool.h"
#include "Resource/Pool/RenderTargetPool.h"
#include <d3d12.h>
#include <vector>

namespace DX12Engine::Resource {
class DescriptorHeapCollection;
class GpuResourceManager;
} // namespace DX12Engine::Resource

namespace DX12Engine::World {
enum class LightType : uint8_t { Directional, Point, Spot };

// 方向光阴影贴图（单张）
struct DirShadowResources {
    Resource::DepthStencilHandle handle; // 来自 DepthStencilPool
    uint32_t dsvSlot;                    // 手动分配 DSV 槽
    uint32_t srvSlot;                    // 手动分配 SRV 槽 (Shadow分区)
    uint32_t resolution;
    bool isValid;
    D3D12_GPU_VIRTUAL_ADDRESS cbvAddress = 0; // RingBuffer 中该光源的常量地址
};

// 点光源阴影贴图（2D 纹理数组 6 slice，兼容 6 遍渲染 / GS / View Instancing）
struct PointShadowResources {
    Resource::DepthStencilHandle arrayHandle; // DepthStencilPool 句柄 (arraySize=6)
    uint32_t dsvSlots[6];                     // 逐 slice DSV 描述符槽（手动分配）
    uint32_t srvBaseSlot = UINT32_MAX;        // Shadow 分区 6 连续 SRV 槽基址
    uint32_t resolution;
    bool isValid;
    D3D12_GPU_VIRTUAL_ADDRESS cbvAddress = 0; // RingBuffer 中该光源的常量地址
};

// 聚光源阴影贴图（单张）
struct SpotShadowResources {
    Resource::DepthStencilHandle handle; // 来自 DepthStencilPool
    uint32_t dsvSlot;                    // 手动分配 DSV 槽
    uint32_t srvSlot;                    // 手动分配 SRV 槽
    uint32_t resolution;
    bool isValid;
    D3D12_GPU_VIRTUAL_ADDRESS cbvAddress = 0; // RingBuffer 中该光源的常量地址
};

// ============================================================================
// 光源管理器 - 管理场景中的静态光源数据
// ============================================================================

class LightManager {

public:
    static LightManager &GetInstance();

    LightManager(const LightManager &) = delete;
    LightManager &operator=(const LightManager &) = delete;
    LightManager() = default;
    ~LightManager() = default;

    void Initialize(ID3D12Device *device, Resource::DescriptorHeapCollection *descriptorHeaps,
                    Resource::HeapTag heapTag = Resource::HeapTag::Default);
    void Shutdown();

    void UpdateAndUpload(uint64_t currentFence, uint64_t completedFence, const Camera &camera);

    /// 完全清理（含阴影资源释放，适合场景切换时调用）
    void Clear();

    /// 仅重置光源数据（清空灯列表和常量，不释放阴影资源，适合每帧同步 ECS 时调用）
    void ResetLightData();

    void SetDirectionalLight(const Light &light, uint32_t index = 0);
    void SetAmbientLight(const DirectX::XMFLOAT4 &light);
    /// 环境光只读访问（2026-12-03）：供环境属性卡显示与回写。
    ///   **单向数据流**：运行期唯一来源是本成员（`SetAmbientLight` 写入）；场景描述只在加载时注入一次，
    ///   `ResetLightData()` 会用它恢复常量，绝不再从场景描述反向覆盖。
    const DirectX::XMFLOAT4 &GetAmbientLight() const { return m_ambientLight; }
    /// 设置方向光阴影正交盒中心（2026-08-13：固定到场景中心——替代"每帧跟随相机"，
    /// 消除相机移动时阴影贴图内容逐帧变化导致的频闪 + 盒内背景误判黑块）
    void SetShadowCenter(const DirectX::XMFLOAT3 &center) {
        m_shadowCenter = center;
        m_shadowCenterSet = true;
    }
    /// 方向光阴影正交盒**半宽**（世界单位）。2026-12-02：改为可设——诊断期需要把阴影
    /// 投影面从"全场景 600×600"收紧到实体实际范围，否则 2048 贴图摊到 600 单位后
    /// texel ≈0.29 世界单位，细长物体/小场景的阴影必然糊成一团。
    /// 钳制 [1, 3000]；矩阵每帧重建（有方向光即重建），无需脏标记。
    void SetShadowDistance(float halfRange) {
        m_shadowDistance = halfRange < 1.0f ? 1.0f : (halfRange > 3000.0f ? 3000.0f : halfRange);
    }
    float GetShadowDistance() const { return m_shadowDistance; }
    const DirectX::XMFLOAT3 &GetShadowCenter() const { return m_shadowCenter; }

    /// 2026-12-03：方向光阴影正交盒**跟随主相机**（大型引擎紧凑单级联做法）。
    ///   follow=true：盒中心 = 主相机位置（光空间 texel 对齐后），盒半宽 = GetShadowDistance()
    ///                → 2048 贴图只覆盖相机附近一小块，texel 从 0.29 降到 ~0.06 世界单位；
    ///   follow=false：回落到 m_shadowCenter 固定模式（静态对照 / 单步调试用）。
    ///   注意：跟随模式下**不要再调 SetShadowCenter**（那会置 m_shadowCenterSet 并抢占分支）。
    void SetShadowFollowCamera(bool follow) { m_shadowFollowCamera = follow; }
    bool GetShadowFollowCamera() const { return m_shadowFollowCamera; }
    /// 清除固定中心 → 回到"跟随相机"分支（编辑器切跟随模式时应先调它）
    void ClearShadowCenter() { m_shadowCenterSet = false; }

    // ========================================================================
    // 阴影标志（写入 LightConstants.Pad[0]，供 lighting.hlsl gHasShadow 分支判断）
    // 2026-08-10 改造：SetHasSsao/SetHasEnvMap 已移除——SSAO/EnvMap 管理器 get 无实际时
    // 返回 BlankTextureProvider 默认纹理（white2D/blackCube），着色器直采，无需标志
    // ========================================================================
    void SetHasShadow(bool hasShadow);

    /// 闪电闪光倍率（2026-12-03）：>1 时在重建灯光常量时放大**方向光**强度（蓝通道略多 → 偏冷）。
    ///   由 `WeatherManager::TickLightning` 每帧给出；倍率变化才置脏，避免每帧无谓重建。
    void SetLightningFlash(float factor) {
        const float f = factor < 1.0f ? 1.0f : factor;
        if (f > m_lightningFactor + 1e-3f || f < m_lightningFactor - 1e-3f) {
            m_lightningFactor = f;
            m_lightDirty = true;
        }
    }
    float GetLightningFlash() const { return m_lightningFactor; }

    uint32_t AddPointLight(const Light &light);
    void SetPointLight(uint32_t index, const Light &light);
    void RemovePointLight(uint32_t index);

    uint32_t AddSpotLight(const Light &light);
    void SetSpotLight(uint32_t index, const Light &light);
    void RemoveSpotLight(uint32_t index);

    // ========================================================================
    // 数据访问
    // ========================================================================
    const LightConstants &GetLightConstants() const { return m_lightConstants; }

    uint32_t GetLightCount(LightType type) const;
    const Light *GetLight(LightType type, uint32_t index) const;

    // 逐光源阴影资源访问
    const DirShadowResources &GetDirShadowResource() const { return m_dirShadow; }

    /// 方向光阴影**当前生效**的 LightViewProj（行主序）；越界/未建立返回 nullptr。
    /// 2026-12-02：诊断侧用它把"世界点"投影成阴影图 UV，与导出的阴影图逐点对照
    /// （采样正确性验证：uv 落在轮廓内 = 该点被遮挡；nv 应落在 [0,1]）。
    const DirectX::XMFLOAT4X4 *GetDirShadowViewProj(uint32_t index = 0) const {
        return index < m_dirShadowCBConstants.size() ? &m_dirShadowCBConstants[index].LightViewProj : nullptr;
    }
    const SpotShadowResources &GetSpotShadowResource(uint32_t index) const;
    const PointShadowResources &GetPointShadowResource(uint32_t index) const;
    // ========================================================================
    D3D12_GPU_VIRTUAL_ADDRESS GetLightCBAddress() const { return m_lightCBAddress; }
    D3D12_GPU_VIRTUAL_ADDRESS GetShadowSampleAddress() const { return m_shadowSampleAddress; }

    /// 方向光阴影 LightViewProj（阴影视锥来源，S7_ShadowCulling.md 2026-08-13——
    /// 供 Editor 收集阴影视锥 → 提取 6 平面 → 上传 shadowFrustumsUp → DispatchCulling(cullTask=1)）
    const DirectX::XMFLOAT4X4 &GetDirShadowLightViewProj() const;
    /// 聚光灯阴影 LightViewProj（同样供阴影视锥收集）
    const DirectX::XMFLOAT4X4 &GetSpotShadowLightViewProj(uint32_t index) const;

    // ========================================================================
    // 阴影贴图资源访问（供 ShadowRenderer 使用）
    // ========================================================================

    // 阴影数据 StructuredBuffer 的 GPU 描述符句柄 (t11, space1)
    D3D12_GPU_DESCRIPTOR_HANDLE GetShadowDataSRV() const { return m_shadowDataSRV; }

    // 阴影贴图纹理的 GPU 描述符句柄 (t14, space1)
    D3D12_GPU_DESCRIPTOR_HANDLE GetShadowMapSRV() const { return m_shadowMapSRV; }

    bool HasShadow(LightType type) const;

    // 调试辅助
    // ========================================================================
    void CreateTestLights();

    // 阴影贴图
    void CreateShadowMapForDirectionalLight(uint32_t lightIndex, uint32_t resolution, uint64_t completeFence);
    void CreateShadowMapForPointLight(uint32_t lightIndex, uint32_t resolution, uint64_t completeFence);
    void CreateShadowMapForSpotLight(uint32_t lightIndex, uint32_t resolution, uint64_t completeFence);

    void ReleaseShadowMap(DirShadowResources &shadow, uint64_t fence);
    void ReleaseShadowMap(SpotShadowResources &shadow, uint64_t fence);
    void ReleaseShadowMap(PointShadowResources &shadow, uint64_t fence);

private:
    void RebuildLightConstants();

    // 重建阴影常量数组
    void RebuildShadowConstants(const Camera &camera);

    void ComputeDirShadowMatrix(const Light &light, ShadowParams &outParams, const Camera &camera);
    void ComputePointShadowMatrices(const Light &light, PointLightShadowConstants &outConstants);
    void ComputeSpotShadowMatrix(const Light &light, ShadowParams &outParams);

private:
    // 光源常量
    std::vector<Light> m_pointLights;
    std::vector<Light> m_spotLights;
    std::vector<Light> m_dirLights;

    // 阴影常量（统一结构体，覆盖方向光与点光源采样参数）
    std::vector<ShadowParams> m_shadowParams;
    std::vector<DirLightShadowConstants> m_dirShadowCBConstants;
    // 方向光阴影正交盒中心（2026-08-13：固定场景中心，消除跟随相机频闪）
    DirectX::XMFLOAT3 m_shadowCenter = {0.0f, 0.0f, 0.0f};
    bool m_shadowCenterSet = false;
    // 2026-12-03：默认收紧到 60（原来 300 → 600×600 摊在 2048² 上 texel≈0.29，阴影必糊）。
    //   半宽 60 → 盒 120×120 → texel≈0.059 世界单位，对齐大型引擎"紧凑单级联跟随相机"。
    float m_shadowDistance = 60.0f;   // 阴影正交盒半宽（可被 SetShadowDistance 收紧/放大）
    bool m_shadowFollowCamera = true; // 盒跟随主相机（false = 固定 m_shadowCenter）
    std::vector<SpotLightShadowConstants> m_spotShadowCBConstants;
    std::vector<PointLightShadowConstants> m_pointShadowConstants;

    LightConstants m_lightConstants = {}; // 光源常量数据

    // GPU 地址
    D3D12_GPU_VIRTUAL_ADDRESS m_lightCBAddress = 0; // 光源常量缓冲区地址

    D3D12_GPU_VIRTUAL_ADDRESS m_shadowSampleAddress = 0; // 阴影采样参数缓冲区地址 (gShadowParams)

    // 脏标记
    bool m_lightDirty = true;
    float m_lightningFactor = 1.0f; // 闪电闪光倍率（2026-12-03；重建灯光常量时放大方向光）
    /// 环境光（2026-12-03）：**运行期唯一来源**。`ResetLightData()` 的 memset 会清空常量，
    ///   这里保存一份，重置后回填；场景描述只在加载时注入一次（单向数据流）。
    DirectX::XMFLOAT4 m_ambientLight = {0.05f, 0.05f, 0.1f, 1.0f};
    bool m_shadowDirty = true;

    // 阴影标志（写入 LightConstants.Pad[0]；由 Editor 光照 pass 前设置，
    // 与 lighting.hlsl 的 gHasShadow 对应，值变化时置脏触发重建上传）
    // 2026-08-10 改造：m_hasSsao/m_hasEnvMap 已移除（管理器 get 返回默认纹理替代标志）
    bool m_hasShadow = false;

    // 设备
    ID3D12Device *m_device = nullptr;
    Resource::DescriptorHeapCollection *m_descriptorHeaps = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;
    bool m_initialized = false;

    // 内部 RingBuffer
    Renderer::RingBuffer m_lightBuffer;
    Renderer::RingBuffer m_shadowSampleBuffer; // 统一阴影采样参数 (ShadowParams)

    Renderer::RingBuffer m_dirShadowRenderBuffer;  // 方向光阴影渲染常量
    Renderer::RingBuffer m_spotShadowRenderBuffer; // 聚光灯阴影渲染常量
    Renderer::RingBuffer m_pointShadowBuffer;      // 点光源阴影 VP 矩阵

    // 阴影贴图资源
    DirShadowResources m_dirShadow;
    std::vector<SpotShadowResources> m_spotShadowResources;
    std::vector<PointShadowResources> m_pointShadowResources;

    // 阴影数据/贴图 SRV
    D3D12_GPU_DESCRIPTOR_HANDLE m_shadowDataSRV = {}; // t11 StructuredBuffer (ShadowParams)
    D3D12_GPU_DESCRIPTOR_HANDLE m_shadowMapSRV = {};  // t14 Texture2D (阴影贴图)

    // 阴影采样参数 StructuredBuffer 资源句柄 (UPLOAD 堆)
    Resource::GpuResourceHandle m_shadowParamsBufferHandle = {};

    // SRV 描述符槽位
    uint32_t m_shadowDataSrvBaseSlot = UINT32_MAX; // t11 基础槽位
    uint32_t m_shadowMapSrvDirSlot = UINT32_MAX;   // t14 方向光阴影贴图槽位
};
} // namespace DX12Engine::World