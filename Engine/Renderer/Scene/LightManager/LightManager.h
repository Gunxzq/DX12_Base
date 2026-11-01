#pragma once

#include "LightResourceTypes.h"
#include "Renderer/FrameResources/RingBuffer.h"
#include "Renderer/FrameResources/Struct/FrameResourceTypes.h"
#include "Renderer/Scene/Camera.h"
#include "Renderer/Scene/Struct/Frustum.h"
#include "Resource/Core/GpuHandlePool.h"
#include "Resource/Pool/DepthStencilPool.h"
#include "Resource/Pool/RenderTargetPool.h"
#include <d3d12.h>
#include <vector>

namespace DX12Engine::Resource {
class DescriptorHeapCollection;
class GpuResourceManager;
} // namespace DX12Engine::Resource

namespace DX12Engine::Renderer {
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
    /// 设置方向光阴影正交盒中心（2026-08-13：固定到场景中心——替代"每帧跟随相机"，
    /// 消除相机移动时阴影贴图内容逐帧变化导致的频闪 + 盒内背景误判黑块）
    void SetShadowCenter(const DirectX::XMFLOAT3 &center) {
        m_shadowCenter = center;
        m_shadowCenterSet = true;
    }

    // ========================================================================
    // 阴影标志（写入 LightConstants.Pad[0]，供 lighting.hlsl gHasShadow 分支判断）
    // 2026-08-10 改造：SetHasSsao/SetHasEnvMap 已移除——SSAO/EnvMap 管理器 get 无实际时
    // 返回 BlankTextureProvider 默认纹理（white2D/blackCube），着色器直采，无需标志
    // ========================================================================
    void SetHasShadow(bool hasShadow);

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
    std::vector<SpotLightShadowConstants> m_spotShadowCBConstants;
    std::vector<PointLightShadowConstants> m_pointShadowConstants;

    LightConstants m_lightConstants = {}; // 光源常量数据

    // GPU 地址
    D3D12_GPU_VIRTUAL_ADDRESS m_lightCBAddress = 0; // 光源常量缓冲区地址

    D3D12_GPU_VIRTUAL_ADDRESS m_shadowSampleAddress = 0; // 阴影采样参数缓冲区地址 (gShadowParams)

    // 脏标记
    bool m_lightDirty = true;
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
    RingBuffer m_lightBuffer;
    RingBuffer m_shadowSampleBuffer; // 统一阴影采样参数 (ShadowParams)

    RingBuffer m_dirShadowRenderBuffer;  // 方向光阴影渲染常量
    RingBuffer m_spotShadowRenderBuffer; // 聚光灯阴影渲染常量
    RingBuffer m_pointShadowBuffer;      // 点光源阴影 VP 矩阵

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
} // namespace DX12Engine::Renderer