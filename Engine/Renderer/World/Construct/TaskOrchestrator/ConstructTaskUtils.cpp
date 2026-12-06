#include "ConstructTaskUtils.h"

// ============================================================================
// ConstructTaskUtils 的实现（各 xxxTaskOrchestrator 共用的无状态工具）
//
// 所有函数都用 `logPrefix`（编排器名，不含方括号）打日志，调用方传什么就显示什么，
//   因此日志里仍能一眼看出"是哪个编排器在做事"。
//
// 2026-12-05 角色线拆分：三个映射/注册函数改为**以"按原料"版本为主体**（吃键表 + 实体表），
//   原有 `SceneDescription` 版本退化为一行转发 —— 逻辑仍只有一份。
//   这样角色的 `CharacterDescription` 不必先转成 `SceneDescription` 才能用工具（用户定案：
//   不允许内部转换），而场景 / 资产预览的既有调用点一个字都不用改。
// ============================================================================

#include "Background/BackgroundExecutor.h" // Async::LoadTask / GpuWorkItem（材质常量缓冲上传）
#include "Boot/GameContext.h"
#include "Common/d3dUtil.h"          // CD3DX12_RESOURCE_BARRIER
#include "Renderer/World/Construct/ConstructData.h"           // SceneConstructData / CharacterConstructData（产物入库重载）
#include "Core/RuntimeIdGenerator.h" // 进程级票号（构建身份）
#include "Core/SharedDataStore/SharedDataStore.h"
#include "Event/EventRegistry.h" // EventType::GeneratorTaskCompleteEvent
#include "Event/MessageDispatcher.h"
#include "Logger/Logger.h"
#include "Math/HashTypes.h"                                    // TYPE_HASH（材质身份）
#include "Renderer/FrameResources/FrameResourceTypes.h" // Renderer::MaterialConstants
#include "Resource/Material/MaterialManager.h"
#include "Resource/Material/MaterialResource.h" // Resource::MaterialData
#include "Renderer/RHI/D3D12DeviceContext.h"    // DeviceContext::GetDevice / GetCommandManager
#include "Resource/GpuResourceManager.h"
#include "Resource/Texture/TextureManager.h"
#include <algorithm>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

using namespace DX12Engine::World; // 产物结构（ConstructData.h）与身份编码在 World 命名空间

namespace DX12Engine::Construct {

bool IsSrgbTexFormat(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return true;
    default:
        return false;
    }
}

bool IsProceduralUri(const std::string &geometry) { return !geometry.empty() && geometry.find("procedural://") == 0; }

// ========================================================================
// Step 1 — 纹理依赖 → SRV 索引表（+ 格式表）
// ========================================================================

TextureSrvTable BuildTextureSrvTable(const std::unordered_map<std::string, std::string> &textures,
                                     Boot::GameContext *context, const char *logPrefix) {
    TextureSrvTable table;
    auto *log = context ? context->Logging : nullptr;
    if (!log)
        return table;

    auto &cache = Resource::AssetManager::GetInstance().GetCache();
    auto *texMgr = context->TextureMgr;
    if (!texMgr && !textures.empty())
        log->Error("[{}] TextureMgr 为空：{} 张纹理拿不到 SRV（材质会无贴图）", logPrefix, textures.size());

    for (const auto &[key, path] : textures) {
        auto it = cache.find(path);
        if (it == cache.end() || !it->second.success) {
            log->Warn("[{}] 纹理 '{}' 未加载: {}", logPrefix, key, path);
            continue;
        }
        if (!texMgr)
            continue;
        const uint32_t srvIdx = texMgr->GetSRVIndex(it->second.textureHandle);
        D3D12_RESOURCE_DESC texDesc{};
        if (texMgr->GetTextureDesc(it->second.textureHandle, texDesc))
            table.format[key] = texDesc.Format; // 供色彩空间诊断
        if (srvIdx != UINT32_MAX)
            table.srvIndex[key] = srvIdx;
        else
            log->Warn("[{}] 纹理 '{}' 无有效 SRV 索引: {}", logPrefix, key, path);
    }
    return table;
}

// 场景 / 资产预览线：转发到"按原料"版本（逻辑只有一份）
TextureSrvTable BuildTextureSrvTable(const Resource::SceneDescription &desc, Boot::GameContext *context,
                                     const char *logPrefix) {
    return BuildTextureSrvTable(desc.dependencies.textures, context, logPrefix);
}

// ========================================================================
// Step 2 — 网格依赖 → GeometryHandle
// ========================================================================

std::unordered_map<std::string, Resource::GeometryHandle>
BuildGeometryMap(const std::unordered_map<std::string, std::string> &meshes,
                 const std::vector<Resource::EntityDesc> &entities, Boot::GameContext *context, const char *logPrefix,
                 bool collectProceduralUris) {
    std::unordered_map<std::string, Resource::GeometryHandle> geoMap;
    auto *log = context ? context->Logging : nullptr;
    if (!log)
        return geoMap;

    auto &cache = Resource::AssetManager::GetInstance().GetCache();
    for (const auto &[key, path] : meshes) {
        auto it = cache.find(path);
        if (it != cache.end() && it->second.success) {
            geoMap[key] = it->second.geometryHandle;
        } else {
            log->Warn("[{}] 网格 '{}' 未加载: {}", logPrefix, key, path);
        }
    }

    // 程序化几何体（内联于实体 `mesh.geometry`，不存于依赖表）
    if (collectProceduralUris) {
        for (const auto &entity : entities) {
            if (!entity.mesh || !IsProceduralUri(entity.mesh->geometry))
                continue;
            auto it = cache.find(entity.mesh->geometry);
            if (it != cache.end() && it->second.success) {
                geoMap[entity.mesh->geometry] = it->second.geometryHandle;
                log->Info("[{}] 程序化几何体已就绪: {} -> handle(idx={})", logPrefix, entity.mesh->geometry,
                          it->second.geometryHandle.index);
            } else {
                log->Warn("[{}] 程序化几何体 '{}' 未加载（实体将无几何体）", logPrefix, entity.mesh->geometry);
            }
        }
    }

    // P0 自检（不能只看"能跑"）—— 依赖声明了网格却一个句柄都没拿到，是"空几何"的典型征兆
    if (!meshes.empty() && geoMap.empty())
        log->Error("[{}] 依赖声明了 {} 个网格，但 geoMap 为空（实体将无几何体）", logPrefix, meshes.size());

    // P0 自检：**每个实体**引用的几何键都必须有有效句柄（最直接的"看不到东西"原因）
    for (const auto &entity : entities) {
        if (!entity.mesh || entity.mesh->geometry.empty())
            continue;
        auto geoIt = geoMap.find(entity.mesh->geometry);
        if (geoIt == geoMap.end() || !geoIt->second.IsValid())
            log->Error("[{}] 实体 '{}' 的几何 '{}' 无有效 GeometryHandle（构建产物会画不出来）", logPrefix, entity.name,
                       entity.mesh->geometry);
    }
    return geoMap;
}

// 场景 / 资产预览线：转发到"按原料"版本（逻辑只有一份）
std::unordered_map<std::string, Resource::GeometryHandle> BuildGeometryMap(const Resource::SceneDescription &desc,
                                                                           Boot::GameContext *context,
                                                                           const char *logPrefix,
                                                                           bool collectProceduralUris) {
    return BuildGeometryMap(desc.dependencies.meshes, desc.entities, context, logPrefix, collectProceduralUris);
}

// ========================================================================
// Step 3 — 内联材质 → MaterialManager::RegisterMaterial
// ========================================================================

std::unordered_map<std::string, Resource::MaterialHandle>
RegisterInlineMaterials(const std::unordered_map<std::string, Resource::MaterialDesc> &materials,
                        Boot::GameContext *context, const TextureSrvTable &texTable, const char *logPrefix) {
    std::unordered_map<std::string, Resource::MaterialHandle> matMap;
    auto *log = context ? context->Logging : nullptr;
    if (!log)
        return matMap;

    if (!context->MaterialMgr && !materials.empty())
        log->Error("[{}] MaterialMgr 为空：{} 个材质无法注册", logPrefix, materials.size());

    for (const auto &[key, matDesc] : materials) {
        if (!context->MaterialMgr)
            break;

        Resource::MaterialData data;
        data.name = key;
        data.materialId = TYPE_HASH(key);

        // 参数（内联材质定义已在合成侧搬成 MaterialDesc）
        memcpy(&data.baseColor, matDesc.params.baseColor, sizeof(float) * 4);
        data.metallic = matDesc.params.metallic;
        data.roughness = matDesc.params.roughness;
        data.ambient = matDesc.params.ao;
        memcpy(&data.emissive, matDesc.params.emissive, sizeof(float) * 4);
        data.alphaCutoff = matDesc.params.alphaCutoff;

        // 纹理键 → SRV 索引
        data.baseColorTextureId = texTable.Lookup(matDesc.textures.baseColor);
        data.normalTextureId = texTable.Lookup(matDesc.textures.normal);
        data.metallicRoughnessTextureId = texTable.Lookup(matDesc.textures.metallicRoughness);
        data.occlusionTextureId = texTable.Lookup(matDesc.textures.ao);
        data.emissiveTextureId = texTable.Lookup(matDesc.textures.emissive);

        // 色彩空间诊断：颜色槽必须引用 sRGB 格式纹理（normal/MR/AO 保持线性，不检查）。
        //   只报警一次/张，避免多材质复用时刷屏。
        auto checkColorSpace = [&](const char *slot, const std::string &texKey) {
            if (texKey.empty())
                return;
            auto fmtIt = texTable.format.find(texKey);
            if (fmtIt == texTable.format.end() || IsSrgbTexFormat(fmtIt->second))
                return;
            static std::vector<std::string> s_warned;
            if (std::find(s_warned.begin(), s_warned.end(), texKey) != s_warned.end())
                return;
            s_warned.push_back(texKey);
            log->Warn("[{}][ColorSpace] 材质 '{}' 的 '{}' 槽引用了线性格式纹理 '{}'（DXGI {}）："
                      "颜色纹理应为 _SRGB 格式，否则采样偏亮、暗部被抬平",
                      logPrefix, key, slot, texKey, static_cast<int>(fmtIt->second));
        };
        checkColorSpace("baseColor", matDesc.textures.baseColor);
        checkColorSpace("emissive", matDesc.textures.emissive);

        const Resource::MaterialHandle matHandle = context->MaterialMgr->RegisterMaterial(data);
        if (matHandle.IsValid()) {
            matMap[key] = matHandle;
            log->Info("[{}][Diag] 材质 '{}' 已注册: handleIndex={} materialId=0x{:08x}", logPrefix, key,
                      matHandle.index, static_cast<uint32_t>(data.materialId));
        } else {
            log->Warn("[{}] 材质 '{}' RegisterMaterial 失败", logPrefix, key);
        }
    }

    if (!materials.empty() && matMap.empty())
        log->Error("[{}] 声明了 {} 个材质但一个都没注册成功（实体材质槽将为空）", logPrefix, materials.size());
    return matMap;
}

// 场景 / 资产预览线：转发到"按原料"版本（逻辑只有一份）
std::unordered_map<std::string, Resource::MaterialHandle>
RegisterInlineMaterials(const Resource::SceneDescription &desc, Boot::GameContext *context,
                        const TextureSrvTable &texTable, const char *logPrefix) {
    return RegisterInlineMaterials(desc.materials, context, texTable, logPrefix);
}

// ========================================================================
// 材质常量缓冲上传 + Buffer SRV 绑定
// ========================================================================

void UploadMaterialBuffer(Boot::GameContext *context, Resource::HeapTag heapTag, const Resource::AssetBatchPtr &batch,
                          const char *logPrefix, const std::string &buildTag, const std::function<void(bool)> &onDone) {
    auto *log = context ? context->Logging : nullptr;
    auto *fallbackLog = Logger::Logger::GetInstance();

    if (!context || !context->MaterialMgr || !context->DeviceContext || !context->BackgroundExecutor ||
        !context->DescriptorHeaps) {
        if (log)
            log->Warn("[{}] 材质上传被跳过（{}）：context={} matMgr={} deviceCtx={} executor={} heaps={}", logPrefix,
                      buildTag, context != nullptr, context && context->MaterialMgr != nullptr,
                      context && context->DeviceContext != nullptr, context && context->BackgroundExecutor != nullptr,
                      context && context->DescriptorHeaps != nullptr);
        if (onDone)
            onDone(false);
        return;
    }

    auto materialList = context->MaterialMgr->GetGPUMaterialList();
    std::vector<Renderer::MaterialConstants> gpuData;
    gpuData.reserve(materialList.size());
    for (auto &[idx, constants] : materialList)
        gpuData.push_back(constants);

    // 无有效材质时 GetGPUMaterialList 会返回 1 条全 0 占位 → 不建占位缓冲（RenderDoc 里会造成假象）
    if (context->MaterialMgr->GetValidCount() == 0) {
        fallbackLog->Warn("[{}] 材质上传跳过（{}）：MaterialManager 无有效材质（0 条），不创建占位缓冲", logPrefix,
                          buildTag);
        if (onDone)
            onDone(true);
        return;
    }

    // 上传前把"注册表里有多少材质、首元素长什么样"打出来（区分"条数对但数据全 0"与"条数就不对"）
    if (!gpuData.empty()) {
        const auto &c0 = gpuData.front();
        fallbackLog->Info("[{}] 材质上传准备（{}）：GPU 列表 {} 条，最大索引 {}，"
                          "首元素 baseColor=({:.3f},{:.3f},{:.3f},{:.3f}) metallic={:.3f} roughness={:.3f}",
                          logPrefix, buildTag, gpuData.size(), materialList.empty() ? 0 : materialList.back().first,
                          c0.BaseColor.x, c0.BaseColor.y, c0.BaseColor.z, c0.BaseColor.w, c0.Metallic, c0.Roughness);
    } else {
        fallbackLog->Warn("[{}] 材质上传跳过（{}）：MaterialManager 的 GPU 列表为空 —— 材质未注册成功，"
                          "请对照 [{}][Diag] 材质注册日志",
                          logPrefix, buildTag, logPrefix);
        if (onDone)
            onDone(true);
        return;
    }

    if (batch)
        batch->OnSubTaskBegin();
    else if (log)
        log->Warn("[{}] batch 为空（{}），跳过材质上传 barrier", logPrefix, buildTag);

    auto *cmdMgr = &context->DeviceContext->GetCommandManager();
    ID3D12Device *device = context->DeviceContext->GetDevice();

    struct SharedUpload {
        Resource::GpuResourceHandle defaultBufHandle;
        uint32_t elementCount = 0;
    };
    auto shared = std::make_shared<SharedUpload>();

    Async::LoadTask task;
    task.name = std::string("MatBufUp:") + logPrefix + ":" + buildTag;
    task.cpuWork = []() {};
    task.gpuWork = [gpuData = std::move(gpuData), device, cmdMgr, shared,
                    prefix = std::string(logPrefix)]() -> Async::GpuWorkItemPtr {
        auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
        const size_t bufSize = gpuData.size() * sizeof(Renderer::MaterialConstants);

        // DEFAULT 堆，初始 COMMON（COPY 目标必须以 COMMON 创建，SRV 由 DIRECT 队列 barrier 转出）
        auto bufH = gpuMgr.CreateBuffer(device, bufSize, L"Construct_MatBuf", D3D12_HEAP_TYPE_DEFAULT,
                                        D3D12_RESOURCE_STATE_COMMON);
        if (!bufH.IsValid())
            return nullptr;
        shared->defaultBufHandle = bufH;
        shared->elementCount = static_cast<uint32_t>(gpuData.size());

        auto upH = gpuMgr.CreateBuffer(device, bufSize, L"Construct_MatBuf_Up", D3D12_HEAP_TYPE_UPLOAD,
                                       D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!upH.IsValid()) {
            gpuMgr.Release(bufH, 0);
            return nullptr;
        }

        auto *upRes = gpuMgr.GetResource(upH);
        void *mapped = nullptr;
        const HRESULT mapHr = upRes->Map(0, nullptr, &mapped);
        if (FAILED(mapHr) || !mapped) { // Map 失败绝不 Unmap / memcpy（#310）
            Logger::Logger::GetInstance()->Warn("[{}] 上传缓冲 Map 失败: hr=0x{:08X}", prefix,
                                                static_cast<unsigned>(mapHr));
            gpuMgr.Release(upH, 0);
            gpuMgr.Release(bufH, 0);
            return nullptr;
        }
        memcpy(mapped, gpuData.data(), bufSize);
        upRes->Unmap(0, nullptr);

        const uint64_t copyCompleted = cmdMgr->GetCompletedFenceValue(D3D12_COMMAND_LIST_TYPE_COPY);
        auto cpAllocH = cmdMgr->AcquireAllocator<D3D12_COMMAND_LIST_TYPE_COPY>(copyCompleted);
        auto *cpAlloc = cmdMgr->GetAllocator<D3D12_COMMAND_LIST_TYPE_COPY>(cpAllocH);
        auto cpCmdH = cmdMgr->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_COPY>(cpAlloc);
        auto cpCmd = cmdMgr->GetCommandList<D3D12_COMMAND_LIST_TYPE_COPY>(cpCmdH);
        cpCmd.Get()->CopyResource(gpuMgr.GetResource(bufH), upRes);
        cpCmd.Close();

        const uint64_t directCompleted = cmdMgr->GetCompletedFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
        auto drAllocH = cmdMgr->AcquireAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(directCompleted);
        auto *drAlloc = cmdMgr->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(drAllocH);
        auto drCmdH = cmdMgr->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(drAlloc);
        auto drCmd = cmdMgr->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(drCmdH);
        auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(gpuMgr.GetResource(bufH), D3D12_RESOURCE_STATE_COMMON,
                                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        drCmd.Get()->ResourceBarrier(1, &barrier);
        drCmd.Close();

        // 上传缓冲不在此释放：交给 GpuWorkItem，由 CheckPendingCompletions 在 GPU 完成后释放
        auto item = std::make_shared<Async::GpuWorkItem>();
        item->uploadBufferHandles.push_back(upH);
        item->copyCmdListHandle = cpCmdH;
        item->copyAllocatorHandle = cpAllocH;
        item->directCmdListHandle = drCmdH;
        item->directAllocatorHandle = drAllocH;
        item->ready.store(true, std::memory_order_release);
        return item;
    };

    task.onComplete = [context, heapTag, shared, prefix = std::string(logPrefix), buildTag, batch,
                       onDone](bool success) {
        if (!success || !shared->defaultBufHandle.IsValid()) {
            Logger::Logger::GetInstance()->Error("[{}] 材质上传失败（{}）：success={} bufValid={} elements={}", prefix,
                                                 buildTag, success, shared->defaultBufHandle.IsValid(),
                                                 shared->elementCount);
            if (batch)
                batch->OnSubTaskEnd();
            if (onDone)
                onDone(false);
            return;
        }

        auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
        ID3D12Device *device = context && context->DeviceContext ? context->DeviceContext->GetDevice() : nullptr;
        if (!device) {
            if (batch)
                batch->OnSubTaskEnd();
            if (onDone)
                onDone(false);
            return;
        }

        // 规则 #17：多堆编辑器模式下 CPU/GPU handle 必须取**同一个**堆（heapTag 显式传入）
        const uint32_t srvIdx = context->DescriptorHeaps->Allocate(heapTag, Resource::PartitionType::Buffer);
        if (srvIdx != UINT32_MAX) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
            srvDesc.Format = DXGI_FORMAT_UNKNOWN;
            srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srvDesc.Buffer.FirstElement = 0;
            srvDesc.Buffer.NumElements = shared->elementCount;
            srvDesc.Buffer.StructureByteStride = sizeof(Renderer::MaterialConstants);
            srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;

            ID3D12Resource *bufRes = gpuMgr.GetResource(shared->defaultBufHandle);
            if (bufRes) {
                D3D12_CPU_DESCRIPTOR_HANDLE cpuH =
                    context->DescriptorHeaps->GetPartitionCpuHandle(Resource::PartitionType::Buffer, srvIdx, heapTag);
                device->CreateShaderResourceView(bufRes, &srvDesc, cpuH);
                D3D12_GPU_DESCRIPTOR_HANDLE gpuH =
                    context->DescriptorHeaps->GetPartitionGpuHandle(Resource::PartitionType::Buffer, srvIdx, heapTag);
                context->MaterialMgr->SetMaterialBufferSRV(gpuH);
                Logger::Logger::GetInstance()->Info(
                    "[{}] 材质上传成功（{}）：elements={} bytes={} srvIdx={} srvPtr=0x{:x}", prefix, buildTag,
                    shared->elementCount, shared->elementCount * sizeof(Renderer::MaterialConstants), srvIdx,
                    static_cast<unsigned long long>(gpuH.ptr));
            } else {
                Logger::Logger::GetInstance()->Error("[{}] 材质 buffer 资源为空（{}）：elements={}", prefix, buildTag,
                                                     shared->elementCount);
            }
        } else {
            Logger::Logger::GetInstance()->Warn("[{}] Buffer SRV 分配失败（{}）", prefix, buildTag);
        }

        if (batch)
            batch->OnSubTaskEnd();
        if (onDone)
            onDone(true);
    };

    context->BackgroundExecutor->SubmitLoadTask(std::move(task));
}

// ========================================================================
// 产物入库 + 完成通知
// ========================================================================

// 产物入库：身份（票号 / genType / name）统一在 ConstructIdentity id 上
uint32_t StoreConstructProduct(const std::shared_ptr<SceneConstructData> &data, const char *logPrefix) {
    if (!data)
        return 0;

    // 票号由**进程级**发号器分配 —— 各编排器共享同一发号空间，绝不撞号
    data->id.taskId = Core::RuntimeIdGenerator::Next();
    const std::string storeKey = MakeConstructKey(data->id.genType, data->id.taskId);
    Core::SharedDataStore::GetInstance().StoreTypedData(storeKey, data);

    Logger::Logger::GetInstance()->Info(
        "[{}] 场景产物入 SharedDataStore: key='{}' name='{}' genType={} entities={} geoMap={} matMap={}", logPrefix,
        storeKey, data->id.name, data->id.genType, data->entities.size(), data->geoMap.size(), data->matMap.size());
    return data->id.taskId;
}

uint32_t StoreConstructProduct(const std::shared_ptr<CharacterConstructData> &data, const char *logPrefix) {
    if (!data)
        return 0;

    data->id.taskId = Core::RuntimeIdGenerator::Next();
    const std::string storeKey = MakeConstructKey(data->id.genType, data->id.taskId);
    Core::SharedDataStore::GetInstance().StoreTypedData(storeKey, data);

    Logger::Logger::GetInstance()->Info(
        "[{}] 角色产物入 SharedDataStore: key='{}' name='{}' genType={} parts={} skinned={}", logPrefix, storeKey,
        data->id.name, data->id.genType, data->parts.size(), data->skeleton.IsValid() ? "yes" : "no");
    return data->id.taskId;
}

void DispatchConstructComplete(uint32_t genType, uint32_t taskId) {
    const uint64_t payload = MakeConstructPayload(genType, taskId);
    Event::MessageDispatcher::GetInstance()->PostEvent(
        static_cast<uint32_t>(Event::EventType::GeneratorTaskCompleteEvent), 0, payload,
        Event::EventPriority::P2_Normal);
}

} // namespace DX12Engine::Construct
