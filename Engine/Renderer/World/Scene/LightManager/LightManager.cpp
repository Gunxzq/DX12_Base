#include "LightManager.h"
#include "Common/ThrowHelper.h"
#include "Logger/Logger.h"                  // 2026-08-19：Map 失败防御日志（统一 Map/Unmap 加固）
#include "Renderer/RHI/DepthConvention.h"   // Reversed-Z 投影封装（禁止直接调 XMMatrix*LH）
#include "Renderer/RHI/DeviceRemovalDiag.h" // 设备移除第一因诊断（2026-12-02）
#include "Renderer/World/Scene/CameraManager.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include "Resource/GpuResourceManager.h"
#include "Resource/Struct/Descriptor.h"
#include <algorithm> // std::max（阴影盒 MAX_RANGE 自适应）
#include <cassert>   // [CullDiag] 断言（堆损坏/越界写定位）
#include <cmath>     // std::round（texel 对齐，2026-08-15）
#include <cstring>

using namespace DX12Engine::World;
using namespace DX12Engine::Renderer; // 迁移后仍需 Depth / FrustumUtils 等 Renderer 侧名字
using namespace DX12Engine::Resource;

namespace DX12Engine::World {

static constexpr uint32_t MAX_LIGHTS = 256;
static constexpr uint32_t DEFAULT_LIGHT_BUFFER_SIZE = 256 * 1024;  // 256KB
static constexpr uint32_t DEFAULT_SHADOW_BUFFER_SIZE = 512 * 1024; // 512KB

// ============================================================================
// 单例实现
// ============================================================================

LightManager &LightManager::GetInstance() {
    static LightManager instance;
    return instance;
}

// ============================================================================
// 生命周期
// ============================================================================

void LightManager::Initialize(ID3D12Device *device, DescriptorHeapCollection *descriptorHeaps,
                              Resource::HeapTag heapTag) {
    if (m_initialized) {
        Shutdown();
    }

    m_device = device;
    m_descriptorHeaps = descriptorHeaps;
    m_heapTag = heapTag;
    Clear();

    // 校验描述符堆有效性（显式传 m_heapTag——Editor 多堆模式下校验 EditorViewport 堆）
    if (!descriptorHeaps || !descriptorHeaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, m_heapTag)) {
        OutputDebugStringA("[LightManager] ERROR: DescriptorHeapCollection or CbvSrvUav heap is null!\n");
        return;
    }
    {
        char buf[128];
        sprintf_s(buf, "[LightManager] CbvSrvUav heap valid, capacity=%u, allocated=%u\n",
                  descriptorHeaps->GetHeapSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV),
                  descriptorHeaps->GetAllocatedCount(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV));
        OutputDebugStringA(buf);
    }

    // 初始化内部 RingBuffer
    m_lightBuffer.Initialize(device, DEFAULT_LIGHT_BUFFER_SIZE, L"LightManager_LightBuffer");
    m_shadowSampleBuffer.Initialize(device, DEFAULT_SHADOW_BUFFER_SIZE, L"LightManager_ShadowSampleBuffer");
    m_dirShadowRenderBuffer.Initialize(device, DEFAULT_SHADOW_BUFFER_SIZE, L"LightManager_DirShadowRenderBuffer");
    m_spotShadowRenderBuffer.Initialize(device, DEFAULT_SHADOW_BUFFER_SIZE, L"LightManager_SpotShadowRenderBuffer");
    m_pointShadowBuffer.Initialize(device, DEFAULT_SHADOW_BUFFER_SIZE, L"LightManager_PointShadowBuffer");

    // 创建阴影采样参数 StructuredBuffer (UPLOAD 堆，每帧 UpdateAndUpload 写入)
    {
        size_t paramsSize = MAX_LIGHTS * sizeof(ShadowParams);
        m_shadowParamsBufferHandle = GpuResourceManager::GetInstance().CreateBuffer(
            device, paramsSize, L"ShadowParams_Buffer", D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);

        // 分配 SRV 槽位：t11 (ShadowParams)
        m_shadowDataSrvBaseSlot = descriptorHeaps->Allocate(m_heapTag, PartitionType::Buffer);
        if (m_shadowDataSrvBaseSlot != UINT32_MAX) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
            srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srvDesc.Format = DXGI_FORMAT_UNKNOWN;
            srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srvDesc.Buffer.FirstElement = 0;
            srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;

            // t11: ShadowParams
            srvDesc.Buffer.NumElements = MAX_LIGHTS;
            srvDesc.Buffer.StructureByteStride = sizeof(ShadowParams);
            device->CreateShaderResourceView(
                GpuResourceManager::GetInstance().GetResource(m_shadowParamsBufferHandle), &srvDesc,
                descriptorHeaps->GetCpuHandle(PartitionType::Buffer, m_shadowDataSrvBaseSlot, m_heapTag));

            m_shadowDataSRV = descriptorHeaps->GetGpuHandle(PartitionType::Buffer, m_shadowDataSrvBaseSlot, m_heapTag);
        }
    }

    // 预分配阴影贴图纹理 SRV 槽位（Shadow 分区，gShadowMaps[] 无界数组）
    {
        m_shadowMapSrvDirSlot = descriptorHeaps->Allocate(m_heapTag, PartitionType::Shadow);
        if (m_shadowMapSrvDirSlot != UINT32_MAX) {
            // GetShadowMapSRV 返回 Shadow 分区起始 GPU 句柄（无界数组基地址）
            m_shadowMapSRV = descriptorHeaps->GetPartitionGpuHandle(PartitionType::Shadow, 0, m_heapTag);
            // 方向光阴影贴图 SRV 的具体内容在 CreateShadowMapForDirectionalLight 中创建
        }
    }

    m_initialized = true;
}

void LightManager::Shutdown() {
    // 释放阴影贴图资源
    if (m_dirShadow.isValid) {
        ReleaseShadowMap(m_dirShadow, 0);
    }
    for (auto &res : m_spotShadowResources) {
        if (res.isValid) {
            ReleaseShadowMap(res, 0);
        }
    }
    m_spotShadowResources.clear();
    for (auto &res : m_pointShadowResources) {
        if (res.isValid) {
            for (int f = 0; f < 6; ++f) {
                if (res.dsvSlots[f] != UINT32_MAX)
                    m_descriptorHeaps->Free(m_heapTag, PartitionType::Dsv, res.dsvSlots[f], 0);
            }
            if (res.srvBaseSlot != UINT32_MAX)
                m_descriptorHeaps->Free(m_heapTag, PartitionType::Shadow, res.srvBaseSlot, 0);
            if (res.arrayHandle.IsValid())
                DepthStencilPool::GetInstance().Free(res.arrayHandle, 0);
        }
    }
    m_pointShadowResources.clear();

    // 释放阴影采样参数 StructuredBuffer
    auto &gpuMgr = GpuResourceManager::GetInstance();
    if (m_shadowParamsBufferHandle.IsValid()) {
        gpuMgr.Release(m_shadowParamsBufferHandle, 0);
        m_shadowParamsBufferHandle = {};
    }

    // 回收 GpuResourceManager 和 DescriptorHeap 的延迟释放
    if (m_descriptorHeaps) {
        m_descriptorHeaps->Reclaim(m_heapTag, PartitionType::Dsv, 0);
        m_descriptorHeaps->Reclaim(m_heapTag, PartitionType::Buffer, 0);

        // 释放阴影数据 SRV 槽
        if (m_shadowDataSrvBaseSlot != UINT32_MAX) {
            m_descriptorHeaps->Free(m_heapTag, PartitionType::Buffer, m_shadowDataSrvBaseSlot, 0);
            m_shadowDataSrvBaseSlot = UINT32_MAX;
        }

        // 释放阴影贴图 SRV 槽
        if (m_shadowMapSrvDirSlot != UINT32_MAX) {
            m_descriptorHeaps->Free(m_heapTag, PartitionType::Shadow, m_shadowMapSrvDirSlot, 0);
            m_shadowMapSrvDirSlot = UINT32_MAX;
        }
    }

    m_lightBuffer.Shutdown();
    m_shadowSampleBuffer.Shutdown();
    m_dirShadowRenderBuffer.Shutdown();
    m_spotShadowRenderBuffer.Shutdown();
    m_pointShadowBuffer.Shutdown();

    m_lightCBAddress = 0;
    m_shadowSampleAddress = 0;
    m_shadowDataSRV = {};
    m_shadowMapSRV = {};

    m_device = nullptr;
    m_descriptorHeaps = nullptr;
    m_initialized = false;
}

/**
 * @brief 更新并上传光源常量
 * @param currentFence 当前 fence 值，用于分配上传内存
 * @param completedFence 已完成的 fence 值，用于同步上传
 * @param cameraPos
 * @date 2026-06-03
 */
void LightManager::UpdateAndUpload(uint64_t currentFence, uint64_t completedFence, const Camera &camera) {
    if (!m_initialized)
        return;

    // 如果光源数据有变化，重建常量
    if (m_lightDirty) {
        RebuildLightConstants();
    }

    // 方向光依赖相机视锥体，必须每帧重建；点/聚光灯仅在脏时重建
    if (m_shadowDirty || !m_dirLights.empty()) {
        RebuildShadowConstants(camera);
        m_shadowDirty = false;
    }

    // 只在脏数据变化时才上传，光源数据是低频更新的
    if (m_lightDirty) {
        m_lightCBAddress = m_lightBuffer.AllocateUpload(&m_lightConstants, sizeof(LightConstants), currentFence);
        m_lightDirty = false;
    }

    if (!m_shadowParams.empty()) {
        m_shadowSampleAddress = m_shadowSampleBuffer.AllocateUpload(
            m_shadowParams.data(), static_cast<uint32_t>(m_shadowParams.size() * sizeof(ShadowParams)), currentFence,
            16);

        // 同步写入阴影采样参数 StructuredBuffer（UPLOAD 堆，直接 Map 写入）
        if (m_shadowParamsBufferHandle.IsValid()) {
            ID3D12Resource *resource = GpuResourceManager::GetInstance().GetResource(m_shadowParamsBufferHandle);
            if (resource) {
                void *mapped = nullptr;
                HRESULT mapHr = resource->Map(0, nullptr, &mapped);
                // 2026-08-19 防御加固：Map 失败时绝不 Unmap（#310）/memcpy（写 0x0），只记录日志
                // （原 assert 在 Release 构建失效；资源悬垂/设备移除时 Map 可能失败）
                if (FAILED(mapHr) || !mapped) {
                    Logger::Logger::GetInstance()->Error("[LightManager] shadowParams Map failed: hr=0x{:08X}",
                                                         (unsigned)mapHr);
                    // 2026-12-02：设备移除只记第一因（此类条目在日志里曾出现 2116 次，无新增信息）
                    if (mapHr == DXGI_ERROR_DEVICE_REMOVED)
                        DX12Engine::Renderer::Detail::LogDeviceRemovedReasonOnce(m_device, "LightManager/shadowParams");
                } else {
                    memcpy(mapped, m_shadowParams.data(), m_shadowParams.size() * sizeof(ShadowParams));
                    resource->Unmap(0, nullptr);
                }
            }
        }
    }
    // 上传方向光阴影 cbuffer（逐光源）并存储地址
    for (size_t i = 0; i < m_dirShadowCBConstants.size(); ++i) {
        D3D12_GPU_VIRTUAL_ADDRESS addr = m_dirShadowRenderBuffer.AllocateUpload(
            &m_dirShadowCBConstants[i], sizeof(DirLightShadowConstants), currentFence, 256);
        if (i == 0)
            m_dirShadow.cbvAddress = addr;
    }

    // 上传聚光灯阴影 cbuffer（逐光源）并存储地址
    for (size_t i = 0; i < m_spotShadowCBConstants.size(); ++i) {
        D3D12_GPU_VIRTUAL_ADDRESS addr = m_spotShadowRenderBuffer.AllocateUpload(
            &m_spotShadowCBConstants[i], sizeof(SpotLightShadowConstants), currentFence, 256);
        if (i < m_spotShadowResources.size())
            m_spotShadowResources[i].cbvAddress = addr;
    }

    // 上传点光源阴影常量并存储地址
    for (size_t i = 0; i < m_pointShadowConstants.size(); ++i) {
        D3D12_GPU_VIRTUAL_ADDRESS addr = m_pointShadowBuffer.AllocateUpload(
            &m_pointShadowConstants[i], sizeof(PointLightShadowConstants), currentFence, 256);
        if (i < m_pointShadowResources.size())
            m_pointShadowResources[i].cbvAddress = addr;
    }

    // 回收
    m_lightBuffer.Reclaim(completedFence);
    m_shadowSampleBuffer.Reclaim(completedFence);
    m_dirShadowRenderBuffer.Reclaim(completedFence);
    m_spotShadowRenderBuffer.Reclaim(completedFence);
    m_pointShadowBuffer.Reclaim(completedFence);
}

// ============================================================================
// 光源设置
// ============================================================================

void LightManager::Clear() {
    // 释放阴影贴图 GPU 资源
    if (m_dirShadow.isValid) {
        ReleaseShadowMap(m_dirShadow, 0);
    }
    for (auto &res : m_spotShadowResources) {
        if (res.isValid) {
            ReleaseShadowMap(res, 0);
        }
    }
    m_spotShadowResources.clear();
    for (auto &res : m_pointShadowResources) {
        if (res.isValid) {
            for (int f = 0; f < 6; ++f) {
                if (res.dsvSlots[f] != UINT32_MAX)
                    m_descriptorHeaps->Free(m_heapTag, PartitionType::Dsv, res.dsvSlots[f], 0);
            }
            if (res.srvBaseSlot != UINT32_MAX)
                m_descriptorHeaps->Free(m_heapTag, PartitionType::Shadow, res.srvBaseSlot, 0);
            if (res.arrayHandle.IsValid())
                DepthStencilPool::GetInstance().Free(res.arrayHandle, 0);
        }
    }
    m_pointShadowResources.clear();

    memset(&m_lightConstants, 0, sizeof(LightConstants));
    m_dirLights.clear();
    m_pointLights.clear();
    m_spotLights.clear();

    m_shadowParams.clear();
    m_dirShadowCBConstants.clear();
    m_spotShadowCBConstants.clear();
    m_pointShadowConstants.clear();
    m_lightDirty = true;
    m_lightDirty = true;
    m_shadowDirty = true;
}

void LightManager::ResetLightData() {
    m_dirLights.clear();
    m_pointLights.clear();
    m_spotLights.clear();
    memset(&m_lightConstants, 0, sizeof(LightConstants));
    // 环境光不受"清空灯列表"影响：从自有成员回填（单向数据流的运行期来源）
    m_lightConstants.AmbientLight = m_ambientLight;
    m_lightDirty = true;
    m_shadowDirty = true;
}

void LightManager::SetDirectionalLight(const Light &light, uint32_t index) {
    if (index >= MAX_LIGHTS)
        return;

    Light fixedLight = light;
    fixedLight.Direction.w = 0.0f; // 确保 .w=0

    // 方向光无距离衰减：falloff 统一归一为 0，语义是「未使用」。
    // 类型判别唯一依据是 Type（2026-11-30 光源计算大一统），FalloffEnd 不再参与类型推断。
    // 归一放在此处而非各调用点，是为一次性覆盖 Editor / Game 两条打包路径。
    fixedLight.FalloffStart = 0.0f;
    fixedLight.FalloffEnd = 0.0f;

    // 确保 m_dirLights 容量足够
    if (index >= m_dirLights.size()) {
        m_dirLights.resize(index + 1);
    }
    bool shadowChanged = index < m_dirLights.size() && (m_dirLights[index].CastShadow != fixedLight.CastShadow ||
                                                        m_dirLights[index].ShadowMapIndex != fixedLight.ShadowMapIndex);
    m_dirLights[index] = fixedLight;
    m_lightDirty = true;
    if (shadowChanged)
        m_shadowDirty = true;
}

void LightManager::SetAmbientLight(const DirectX::XMFLOAT4 &light) {
    m_ambientLight = light;                // 运行期唯一来源
    m_lightConstants.AmbientLight = light; // 立即写常量（等同步点重建+上传）
    m_lightDirty = true;
}

void LightManager::SetHasShadow(bool hasShadow) {
    if (m_hasShadow == hasShadow)
        return;
    m_hasShadow = hasShadow;
    m_lightDirty = true; // 触发 RebuildLightConstants + 重传 cbLights（lighting.hlsl gHasShadow 分支）
}

uint32_t LightManager::AddPointLight(const Light &light) {
    Light fixedLight = light;
    fixedLight.Position.w = 0.0f; // 确保 .w=0，避免污染 DirectXMath 向量运算
    fixedLight.Direction.w = 0.0f;
    if (fixedLight.Range <= 0.0f)
        fixedLight.Range = 10.0f;

    uint32_t index = static_cast<uint32_t>(m_pointLights.size());
    m_pointLights.push_back(fixedLight);
    m_lightDirty = true;
    return index;
}

void LightManager::SetPointLight(uint32_t index, const Light &light) {
    if (index < m_pointLights.size()) {
        bool shadowChanged = (m_pointLights[index].CastShadow != light.CastShadow) ||
                             (m_pointLights[index].ShadowMapIndex != light.ShadowMapIndex);
        m_pointLights[index] = light;
        m_lightDirty = true;
        if (shadowChanged)
            m_shadowDirty = true;
    }
}

void LightManager::RemovePointLight(uint32_t index) {
    if (index < m_pointLights.size()) {
        // 释放对应的阴影贴图
        if (index < m_pointShadowResources.size() && m_pointShadowResources[index].isValid) {
            ReleaseShadowMap(m_pointShadowResources[index], 0);
        }
        m_pointLights.erase(m_pointLights.begin() + index);
        if (index < m_pointShadowResources.size())
            m_pointShadowResources.erase(m_pointShadowResources.begin() + index);
        m_lightDirty = true;
        m_shadowDirty = true;
    }
}

uint32_t LightManager::AddSpotLight(const Light &light) {
    Light fixedLight = light;
    fixedLight.Position.w = 0.0f; // 确保 .w=0
    fixedLight.Direction.w = 0.0f;
    if (fixedLight.Range <= 0.0f)
        fixedLight.Range = 10.0f;

    uint32_t index = static_cast<uint32_t>(m_spotLights.size());
    m_spotLights.push_back(fixedLight);
    m_lightDirty = true;
    return index;
}

void LightManager::SetSpotLight(uint32_t index, const Light &light) {
    if (index < m_spotLights.size()) {
        bool shadowChanged = (m_spotLights[index].CastShadow != light.CastShadow) ||
                             (m_spotLights[index].ShadowMapIndex != light.ShadowMapIndex);
        m_spotLights[index] = light;
        m_lightDirty = true;
        if (shadowChanged)
            m_shadowDirty = true;
    }
}

void LightManager::RemoveSpotLight(uint32_t index) {
    if (index < m_spotLights.size()) {
        m_spotLights.erase(m_spotLights.begin() + index);
        m_lightDirty = true;
        m_shadowDirty = true;
    }
}

const SpotShadowResources &LightManager::GetSpotShadowResource(uint32_t index) const {
    static SpotShadowResources invalid = {};
    return (index < m_spotShadowResources.size()) ? m_spotShadowResources[index] : invalid;
}

const PointShadowResources &LightManager::GetPointShadowResource(uint32_t index) const {
    static PointShadowResources invalid = {};
    return (index < m_pointShadowResources.size()) ? m_pointShadowResources[index] : invalid;
}

// ============================================================================
// 通用光源访问
// ============================================================================

uint32_t LightManager::GetLightCount(LightType type) const {
    switch (type) {
    case LightType::Directional:
        return m_lightConstants.NumDirLights;
    case LightType::Point:
        return m_lightConstants.NumPointLights;
    case LightType::Spot:
        return m_lightConstants.NumSpotLights;
    default:
        return 0;
    }
}

const Light *LightManager::GetLight(LightType type, uint32_t index) const {
    switch (type) {
    case LightType::Directional:
        return (index < m_dirLights.size()) ? &m_dirLights[index] : nullptr;
    case LightType::Point:
        return (index < m_pointLights.size()) ? &m_pointLights[index] : nullptr;
    case LightType::Spot:
        return (index < m_spotLights.size()) ? &m_spotLights[index] : nullptr;
    default:
        return nullptr;
    }
}

// ============================================================================
// 内部实现 — 重建常量数组
// ============================================================================

void LightManager::RebuildLightConstants() {
    uint32_t offset = 0;

    // 复制方向光到 Lights[0..NumDirLights-1]
    m_lightConstants.NumDirLights = static_cast<uint32_t>(m_dirLights.size());
    for (size_t i = 0; i < m_dirLights.size() && offset < MAX_LIGHTS; ++i) {
        Light light = m_dirLights[i];
        light.Type = 0.0f; // Directional
        // 闪电（2026-12-03）：只放大方向光（太阳），蓝通道多给一点 → 偏冷；
        //   倍率由 WeatherManager 状态机给出，Editor 每帧 SetLightningFlash 传入（变化才置脏）。
        if (m_lightningFactor > 1.0f) {
            light.Strength.x *= m_lightningFactor;
            light.Strength.y *= m_lightningFactor;
            light.Strength.z *= m_lightningFactor * 1.1f;
        }
        m_lightConstants.Lights[offset++] = light;
    }

    // 复制点光源
    m_lightConstants.NumPointLights = static_cast<uint32_t>(m_pointLights.size());
    for (size_t i = 0; i < m_pointLights.size() && offset < MAX_LIGHTS; ++i) {
        Light light = m_pointLights[i];
        light.Type = 1.0f; // Point
        m_lightConstants.Lights[offset++] = light;
    }

    // 复制聚光灯
    m_lightConstants.NumSpotLights = static_cast<uint32_t>(m_spotLights.size());
    for (size_t i = 0; i < m_spotLights.size() && offset < MAX_LIGHTS; ++i) {
        Light light = m_spotLights[i];
        light.Type = 2.0f; // Spot
        m_lightConstants.Lights[offset++] = light;
    }

    m_lightConstants.Pad[0] = m_hasShadow ? 1.0f : 0.0f;
}

void LightManager::RebuildShadowConstants(const Camera &camera) {
    // 方向光阴影采样参数
    m_shadowParams.clear();
    m_dirShadowCBConstants.clear();

    for (size_t i = 0; i < m_dirLights.size(); ++i) {
        ShadowParams params = {};
        params.Type = 0; // Directional
        ComputeDirShadowMatrix(m_dirLights[i], params, camera);
        params.ShadowMapIndex = m_dirShadow.isValid ? m_dirShadow.srvSlot : UINT32_MAX;
        m_shadowParams.push_back(params);
    }

    // 方向光阴影 cbuffer（供 ShadowRenderer b1 渲染 Pass 使用，仅需 VP 矩阵）
    for (size_t i = 0; i < m_shadowParams.size(); ++i) {
        if (m_shadowParams[i].Type == 0) { // Directional
            DirLightShadowConstants cbConst = {};
            cbConst.LightViewProj = m_shadowParams[i].LightViewProj;
            m_dirShadowCBConstants.push_back(cbConst);
        }
    }

    // 点光源阴影采样参数
    for (size_t i = 0; i < m_pointLights.size(); ++i) {
        ShadowParams params = {};
        params.Type = 1; // Point
        const auto &light = m_pointLights[i];
        params.LightPosition = DirectX::XMFLOAT3(light.Position.x, light.Position.y, light.Position.z);
        params.Range = light.Range;
        params.Bias = light.ShadowBias;
        params.ShadowStrength = light.CastShadow;
        params.ShadowMapSize = 1024.0f; // 缓存贴图分辨率
        params.ShadowMapIndex = (i < m_pointShadowResources.size() && m_pointShadowResources[i].isValid)
                                    ? m_pointShadowResources[i].srvBaseSlot
                                    : UINT32_MAX;
        m_shadowParams.push_back(params);
    }

    // 点光源阴影常量（VP 矩阵，仅供渲染 Pass 使用，非采样）
    m_pointShadowConstants.clear();
    for (size_t i = 0; i < m_pointLights.size(); ++i) {
        PointLightShadowConstants constants = {};
        ComputePointShadowMatrices(m_pointLights[i], constants);
        m_pointShadowConstants.push_back(constants);
    }

    // 聚光灯阴影采样参数 + 渲染常量
    m_spotShadowCBConstants.clear();
    for (size_t i = 0; i < m_spotLights.size(); ++i) {
        ShadowParams params = {};
        params.Type = 2; // Spot
        ComputeSpotShadowMatrix(m_spotLights[i], params);
        uint32_t srvSlot = (i < m_spotShadowResources.size() && m_spotShadowResources[i].isValid)
                               ? m_spotShadowResources[i].srvSlot
                               : UINT32_MAX;
        params.ShadowMapIndex = srvSlot;
        params.ShadowMapSize = 1024.0f;
        m_shadowParams.push_back(params);

        // 渲染常量（供 ShadowRenderer b1 使用，仅需 VP 矩阵）
        SpotLightShadowConstants cbConst = {};
        cbConst.LightViewProj = params.LightViewProj;
        m_spotShadowCBConstants.push_back(cbConst);
    }

    // 更新各光源的 ShadowMapIndex，使其直接指向 gShadowParams[] 中的对应项
    uint32_t shadowIdx = 0;
    for (size_t i = 0; i < m_dirLights.size(); ++i, ++shadowIdx)
        m_dirLights[i].ShadowMapIndex = static_cast<float>(shadowIdx);
    for (size_t i = 0; i < m_pointLights.size(); ++i, ++shadowIdx)
        m_pointLights[i].ShadowMapIndex = static_cast<float>(shadowIdx);
    for (size_t i = 0; i < m_spotLights.size(); ++i, ++shadowIdx)
        m_spotLights[i].ShadowMapIndex = static_cast<float>(shadowIdx);
    // [CullDiag] 内容安全断言：阴影采样参数不得超过 UPLOAD buffer 容量（MAX_LIGHTS × ShadowParams）
    // RebuildShadowConstants push_back 无显式上限，堆损坏/越界写会导致 size 异常 → memcpy 越界写 UPLOAD 堆
    assert(m_shadowParams.size() <= MAX_LIGHTS && "[CullDiag] shadowParams size > MAX_LIGHTS (heap corruption?)");
}

void LightManager::ComputeDirShadowMatrix(const Light &light, ShadowParams &outParams, const Camera &mainCamera) {
    using namespace DirectX;

    // 1. 阴影覆盖范围（正交盒半宽）——2026-12-02：由成员变量驱动（可被 SetShadowDistance 收紧）
    // 2026-08-15 用户定案：范围大幅扩大（30→300），无需担心精度——方向光阴影覆盖全场景。
    // 此前半宽 30 仅覆盖相机近旁小区域 → 场景大部分无阴影 + 相机移动时正交盒内容逐帧
    // 剧烈变化（怪异）。扩大后盒子远大于场景局部，相机移动内容变化平滑（参考大型引擎
    // UE CSM：跟随相机 + 范围覆盖足够大）。
    // 2026-12-02 诊断：改为按场景实体范围自动收紧（见 EditorShadowRenderSystem 的 shadow-box 跟随相机），
    //   600 单位盒把 2048 贴图摊薄到 texel≈0.29 世界单位，小场景阴影必然糊；
    //   收紧到实体包围范围（如 30 单位）后 texel≈0.015，阴影边缘才有分辨力。
    const float SHADOW_DISTANCE = m_shadowDistance;                      // 正交盒半宽（可设）
    const float MAX_RANGE = (std::max)(600.0f, m_shadowDistance * 2.0f); // XY 覆盖上限（不小于盒宽）
    const float EXPAND = 2.0f;                                           // 包围盒扩大值

    // 2. 构建视锥体并获取角点
    // 2026-08-13 修复（用户方向）：方向光正交盒【固定到场景中心】——替代"每帧跟随相机"
    // （shadowCamera=mainCamera 的视锥角点 AABB）。原实现相机移动时正交盒逐帧重建 →
    // 阴影贴图内容逐帧变化 → 严重频闪 + 盒内背景像素误判阴影（黑色矩形块跟随相机）。
    // 固定场景中心后：相机移动阴影贴图内容稳定（仅光源方向变），频闪消除。
    // 2026-08-13 二次修复（矩形块轮廓）：固定盒半宽 SHADOW_DISTANCE*0.5=15 恰好等于 shadow_test
    // 地面半宽（scale 30×30 → ±15）——地面边缘正落在正交盒边界 → 边缘像素 UV/z 越界/边界伪影
    // → 矩形轮廓投射到地面。半宽扩大为 SHADOW_DISTANCE（30）覆盖地面 + 余量，消除边界伪影。
    // 2026-08-15（用户定案）：半宽 30→300 再扩大——覆盖全场景（相机远离中心时阴影不消失），
    // 无需担心精度（单级联方向光，texel 密度足够）；固定中心不跟随相机（对齐大型引擎方向光）。
    Frustum cameraFrustum;

    // ── 2026-12-02 排查收敛：**默认强制固定阴影中心**，跟随主相机分支停用（留开关） ──
    // 现状取证：`SetShadowCenter` 全仓无调用者 → `m_shadowCenterSet` 恒 false →
    //           历史代码一直走下方"跟随相机"分支：盒中心 = mainCamera.Position 每帧平移，
    //           阴影贴图内容随相机变化，无法与理论值做静态对照（单步/RenderDoc 比对困难）。
    // 本轮改法：固定中心（`m_shadowCenter`，未显式设置时为世界原点），盒半宽仍 SHADOW_DISTANCE。
    //           需要恢复"跟随相机"时把本开关置 true（且不调用 SetShadowCenter）。
    // 2026-12-03 用户定案（参考大型引擎）：**恢复跟随主相机**，并把盒收紧到相机附近（默认半宽 60）——
    //           单级联紧凑盒（UE CSM cascade0 / Unity 主光阴影同思路）才有可用 texel 密度；
    //           开关改运行期成员 `m_shadowFollowCamera`（默认 true），并可用 ClearShadowCenter() 释放固定中心。
    if (m_shadowFollowCamera && !m_shadowCenterSet) {
        // 2026-08-15 回退分支（用户定案，现已停用）：正交投影平移到相机观察点（偏移语义，方向光无位置）——
        // 盒中心 = 相机观察点（每帧平移跟随），盒半宽固定 SHADOW_DISTANCE（不随视锥缩放），
        // 盒方向由光源方向决定（后续 lightView 计算，与相机朝向无关）。对齐 UE CSM（级联盒跟随
        // 相机位置 + texel 对齐）。替代原 BuildFromCamera 视锥角点 AABB——相机转动时视锥角点
        // AABB 逐帧重建 → 正交盒 sub-texel 变化 → 阴影边缘错位/闪烁（texel 对齐缓解未根治）。
        // 固定盒 + 中心跟随：相机移动只平移盒（方向不变），覆盖稳定。
        const float halfRange = SHADOW_DISTANCE;
        const XMFLOAT3 &camPos = mainCamera.Position;
        FrustumUtils::BuildFromMatrix(cameraFrustum,
                                      Depth::OrthographicOffCenterLH(camPos.x - halfRange, camPos.x + halfRange,
                                                                     camPos.y - halfRange, camPos.y + halfRange,
                                                                     camPos.z - halfRange, camPos.z + halfRange));
    } else {
        // 固定场景中心立方体（半宽 SHADOW_DISTANCE，覆盖场景中心区域含地面边缘余量）
        const float halfRange = SHADOW_DISTANCE;
        const XMFLOAT3 &c = m_shadowCenter;
        FrustumUtils::BuildFromMatrix(cameraFrustum, Depth::OrthographicOffCenterLH(c.x - halfRange, c.x + halfRange,
                                                                                    c.y - halfRange, c.y + halfRange,
                                                                                    c.z - halfRange, c.z + halfRange));
    }

    const auto &worldCorners = cameraFrustum.corners;

    // 3. 光源方向
    XMVECTOR lightDir = XMLoadFloat4(&light.Direction);
    lightDir = XMVector3Normalize(lightDir);

    // 4. 计算视锥体中心
    XMVECTOR centerVec = XMVectorZero();
    for (int i = 0; i < 8; ++i) {
        centerVec = XMVectorAdd(centerVec, XMLoadFloat3(&worldCorners[i]));
    }
    centerVec = XMVectorScale(centerVec, 1.0f / 8.0f);

    // 5. 构建光源视图矩阵
    float distance = MAX_RANGE * 1.5f;
    XMVECTOR lightPos = XMVectorSubtract(centerVec, XMVectorScale(lightDir, distance));
    XMVECTOR target = centerVec;
    // up 退化防御（2026-08-13 P0）：lightDir 与 up=(0,1,0) 平行反向时（垂直向下光源，
    // 如旧硬编码 (0,-1,0)）XMMatrixLookAtLH 叉积退化为零 → 视图矩阵 NaN → 阴影贴图异常。
    // 平行判定：|dot(lightDir, up)| > 0.999
    XMVECTOR up = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    if (fabsf(XMVectorGetX(XMVector3Dot(lightDir, up))) > 0.999f)
        up = XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f); // 换 +X 为 up，消除退化

    XMMATRIX lightView = XMMatrixLookAtLH(lightPos, target, up);

    // 6. 将角点转换到光源空间，计算 AABB
    XMVECTOR lightSpaceMin = XMVectorSet(FLT_MAX, FLT_MAX, FLT_MAX, 0.0f);
    XMVECTOR lightSpaceMax = XMVectorSet(-FLT_MAX, -FLT_MAX, -FLT_MAX, 0.0f);

    for (int i = 0; i < 8; ++i) {
        XMVECTOR corner = XMLoadFloat3(&worldCorners[i]);
        XMVECTOR lightSpaceCorner = XMVector3TransformCoord(corner, lightView);
        lightSpaceMin = XMVectorMin(lightSpaceMin, lightSpaceCorner);
        lightSpaceMax = XMVectorMax(lightSpaceMax, lightSpaceCorner);
    }

    // 7. 扩大包围盒并限制范围
    XMVECTOR expand = XMVectorSet(EXPAND, EXPAND, EXPAND * 2.0f, 0.0f);
    lightSpaceMin = XMVectorSubtract(lightSpaceMin, expand);
    lightSpaceMax = XMVectorAdd(lightSpaceMax, expand);

    float l = XMVectorGetX(lightSpaceMin);
    float r = XMVectorGetX(lightSpaceMax);
    float b = XMVectorGetY(lightSpaceMin);
    float t = XMVectorGetY(lightSpaceMax);
    float n = XMVectorGetZ(lightSpaceMin);
    float f = XMVectorGetZ(lightSpaceMax);

    // 限制最大范围
    float rangeX = r - l;
    float rangeY = t - b;
    if (rangeX > MAX_RANGE) {
        float centerX = (l + r) * 0.5f;
        l = centerX - MAX_RANGE * 0.5f;
        r = centerX + MAX_RANGE * 0.5f;
    }
    if (rangeY > MAX_RANGE) {
        float centerY = (b + t) * 0.5f;
        b = centerY - MAX_RANGE * 0.5f;
        t = centerY + MAX_RANGE * 0.5f;
    }

    if (r <= l)
        r = l + 1.0f;
    if (t <= b)
        t = b + 1.0f;
    if (f <= n)
        f = n + 1.0f;

    // 8. texel 对齐（2026-08-15 用户定案，UE PreShadowTranslation 同款）：正交盒中心 snap 到
    // 阴影贴图像素网格——相机移动时正交盒逐 texel 整数步进，消除 sub-texel 投影移动
    // → 阴影边缘错位/闪烁（此前"相机跟随怪异"根因是正交盒逐帧 sub-texel 变化）。
    // texel 世界尺寸 = 正交盒范围 / 阴影贴图分辨率（2048），中心 round 到 texel 网格后
    // 以 snappedCenter 重新计算边界（范围不变，仅平移对齐）。精度不敏感（范围大）。
    {
        const float shadowMapSize = 2048.0f; // 与 outParams.ShadowMapSize 一致（步骤 9）
        const float texelWorldX = (r - l) / shadowMapSize;
        const float texelWorldY = (t - b) / shadowMapSize;
        const float centerX = (l + r) * 0.5f;
        const float centerY = (b + t) * 0.5f;
        const float snappedCenterX = std::round(centerX / texelWorldX) * texelWorldX;
        const float snappedCenterY = std::round(centerY / texelWorldY) * texelWorldY;
        const float halfX = (r - l) * 0.5f;
        const float halfY = (t - b) * 0.5f;
        l = snappedCenterX - halfX;
        r = snappedCenterX + halfX;
        b = snappedCenterY - halfY;
        t = snappedCenterY + halfY;
    }

    // 9. 构建正交投影矩阵
    XMMATRIX lightProj = Depth::OrthographicOffCenterLH(l, r, b, t, n, f);
    XMMATRIX viewProj = XMMatrixMultiply(lightView, lightProj);
    XMStoreFloat4x4(&outParams.LightViewProj, viewProj);

    // 10. 参数设置
    outParams.ShadowMapSize = 2048.0f;
    // 2026-12-03 修正（接收侧偏置 + 法线偏移定标）：
    //   ① Bias 语义 = **接收侧深度容差**，必须与采样侧 `compareDepth = z + Bias`（Reversed-Z）配合。
    //      正交投影下 NDC 的 1 单位 ≈ (f-n) 世界单位 → 取「2 texel 世界尺寸」换算成 NDC；
    //      此前固定 0.005 是点光（透视）口径，在数百世界单位的正交深度跨度下等价于
    //      1~3 世界单位的 peter-panning（也正是"屋顶/墙体阴影分离"的观感来源之一）。
    //   ② NormalBias 按 texel 世界尺寸定标（法线偏移的常规量级 = 1 texel），
    //      并在采样侧改为沿**接收面法线**应用（此前沿 lightDir，对竖直墙面语义无效）。
    {
        const float texelWorld = (r - l) / outParams.ShadowMapSize;
        const float depthSpan = ((f - n) > 1.0f) ? (f - n) : 1.0f;
        const float biasWorld = 2.0f * texelWorld; // 2 texel 世界尺寸的接收侧容差
        outParams.Bias = biasWorld / depthSpan;    // → NDC（采样侧 +Bias）
        // 法线偏移保守化：NOS 沿**法线**、在光空间变换前施加，过大在掠射面会造成阴影收缩/漏光
        //   （尤其薄屋顶压在墙体上时）。取半个 texel 且上限 0.1 世界单位——只用来压 acne，
        //   不承担"让阴影离开本体"的职责（那是上面 Bias 的事）。
        outParams.NormalBias = (std::min)((std::max)(texelWorld * 0.5f, 0.02f), 0.1f);
    }
    outParams.ShadowStrength = 1.0f;
    outParams.ShadowMapIndex = 0;

    // ── 2026-12-02 阴影关键量诊断（每 120 帧一条）：与理论值 / RenderDoc 单步对照 ──
    // 判读要点：
    //   · center 应恒为 (0,0,0)（固定中心模式）；若随相机动说明仍走了"跟随相机"分支；
    //   · m[0]/m[1] 行 = 正交缩放 1/(r-l)、1/(t-b)；m[2] 行是 **Reversed-Z** 的 z 映射（近→1 远→0），
    //     若 f-n 过小会被压平 → 阴影全黑或全白；
    //   · bias/normalBias 与本轮场景亮度（环境光 0.20 / 直射 4.0）配合，过大则阴影脱离本体（peter-panning）。
    {
        static uint32_t s_shadowDiagFrame = 0;
        if ((++s_shadowDiagFrame % 120) == 1) {
            const XMFLOAT4X4 &vp = outParams.LightViewProj;
            Logger::Logger::GetInstance()->Info(
                "[ShadowDiag] dir=({:.3f},{:.3f},{:.3f}) center=({:.1f},{:.1f},{:.1f}) halfRange={:.1f} "
                "l/r/b/t=({:.2f},{:.2f},{:.2f},{:.2f}) n/f=({:.2f},{:.2f}) size={:.0f} bias={:.4f}/normal={:.3f}",
                XMVectorGetX(lightDir), XMVectorGetY(lightDir), XMVectorGetZ(lightDir), m_shadowCenter.x,
                m_shadowCenter.y, m_shadowCenter.z, SHADOW_DISTANCE, l, r, b, t, n, f, outParams.ShadowMapSize,
                outParams.Bias, outParams.NormalBias);
            Logger::Logger::GetInstance()->Info(
                "[ShadowDiag] LightViewProj: [{:.3f} {:.3f} {:.3f} {:.3f}] [{:.3f} {:.3f} {:.3f} {:.3f}] "
                "[{:.3f} {:.3f} {:.3f} {:.3f}] [{:.3f} {:.3f} {:.3f} {:.3f}]",
                vp.m[0][0], vp.m[0][1], vp.m[0][2], vp.m[0][3], vp.m[1][0], vp.m[1][1], vp.m[1][2], vp.m[1][3],
                vp.m[2][0], vp.m[2][1], vp.m[2][2], vp.m[2][3], vp.m[3][0], vp.m[3][1], vp.m[3][2], vp.m[3][3]);
        }
    }
}

void LightManager::ComputePointShadowMatrices(const Light &light, PointLightShadowConstants &outConstants) {
    using namespace DirectX;

    XMVECTOR lightPos = XMLoadFloat4(&light.Position);
    float range = light.Range > 0.0f ? light.Range : 10.0f;
    float nearZ = 1.0f;

    // 6 个面的方向 + 上向量
    static const XMVECTORF32 faceDirs[6] = {
        {{1, 0, 0, 0}}, {{-1, 0, 0, 0}}, {{0, 1, 0, 0}}, {{0, -1, 0, 0}}, {{0, 0, 1, 0}}, {{0, 0, -1, 0}},
    };
    static const XMVECTORF32 faceUps[6] = {
        {{0, 1, 0, 0}}, {{0, 1, 0, 0}}, {{0, 0, -1, 0}}, {{0, 0, 1, 0}}, {{0, 1, 0, 0}}, {{0, 1, 0, 0}},
    };

    XMMATRIX proj = Depth::PerspectiveFovLH(XM_PIDIV2, 1.0f, nearZ, range);

    for (int face = 0; face < 6; ++face) {
        XMMATRIX view = XMMatrixLookAtLH(lightPos, XMVectorAdd(lightPos, faceDirs[face].v), faceUps[face].v);
        XMStoreFloat4x4(&outConstants.LightViewProj[face], XMMatrixMultiply(view, proj));
    }
}

void LightManager::ComputeSpotShadowMatrix(const Light &light, ShadowParams &outParams) {
    using namespace DirectX;

    XMVECTOR pos = XMLoadFloat4(&light.Position);
    XMVECTOR dir = XMLoadFloat4(&light.Direction);
    dir = XMVector3Normalize(dir);

    // 方向为零向量时跳过（防止 LookAtLH/PerspectiveFovLH 断言）
    if (XMVector3Equal(dir, XMVectorZero()))
        return;

    XMVECTOR target = XMVectorAdd(pos, dir);
    XMVECTOR up = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    if (fabsf(XMVectorGetY(dir)) > 0.99f) {
        up = XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f);
    }

    XMMATRIX view = XMMatrixLookAtLH(pos, target, up);
    float nearPlane = 0.1f;
    float farPlane = light.Range > 0.1f ? light.Range : 50.0f;
    // 确保 far > near，防止 XMMatrixPerspectiveFovLH 断言
    if (farPlane <= nearPlane + 0.001f)
        farPlane = nearPlane + 10.0f;
    float fov = XMConvertToRadians(45.0f); // 固定视场角 45°
    XMMATRIX proj = Depth::PerspectiveFovLH(fov, 1.0f, nearPlane, farPlane);
    XMMATRIX vp = XMMatrixMultiply(view, proj);

    XMStoreFloat4x4(&outParams.LightViewProj, vp);
    outParams.LightPosition = XMFLOAT3(light.Position.x, light.Position.y, light.Position.z);
    outParams.Range = light.Range;
    outParams.ShadowMapSize = 1024.0f;
    outParams.Bias = light.ShadowBias > 0.0f ? light.ShadowBias : 0.005f;
    outParams.NormalBias = 0.02f;
    outParams.ShadowStrength = light.CastShadow;
}

// ============================================================================
// 阴影贴图资源管理
// ============================================================================

/**
 * @brief 创建方向光阴影贴图
 * @param lightIndex
 * @param resolution
 * @date 2026-06-04
 */
void LightManager::CreateShadowMapForDirectionalLight(uint32_t lightIndex, uint32_t resolution,
                                                      uint64_t completeFence) {
    if (!m_initialized || !m_descriptorHeaps)
        return;

    auto &dsPool = DepthStencilPool::GetInstance();

    // 释放旧资源
    if (m_dirShadow.isValid) {
        ReleaseShadowMap(m_dirShadow, completeFence);
    }

    m_dirShadow = {};
    m_dirShadow.resolution = resolution;

    // 1. 通过 DepthStencilPool 创建深度纹理
    DepthStencilDesc dsDesc = {};
    dsDesc.width = resolution;
    dsDesc.height = resolution;
    dsDesc.format = DXGI_FORMAT_D32_FLOAT;
    dsDesc.arraySize = 1;
    dsDesc.flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    dsDesc.sampleDesc.Count = 1;
    dsDesc.name = L"ShadowMap_Depth";

    D3D12_CLEAR_VALUE clearValue = {};
    clearValue.Format = DXGI_FORMAT_D32_FLOAT;
    clearValue.DepthStencil.Depth = 0.0f; // Reversed-Z：远值 = 0（与清除调用一致）
    dsDesc.clearValue = clearValue;

    m_dirShadow.handle = dsPool.Allocate(dsDesc, m_heapTag);
    if (!m_dirShadow.handle.IsValid()) {
        return;
    }

    ID3D12Resource *depthTexture = dsPool.GetResource(m_dirShadow.handle);

    // 2. 分配 DSV 槽并创建 DSV
    m_dirShadow.dsvSlot = m_descriptorHeaps->Allocate(m_heapTag, PartitionType::Dsv);
    if (m_dirShadow.dsvSlot == UINT32_MAX) {
        dsPool.Free(m_dirShadow.handle, 0);
        m_dirShadow = {};
        return;
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
    dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    dsvDesc.Texture2D.MipSlice = 0;
    m_device->CreateDepthStencilView(
        depthTexture, &dsvDesc, m_descriptorHeaps->GetCpuHandle(PartitionType::Dsv, m_dirShadow.dsvSlot, m_heapTag));

    // 3. 分配 SRV 槽并创建 SRV（Shadow 分区，Texture2DArray 1 slice）
    m_dirShadow.srvSlot = m_descriptorHeaps->Allocate(m_heapTag, PartitionType::Shadow);
    if (m_dirShadow.srvSlot == UINT32_MAX) {
        m_descriptorHeaps->Free(m_heapTag, PartitionType::Dsv, m_dirShadow.dsvSlot, 0);
        dsPool.Free(m_dirShadow.handle, 0);
        m_dirShadow = {};
        return;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2DArray.MipLevels = 1;
    srvDesc.Texture2DArray.FirstArraySlice = 0;
    srvDesc.Texture2DArray.ArraySize = 1;
    m_device->CreateShaderResourceView(
        depthTexture, &srvDesc, m_descriptorHeaps->GetCpuHandle(PartitionType::Shadow, m_dirShadow.srvSlot, m_heapTag));

    // 如果 Shadow 分区已有预分配槽位，也创建该槽位的 SRV（供 gShadowMaps[] 无界数组索引）
    if (m_shadowMapSrvDirSlot != UINT32_MAX) {
        m_device->CreateShaderResourceView(
            depthTexture, &srvDesc,
            m_descriptorHeaps->GetCpuHandle(PartitionType::Shadow, m_shadowMapSrvDirSlot, m_heapTag));
    }

    // 2026-12-02 阴影资源日志：影图**创建**（含 DSV/SRV 槽位与资源指针）——
    //   若这条在长跑中重复出现，说明影图在被反复重建（渐进劣化/帧率下降的重大嫌疑）。
    Logger::Logger::GetInstance()->Info(
        "[LightManager] 方向光阴影图创建: light={} res={}x{} dsvSlot={} srvSlot={} depth=0x{:X} fence={}", lightIndex,
        resolution, resolution, m_dirShadow.dsvSlot, m_dirShadow.srvSlot,
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(depthTexture)), completeFence);

    m_dirShadow.isValid = true;
    m_shadowDirty = true;
}

void LightManager::CreateShadowMapForSpotLight(uint32_t lightIndex, uint32_t resolution, uint64_t completeFence) {
    if (!m_initialized || !m_descriptorHeaps)
        return;

    // 确保 shadow resources 数组大小匹配
    if (lightIndex >= m_spotShadowResources.size()) {
        m_spotShadowResources.resize(lightIndex + 1);
    }

    // 释放旧资源
    auto &prev = m_spotShadowResources[lightIndex];
    if (prev.isValid) {
        ReleaseShadowMap(prev, completeFence);
    }

    auto &shadow = m_spotShadowResources[lightIndex];
    shadow = {};
    shadow.resolution = resolution;

    auto &dsPool = DepthStencilPool::GetInstance();

    DepthStencilDesc dsDesc = {};
    dsDesc.width = resolution;
    dsDesc.height = resolution;
    dsDesc.format = DXGI_FORMAT_D32_FLOAT;
    dsDesc.arraySize = 1;
    dsDesc.flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    dsDesc.sampleDesc.Count = 1;
    dsDesc.name = L"SpotShadowMap_Depth";

    D3D12_CLEAR_VALUE clearValue = {};
    clearValue.Format = DXGI_FORMAT_D32_FLOAT;
    clearValue.DepthStencil.Depth = 0.0f; // Reversed-Z：远值 = 0（与清除调用一致）
    dsDesc.clearValue = clearValue;

    shadow.handle = dsPool.Allocate(dsDesc, m_heapTag);
    if (!shadow.handle.IsValid())
        return;

    ID3D12Resource *depthTexture = dsPool.GetResource(shadow.handle);

    shadow.dsvSlot = m_descriptorHeaps->Allocate(m_heapTag, PartitionType::Dsv);
    if (shadow.dsvSlot == UINT32_MAX) {
        dsPool.Free(shadow.handle, 0);
        shadow = {};
        return;
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
    dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    dsvDesc.Texture2D.MipSlice = 0;
    m_device->CreateDepthStencilView(depthTexture, &dsvDesc,
                                     m_descriptorHeaps->GetCpuHandle(PartitionType::Dsv, shadow.dsvSlot, m_heapTag));

    shadow.srvSlot = m_descriptorHeaps->Allocate(m_heapTag, PartitionType::Shadow);
    if (shadow.srvSlot == UINT32_MAX) {
        m_descriptorHeaps->Free(m_heapTag, PartitionType::Dsv, shadow.dsvSlot, 0);
        dsPool.Free(shadow.handle, 0);
        shadow = {};
        return;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2DArray.MipLevels = 1;
    srvDesc.Texture2DArray.FirstArraySlice = 0;
    srvDesc.Texture2DArray.ArraySize = 1;
    m_device->CreateShaderResourceView(
        depthTexture, &srvDesc, m_descriptorHeaps->GetCpuHandle(PartitionType::Shadow, shadow.srvSlot, m_heapTag));

    shadow.isValid = true;
    m_shadowDirty = true;
}

void LightManager::CreateShadowMapForPointLight(uint32_t lightIndex, uint32_t resolution, uint64_t completeFence) {
    if (!m_initialized)
        return;

    // 确保 shadow resources 数组大小匹配
    if (lightIndex >= m_pointShadowResources.size()) {
        m_pointShadowResources.resize(lightIndex + 1);
    }

    // 释放旧资源
    auto &prev = m_pointShadowResources[lightIndex];
    if (prev.isValid) {
        // 释放逐 slice DSV 槽
        for (int f = 0; f < 6; ++f) {
            if (prev.dsvSlots[f] != UINT32_MAX)
                m_descriptorHeaps->Free(m_heapTag, PartitionType::Dsv, prev.dsvSlots[f], 0);
            prev.dsvSlots[f] = UINT32_MAX;
        }
        // 释放数组纹理
        if (prev.arrayHandle.IsValid())
            DepthStencilPool::GetInstance().Free(prev.arrayHandle, completeFence);
        if (prev.srvBaseSlot != UINT32_MAX)
            m_descriptorHeaps->Free(m_heapTag, PartitionType::Shadow, prev.srvBaseSlot, 0);
    }

    auto &shadow = m_pointShadowResources[lightIndex];
    shadow = {};
    for (auto &s : shadow.dsvSlots)
        s = UINT32_MAX;
    shadow.resolution = resolution;

    // 分配 2D 纹理数组（6 slice）作为点光源阴影贴图
    auto &dsPool = DepthStencilPool::GetInstance();
    DepthStencilDesc dsDesc = {};
    dsDesc.width = resolution;
    dsDesc.height = resolution;
    dsDesc.format = DXGI_FORMAT_D32_FLOAT;
    dsDesc.arraySize = 6;
    dsDesc.flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    dsDesc.sampleDesc.Count = 1;
    dsDesc.name = L"PointShadow_Array";

    D3D12_CLEAR_VALUE clearValue = {};
    clearValue.Format = DXGI_FORMAT_D32_FLOAT;
    clearValue.DepthStencil.Depth = 0.0f; // Reversed-Z：远值 = 0（与清除调用一致）
    dsDesc.clearValue = clearValue;

    // 全数组 DSV（用于 ClearDepthStencilView）
    D3D12_DEPTH_STENCIL_VIEW_DESC arrayDsvDesc = {};
    arrayDsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
    arrayDsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
    arrayDsvDesc.Texture2DArray.MipSlice = 0;
    arrayDsvDesc.Texture2DArray.FirstArraySlice = 0;
    arrayDsvDesc.Texture2DArray.ArraySize = 6;

    shadow.arrayHandle = dsPool.Allocate(dsDesc, m_heapTag, &arrayDsvDesc);
    if (!shadow.arrayHandle.IsValid()) {
        return;
    }

    // 创建逐 slice DSV
    ID3D12Resource *resource = dsPool.GetResource(shadow.arrayHandle);
    for (int face = 0; face < 6; ++face) {
        shadow.dsvSlots[face] = m_descriptorHeaps->Allocate(m_heapTag, PartitionType::Dsv);
        if (shadow.dsvSlots[face] == UINT32_MAX) {
            // 失败时释放已创建的
            for (int f = 0; f < face; ++f) {
                m_descriptorHeaps->Free(m_heapTag, PartitionType::Dsv, shadow.dsvSlots[f], 0);
                shadow.dsvSlots[f] = UINT32_MAX;
            }
            dsPool.Free(shadow.arrayHandle, completeFence);
            shadow.arrayHandle = {};
            return;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle =
            m_descriptorHeaps->GetCpuHandle(PartitionType::Dsv, shadow.dsvSlots[face], m_heapTag);

        D3D12_DEPTH_STENCIL_VIEW_DESC perSliceDesc = {};
        perSliceDesc.Format = DXGI_FORMAT_D32_FLOAT;
        perSliceDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        perSliceDesc.Texture2DArray.MipSlice = 0;
        perSliceDesc.Texture2DArray.FirstArraySlice = face;
        perSliceDesc.Texture2DArray.ArraySize = 1;

        m_device->CreateDepthStencilView(resource, &perSliceDesc, dsvHandle);
    }

    // 分配 SRV 槽并创建 Texture2DArray SRV（6 slice，供 gShadowMaps[] 索引）
    {
        shadow.srvBaseSlot = m_descriptorHeaps->Allocate(m_heapTag, PartitionType::Shadow);
        if (shadow.srvBaseSlot == UINT32_MAX) {
            // 失败回滚
            for (int f = 0; f < 6; ++f) {
                m_descriptorHeaps->Free(m_heapTag, PartitionType::Dsv, shadow.dsvSlots[f], 0);
                shadow.dsvSlots[f] = UINT32_MAX;
            }
            dsPool.Free(shadow.arrayHandle, completeFence);
            shadow.arrayHandle = {};
            return;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2DArray.MipLevels = 1;
        srvDesc.Texture2DArray.FirstArraySlice = 0;
        srvDesc.Texture2DArray.ArraySize = 6;
        m_device->CreateShaderResourceView(
            resource, &srvDesc, m_descriptorHeaps->GetCpuHandle(PartitionType::Shadow, shadow.srvBaseSlot, m_heapTag));
    }

    shadow.isValid = true;
    m_shadowDirty = true;

    // 更新对应光源的 ShadowMapIndex，指向 Shadow 分区 SRV 基址
    if (lightIndex < m_pointLights.size()) {
        m_pointLights[lightIndex].ShadowMapIndex = static_cast<float>(shadow.srvBaseSlot);
        m_lightDirty = true;
    }
}

void LightManager::ReleaseShadowMap(DirShadowResources &shadow, uint64_t completedFence) {
    if (!shadow.isValid)
        return;

    // 2026-12-02 阴影资源日志：影图**释放**。与"方向光阴影图创建"成对出现；
    // 长跑中若反复成对出现，说明影图在被反复重建（渐进劣化/帧率下降的重大嫌疑）。
    Logger::Logger::GetInstance()->Info("[LightManager] 方向光阴影图释放: res={}x{} dsvSlot={} srvSlot={} fence={}",
                                        shadow.resolution, shadow.resolution, shadow.dsvSlot, shadow.srvSlot,
                                        completedFence);

    auto &dsPool = DepthStencilPool::GetInstance();

    if (shadow.handle.IsValid()) {
        dsPool.Free(shadow.handle, completedFence);
    }
    if (shadow.dsvSlot != UINT32_MAX && m_descriptorHeaps) {
        m_descriptorHeaps->Free(m_heapTag, PartitionType::Dsv, shadow.dsvSlot, completedFence);
    }
    if (shadow.srvSlot != UINT32_MAX && m_descriptorHeaps) {
        m_descriptorHeaps->Free(m_heapTag, PartitionType::Shadow, shadow.srvSlot, completedFence);
    }

    shadow = {};
}

void LightManager::ReleaseShadowMap(SpotShadowResources &shadow, uint64_t completedFence) {
    if (!shadow.isValid)
        return;

    auto &dsPool = DepthStencilPool::GetInstance();

    if (shadow.handle.IsValid()) {
        dsPool.Free(shadow.handle, completedFence);
    }
    if (shadow.dsvSlot != UINT32_MAX && m_descriptorHeaps) {
        m_descriptorHeaps->Free(m_heapTag, PartitionType::Dsv, shadow.dsvSlot, completedFence);
    }
    if (shadow.srvSlot != UINT32_MAX && m_descriptorHeaps) {
        m_descriptorHeaps->Free(m_heapTag, PartitionType::Shadow, shadow.srvSlot, completedFence);
    }

    shadow = {};
}

void LightManager::ReleaseShadowMap(PointShadowResources &shadow, uint64_t completedFence) {
    if (!shadow.isValid)
        return;

    auto &dsPool = DepthStencilPool::GetInstance();

    for (int f = 0; f < 6; ++f) {
        if (shadow.dsvSlots[f] != UINT32_MAX && m_descriptorHeaps) {
            m_descriptorHeaps->Free(m_heapTag, PartitionType::Dsv, shadow.dsvSlots[f], completedFence);
        }
        shadow.dsvSlots[f] = UINT32_MAX;
    }
    if (shadow.srvBaseSlot != UINT32_MAX && m_descriptorHeaps) {
        m_descriptorHeaps->Free(m_heapTag, PartitionType::Shadow, shadow.srvBaseSlot, completedFence);
    }
    if (shadow.arrayHandle.IsValid()) {
        dsPool.Free(shadow.arrayHandle, completedFence);
    }

    shadow = {};
}

// 方向光阴影 LightViewProj（阴影视锥来源，S7_ShadowCulling.md 2026-08-13）
const DirectX::XMFLOAT4X4 &LightManager::GetDirShadowLightViewProj() const {
    for (const auto &p : m_shadowParams) {
        if (p.Type == 0) // Directional
            return p.LightViewProj;
    }
    static const DirectX::XMFLOAT4X4 s_invalid = {};
    return s_invalid;
}

// 聚光灯阴影 LightViewProj（同样供阴影视锥收集）
const DirectX::XMFLOAT4X4 &LightManager::GetSpotShadowLightViewProj(uint32_t index) const {
    uint32_t spotIdx = 0;
    for (const auto &p : m_shadowParams) {
        if (p.Type == 2) { // Spot
            if (spotIdx == index)
                return p.LightViewProj;
            ++spotIdx;
        }
    }
    static const DirectX::XMFLOAT4X4 s_invalid = {};
    return s_invalid;
}

bool LightManager::HasShadow(LightType type) const {
    switch (type) {
    case LightType::Directional:
        if (!m_dirShadow.isValid)
            return false;
        for (auto &l : m_dirLights)
            if (l.CastShadow > 0.5f)
                return true;
        return false;
    case LightType::Point:
        if (m_pointShadowResources.empty())
            return false;
        for (size_t i = 0; i < m_pointLights.size(); ++i)
            if (m_pointLights[i].CastShadow > 0.5f && i < m_pointShadowResources.size() &&
                m_pointShadowResources[i].isValid)
                return true;
        return false;
    case LightType::Spot:
        if (m_spotShadowResources.empty())
            return false;
        for (size_t i = 0; i < m_spotLights.size(); ++i)
            if (m_spotLights[i].CastShadow > 0.5f && i < m_spotShadowResources.size() &&
                m_spotShadowResources[i].isValid)
                return true;
        return false;
    default:
        return false;
    }
}

// ============================================================================
// 调试辅助
// ============================================================================

void LightManager::CreateTestLights() {
    Clear();

    // 设置环境光（微弱，便于观察阴影）
    m_lightConstants.AmbientLight = DirectX::XMFLOAT4{0.05f, 0.05f, 0.1f, 1.0f};

    // 方向光 0
    {
        Light dirLight = {};
        dirLight.Strength = DirectX::XMFLOAT4(4.5f, 4.0f, 3.5f, 0.0f);
        dirLight.Direction = DirectX::XMFLOAT4(0.4f, -0.85f, 0.35f, 0.0f);
        dirLight.ShadowMapIndex = 0;
        dirLight.CastShadow = 1.0f;
        SetDirectionalLight(dirLight, 0);
    }

    // 暖色点光源（投射阴影，位于地面中心正上方）
    {
        Light pointLight0 = {};
        pointLight0.Strength = DirectX::XMFLOAT4(25.0f, 18.0f, 8.0f, 0.0f);
        pointLight0.Position = DirectX::XMFLOAT4(0.0f, 35.0f, 0.0f, 0.0f);
        pointLight0.FalloffStart = 5.0f;
        pointLight0.FalloffEnd = 30.0f;
        pointLight0.Range = 20.0f;
        pointLight0.CastShadow = 1.0f;
        pointLight0.ShadowBias = 0.005f;
        AddPointLight(pointLight0);
    }

    // 聚光灯（从右上前方斜照，投射阴影）
    Light spotLight = {};
    spotLight.Strength = DirectX::XMFLOAT4(200.0f, 180.0f, 120.0f, 0.0f);
    spotLight.Position = DirectX::XMFLOAT4(15.0f, 45.0f, -15.0f, 0.0f);
    spotLight.Direction = DirectX::XMFLOAT4(-0.3f, -1.0f, 0.3f, 0.0f);
    spotLight.FalloffStart = 1.0f;
    spotLight.FalloffEnd = 30.0f;
    spotLight.Range = 30.0f;
    spotLight.SpotPower = 8.0f; // 锥体衰减指数
    spotLight.CastShadow = 1.0f;
    spotLight.ShadowBias = 0.005f;
    AddSpotLight(spotLight);

    // // 冷色点光源（左前方）— 注释，只保留主点光源
    // Light pointLight1 = {};
    // pointLight1.Strength = DirectX::XMFLOAT4(0.3f, 0.6f, 1.0f, 0.0f);
    // pointLight1.Position = DirectX::XMFLOAT4(-3.0f, 2.0f, 4.0f, 0.0f);
    // pointLight1.FalloffStart = 1.0f;
    // pointLight1.FalloffEnd = 20.0f;
    // pointLight1.Range = 20.0f;
    // AddPointLight(pointLight1);
    //
    // // 背光补光
    // Light backLight = {};
    // backLight.Strength = DirectX::XMFLOAT4(0.5f, 0.5f, 0.8f, 0.0f);
    // backLight.Position = DirectX::XMFLOAT4(0.0f, 3.0f, -5.0f, 0.0f);
    // backLight.FalloffStart = 1.0f;
    // backLight.FalloffEnd = 15.0f;
    // backLight.Range = 15.0f;
    // AddPointLight(backLight);
    //
    // // 跟随相机的光源
    // Light followLight = {};
    // followLight.Strength = DirectX::XMFLOAT4(0.8f, 0.8f, 1.0f, 0.0f);
    // followLight.Position = DirectX::XMFLOAT4(0.0f, 3.0f, 0.0f, 0.0f);
    // followLight.Direction = DirectX::XMFLOAT4(0.0f, 0.0f, 0.0f, 0.0f);
    // followLight.FalloffStart = 0.5f;
    // followLight.FalloffEnd = 10.0f;
    // followLight.Range = 10.0f;
    // AddPointLight(followLight);
}

} // namespace DX12Engine::World