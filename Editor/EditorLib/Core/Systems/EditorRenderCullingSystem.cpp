#include "Editor.h"
#include "EditorViewport.h"
#include "Event/MessageDispatcher.h"
#include "Framework/SystemRegistry.h"
#include "Logger/Logger.h"
#include "Renderer/CullingLayer/CullingLayer.h"
#include "Renderer/Effects/Hzb/HzbManager.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Scene/LightManager/LightManager.h"
#include "Scheduler/FrameDriver.h"
#include <DirectXMath.h>
#include <cmath>
#include <string>

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;
using namespace DX12Engine::Scheduler;
using namespace DX12Engine::ECS;
using namespace DX12Engine::CullingLayer;

void Editor::RegisterEditorCullingSystem() {
    SystemRegistry::Register(
        {.name = "EditorInstanceCullingSystem",
         .func =
             [this](const MessageContext &) {
                 // 本文件同时有 using namespace DX12Engine 与 DX12Engine::CullingLayer，
                 // 短格式 `CullingLayer::GetInstance()` 会二义（命名空间 vs 类）——从根写全。
                 auto &culling = DX12Engine::CullingLayer::CullingLayer::GetInstance();

                 // ── 守卫：全部必须在 Acquire 之前（规则 26：Acquire 后 early-return 会
                 //    导致 CommandListPool / CommandAllocatorPool 每帧泄漏一个条目）──

                 // 1) 基础上下文（m_viewport 是 unique_ptr，GetWidth 前必须判空）
                 if (!m_context->DeviceContext || !m_context->FrameResourceManager || !m_viewport)
                     return;

                 // 2) 剔除层初始化完成——否则 Upload/Dispatch 内部静默返回，
                 //    ctx 保持默认空句柄 → 根表绑定 ptr=0 → D3D12 #646 INVALID_DESCRIPTOR_HANDLE
                 if (!culling.IsInitialized() || !culling.SpatialIndex().IsInitialized())
                     return;

                 // 3) 本帧确实有内容可剔除（空场景 / 上游 EditorFrameAccumFlatten 尚未填充）
                 if (m_frameCullData.empty() || m_frameDrawCommands.empty() || m_segmentCount == 0)
                     return;

                 // 4) 帧资源已就绪（上游 FrameSync 回调尚未 Allocate 过时 GetBufferResource 返回 nullptr，
                 //    直接进 Upload 会在 cullSegRes->GetGPUVirtualAddress() 空指针崩溃）
                 if (!m_context->FrameResourceManager->GetBufferResource("CullData"))
                     return;

                 auto &cmdMgr = m_context->DeviceContext->GetCommandManager();
                 uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                 auto allocH = cmdMgr.AcquireAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                 auto *alloc = cmdMgr.GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                 auto cmdH = cmdMgr.AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                 auto cmd = cmdMgr.GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                 auto &hzbMgr = DX12Engine::Renderer::HzbManager::GetInstance();
                 D3D12_GPU_DESCRIPTOR_HANDLE hzbSRV = {};
                 ID3D12Resource *hzbRes = nullptr;
                 uint32_t hzbMipCount = 0;

                 if (hzbMgr.IsInitialized()) {
                     // 2026-11-02：阶段一 CS 声明 `Texture2DArray<float> gHzbArray` 并用
                     // Load(int4(x, y, slice, mip)) 取层，必须绑定【数组视图】SRV；
                     // 普通 Texture2D 视图（GetHzbSRV）供 SSR/水面采样，两者不能混用。
                     hzbSRV = hzbMgr.GetHzbArraySRV();
                     hzbRes = hzbMgr.GetHzbResource();
                     hzbMipCount = hzbMgr.GetMipCount();
                 }

                 //  m_viewport->GetWidth()

                 // 构建CullParams
                 CullParams params;
                 // uint32_t → float 是窄化转换，列表初始化里属硬错误，必须显式 cast
                 params.screenSize = {static_cast<float>(m_viewport->GetWidth()),
                                      static_cast<float>(m_viewport->GetHeight())};
                 params.instanceCount = static_cast<uint32_t>(m_frameCullData.size());
                 // 2026-11-02 Step 1（阴影回归）：gViewCount 的实际值由 CullingLayer::Upload 按
                 // 「已注册的视锥数」覆写（主视口 + 各贡献光源），此处仅作占位初值，不再作为真相源。
                 params.gViewCount = 1;
                 params.segmentCount = m_segmentCount;
                 params.batchCount = static_cast<uint32_t>(m_frameDrawCommands.size());

                 // 2026-11-01：Upload 签名是 (params, CullDataCount, segmentCount, drawCommandsCount)，
                 // 此前漏传 params（构造完即丢弃）→ 退化成 3 实参调用。
                 // 诊断回读门控：告知剔除层"已完成围栏"，只有上一帧的回读拷贝确认完成才会 Map
                 culling.SetCompletedFence(m_context->GetCompletedFence());

                 culling.Upload(params, static_cast<uint32_t>(m_frameCullData.size()), m_segmentCount,
                                static_cast<uint32_t>(m_frameDrawCommands.size()));

                 culling.DispatchCulling(cmd, hzbSRV, hzbRes);

                 // ── 阴影剔除（S7_ShadowCulling.md，2026-08-13）：贡献光源循环 dispatch ──
                 // 收集各贡献光源视锥（LightViewProj → 6 平面）→ 上传 shadowFrustumsUp（每帧 Map，
                 // 固定地址）→ 每光源 DispatchCulling(cullTask=1, lightIndex=i) 阴影任务（无
                 // HZB）。 2026-08-18 阴影渲染暂时不做（用户指示）：整块注释停用——CS
                 // 阴影分支（gCullTask==1） 仍会 CountVisible 写
                 // shadowAppend/gDrawCommands，无阴影渲染消费且与主视口共槽 冲突；恢复时按
                 // BindlessMerge_Snapshot §十三 无桶流程重新接线。 2026-08-19
                 // 死资源清理注：本注释块引用的 kMaxShadowLights/GetShadowAppend/
                 // GetLightAppend/shadowAppend/lightAppend 等旧可见性列表接口已全部删除
                 // （CS 改走 gDrawCommands 共槽），恢复阴影时需按新接口重写本块。
                 /* {
                     auto &lightMgr = DX12Engine::Renderer::LightManager::GetInstance();
                     // 方向光投射阴影标志（2026-08-14 提升到外层：光源视角日志块也需访问——
                     // 原在方向光子块内声明，作用域不覆盖下方 [ShadowFrustum][Diag] 日志）
                     bool hasDirShadow = false;
                     // 快速守卫（2026-08-13 帧率优化）：无投射阴影光源（方向光+聚光都无）时
                     // 整体跳过——省去每帧 GetLightCount×2 + GetLight 循环 + frustums 栈初始化 +
                     // Frustum::BuildFromMatrix（每光源）+ shadowFrustumsUp Map/memcpy（768B）
                     const uint32_t dirCount =
             lightMgr.GetLightCount(DX12Engine::Renderer::LightType::Directional); const uint32_t
             spotCount = lightMgr.GetLightCount(DX12Engine::Renderer::LightType::Spot); if
             (dirCount == 0 && spotCount == 0) goto shadowCullingSkip;
                     // [Diag] 阴影块 CPU 耗时计时起点（2026-08-13 帧率诊断：收集+上传+每光源
             dispatch
                     // 总耗时；与 CullingRenderer 的 [DispatchRec] 主视口/阴影 dispatch
             录制耗时对照） LARGE_INTEGER s_shadowT0{}; QueryPerformanceCounter(&s_shadowT0);
                     struct ShadowFrustumUpload {
                         DirectX::XMFLOAT4 planes[6]; // 96B，HLSL float4 planes[6] 一致
                     };
                     ShadowFrustumUpload
             frustums[DX12Engine::CullingLayer::CullingResourceManager::kMaxShadowLights] = {}; uint32_t
             frustumCount = 0;

                     // 1. 方向光视锥（lightIndex=0）——触发条件不依赖阴影贴图 isValid（2026-08-13：
                     // 原 HasShadow(Directional) 首条件 !m_dirShadow.isValid return false——Editor
             未创建
                     // 阴影贴图时恒 false → 阴影 dispatch 永不发出（用户实测只发主视口
             dispatch）。
                     // 改为：场景存在投射阴影的方向光（CastShadow>0.5）即发出——阴影剔除只消费
                     // LightViewProj 视锥 + 填充 shadowAppend，阴影图生成是后续 GPU
             驱动实例化改造）
                     {
                         for (uint32_t di = 0; di < dirCount; ++di) {
                             if (const auto *l =
             lightMgr.GetLight(DX12Engine::Renderer::LightType::Directional, di)) { if
             (l->CastShadow > 0.5f) { hasDirShadow = true; break;
                                 }
                             }
                         }
                         if (hasDirShadow) {
                             const auto &dirVp = lightMgr.GetDirShadowLightViewProj();
                             DX12Engine::Renderer::Frustum f;
                             DX12Engine::Renderer::FrustumUtils::BuildFromMatrix(
                                 f, DirectX::XMLoadFloat4x4(&dirVp));
                             for (int pi = 0; pi < 6; ++pi)
                                 DirectX::XMStoreFloat4(&frustums[0].planes[pi],
                                                         DirectX::XMLoadFloat4(&f.planes[pi]));
                             frustumCount = 1;
                         }
                         // 2026-08-13 阴影 dispatch 触发日志（节流 120 帧）：确认阴影剔除 dispatch
             是否发出
                         // （静止频闪排查——无 dispatch 则 [ShadowArgsHash] 无输出，需查触发条件）
                         static uint32_t s_shadowDispatchDiagFrame = 0;
                         if ((++s_shadowDispatchDiagFrame % 120) == 1) {
                             m_context->Logging->Info(
                                 "[ShadowDispatch][Diag] hasDirShadow={} dirCount={} spotCount={}
             frustumCount={}", hasDirShadow ? 1 : 0, dirCount, spotCount, frustumCount);
                         }
                     }
                     // 2. 聚光视锥（lightIndex=1..，isValid 过滤）
                     for (uint32_t si = 0;
                          si < spotCount && frustumCount <
             DX12Engine::CullingLayer::CullingResourceManager::kMaxShadowLights;
                          ++si) {
                         const auto &sr = lightMgr.GetSpotShadowResource(si);
                         if (!sr.isValid)
                             continue;
                         const auto &vp = lightMgr.GetSpotShadowLightViewProj(si);
                         DX12Engine::Renderer::Frustum f;
                         DX12Engine::Renderer::FrustumUtils::BuildFromMatrix(f, DirectX::XMLoadFloat4x4(&vp));
                         for (int pi = 0; pi < 6; ++pi)
                             DirectX::XMStoreFloat4(&frustums[frustumCount].planes[pi],
                                                     DirectX::XMLoadFloat4(&f.planes[pi]));
                         ++frustumCount;
                     }
                     // 点光 6 面视锥（待补 GetPointShadowLightViewProj getter，标注
             S7_ShadowCulling.md）

                     // 3. 每光源 dispatch（t3 shadowFrustums 已移除 2026-08-14——光源视锥经
                     //    CullParams.gPlanes 传入，无需 shadowFrustumsUp 上传；gPlanes 匹配 task）
                     for (uint32_t li = 0; li < frustumCount; ++li) {
                         // gCullTask=1, gLightIndex=li；无 HZB——cullTask 分支走精简路径
                         // 2026-08-14：planes 传【光源视锥】（gPlanes 匹配 task——HLSL 注释
                         // "阴影 = 当前光源视锥"；阴影 CS 实际消费 gPlanes——t3 冗余槽位已移除，
                         // 用户定案）。不新增 taskPlanes 参数（剔除参数已包含所需部分，复用 planes
             槽位）。 DirectX::XMVECTOR lightPlanes[6]; for (int pi = 0; pi < 6; ++pi)
                             lightPlanes[pi] = DirectX::XMLoadFloat4(&frustums[li].planes[pi]);
                         culling.DispatchCulling(cmd, lightPlanes, {}, {}, nullptr, viewProj,
             viewW, viewH, hzbMipCount, 1u, li);
                     }
                     // [Diag] 阴影块 CPU 耗时统计（节流 120 帧输出：收集+上传+每光源 dispatch
             总耗时）
                     {
                         static double s_shadowBlockUs = 0.0;
                         static uint32_t s_shadowBlockCalls = 0, s_shadowBlockFrame = 0;
                         LARGE_INTEGER s_shadowT1{};
                         QueryPerformanceCounter(&s_shadowT1);
                         static double s_shadowBlockFreq = [] {
                             LARGE_INTEGER f;
                             QueryPerformanceFrequency(&f);
                             return static_cast<double>(f.QuadPart);
                         }();
                         s_shadowBlockUs +=
                             static_cast<double>(s_shadowT1.QuadPart - s_shadowT0.QuadPart) * 1e6 /
             s_shadowBlockFreq;
                         ++s_shadowBlockCalls;
                         if ((++s_shadowBlockFrame % 120) == 1) {
                             m_context->Logging->Info(
                                 "[ShadowBlock][Diag] collect+upload+dispatch: calls={}
             avg={:.1f}us total={:.1f}us", s_shadowBlockCalls, s_shadowBlockUs /
             s_shadowBlockCalls, s_shadowBlockUs); s_shadowBlockUs = 0.0; s_shadowBlockCalls = 0;
                         }
                     }
                 }
             shadowCullingSkip:; // 无投射阴影光源时的跳过标签（快速守卫 goto 目标，2026-08-13）*/

                 cmd.Close();

                 m_context->FrameDriver->SubmitRenderCommand(RenderPhase::Dispatch, cmdH);
                 uint64_t seq = m_context->GetNextSequence();
                 m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
             },
         .phase = TaskPhase::Render,
         .threadType = ThreadType::Render,
         .priority = TaskPriority::Normal,
         .renderPhase = RenderPhase::Dispatch,
         .alwaysRun = true});

    // ── EditorShadowRenderSystem：阴影图生成（RenderPhase::PrePass，2026-08-13 GPU 驱动间接绘制）──
    // 复用实体构建器桶数据（m_opaqueQueue 每桶 RenderItem）+ 阴影剔除结果（shadowIndirectArgs_光源
    // 桶段 InstanceCount，由 DispatchCulling 桶分段填充）→ 逐桶 ExecuteIndirect——不自动收集可见性
    // （S7_ShadowCulling.md 定案：阴影渲染复用实体桶数据，Game 端暂缓，编辑器端实施）。
    // 2026-08-18 阴影渲染暂时不做（用户指示）：整个 system 注释停用——ShadowRenderItemBuilder 已不存在
    // （无桶迁移），GetShadowIndirectArgs/GetBucketOffset/ExecuteIndirect/kMaxSubMeshRanges 等旧桶接口
    // 已全部移除；阴影图不生成（LightManager gHasShadow=0，shader 跳过阴影采样）。恢复时按
    // BindlessMerge_Snapshot §十三 无桶命令缓冲流程重新接线（阴影走 gDrawCommands 共槽）。
    // 2026-08-19 死资源清理注：本注释块下方引用的 GetShadowAppend(0) 已随可见性列表删除
    // （CullingRenderer 阴影 dispatch 分支已删），恢复时按新接口（gDrawCommands 共槽）重写。
    // SystemRegistry::Register(
    //     {.name = "EditorShadowRenderSystem",
    //      .func =
    //          [this](const MessageContext &) {
    //              if (!m_shadowRenderer || !m_context->DeviceContext)
    //                  return;
    //              auto &lightMgr = DX12Engine::Renderer::LightManager::GetInstance();
    //              // 方向光投射阴影判定（不依赖阴影贴图 isValid——下方首次创建；CastShadow>0.5）
    //              bool hasDirShadow = false;
    //              const uint32_t dirCount = lightMgr.GetLightCount(DX12Engine::Renderer::LightType::Directional);
    //              for (uint32_t di = 0; di < dirCount; ++di) {
    //                  if (const auto *l = lightMgr.GetLight(DX12Engine::Renderer::LightType::Directional, di)) {
    //                      if (l->CastShadow > 0.5f) {
    //                          hasDirShadow = true;
    //                          break;
    //                      }
    //                  }
    //              }
    //              if (!hasDirShadow)
    //                  return;
    //
    //              // 首次创建方向光阴影贴图（2048，对齐 Game 端 Game.cpp:95 先例）
    //              if (!lightMgr.HasShadow(DX12Engine::Renderer::LightType::Directional)) {
    //                  lightMgr.CreateShadowMapForDirectionalLight(0, 2048, m_context->GetNextFence());
    //              }
    //              const auto &shadowRes = lightMgr.GetDirShadowResource();
    //              ID3D12Resource *depthTexture =
    //              Resource::DepthStencilPool::GetInstance().GetResource(shadowRes.handle); if (!depthTexture ||
    //              shadowRes.cbvAddress == 0)
    //                  return;
    //              // 阴影独立渲染项构建器判空（2026-08-15 方向三；规则 26：early-return 必须在 Acquire 前）
    //              if (!m_shadowBuilder)
    //                  return;
    //              // 规则 17（2026-08-13 修复）：编辑器多堆模式下 GetCpuHandle 必须显式传 HeapTag——
    //              // LightManager::Initialize 用 HeapTag::EditorViewport 创建 DSV（CreateShadowMapForDirectionalLight
    //              // 内 GetCpuHandle(Dsv, dsvSlot, m_heapTag)），此处缺参落到 Default 堆未初始化槽位 → #646
    //              D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = m_context->DescriptorHeaps->GetCpuHandle(
    //                  PartitionType::Dsv, shadowRes.dsvSlot, DX12Engine::Resource::HeapTag::EditorViewport);
    //
    //              // 规则 26：命令池 Acquire→Release 完整配对（阴影渲染独立命令列表）
    //              auto &cmdMgr = m_context->DeviceContext->GetCommandManager();
    //              uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
    //              auto allocH = cmdMgr.AcquireAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
    //              auto *alloc = cmdMgr.GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
    //              auto cmdH = cmdMgr.AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
    //              auto cmd = cmdMgr.GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);
    //
    //              // 规则 10 对称屏障（2026-08-13 修复 #538）：ShadowMap_Depth 创建初始 COMMON
    //              // （DepthStencilPool.cpp:116），ClearDepthStencilView 需 DEPTH_WRITE——缺屏障报
    //              // #538 INVALID_SUBRESOURCE_STATE。入口 COMMON→DEPTH_WRITE，出口 DEPTH_WRITE→COMMON
    //              D3D12_RESOURCE_BARRIER bShadowDepthIn = CD3DX12_RESOURCE_BARRIER::Transition(
    //                  depthTexture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    //              cmd.Get()->ResourceBarrier(1, &bShadowDepthIn);
    //
    //              m_shadowRenderer->BeginOffscreen(cmd, shadowRes.cbvAddress, dsvHandle, shadowRes.resolution,
    //                                               shadowRes.resolution);
    //
    //              // 阴影独立渲染项（2026-08-15 方向三）：消费 ShadowRenderItemBuilder 产出的
    //              // m_shadowBucketItems（按桶编号索引，仅投射桶）——不依赖主视口 m_opaqueQueue
    //              // 遍历顺序（桶编号由 FrameSync 统一分配，与 shadowIndirectArgs 桶段同源）
    //              auto &culling = CullingLayer::CullingLayer::GetInstance();
    //              auto &gpuMgr = Resource::GpuResourceManager::GetInstance();
    //              ID3D12Resource *shadowArgsRes = gpuMgr.GetResource(culling.GetShadowIndirectArgs(0));
    //              ID3D12Resource *shadowAppendRes = gpuMgr.GetResource(culling.GetShadowAppend(0));
    //              if (shadowArgsRes && shadowAppendRes) {
    //                  D3D12_GPU_VIRTUAL_ADDRESS shadowAppendAddr = shadowAppendRes->GetGPUVirtualAddress();
    //                  // m_shadowBuilder 判空在 func 开头（规则 26：Acquire 前 early-return）——此处已保证非空
    //                  const auto &shadowItems = m_shadowBuilder->GetShadowBucketItems();
    //                  // 2026-08-13 ExecuteIndirect 参数日志（节流 120 帧）：记录阴影渲染桶数 + 每桶偏移
    //                  // 阴影独立渲染项逐桶 ExecuteIndirect（方向光=lightIndex 0；ShadowEI 桶 hash 验证
    //                  // 日志已移除 2026-08-15——阴影修正后桶顺序确定性不再需要推断验证）
    //                  static uint32_t s_shadowEiDiagFrame = 0;
    //                  const bool diagEi = (++s_shadowEiDiagFrame % 120) == 1;
    //                  for (uint32_t bi = 0; bi < shadowItems.size(); ++bi) {
    //                      const auto &item = shadowItems[bi];
    //                      if (!item.IsValid())
    //                          continue;
    //                      // 桶段字节偏移：shadowIndirectArgs 前部桶段区 = bucketIndex × 5 × kMaxSubMeshRanges × 4B
    //                      const uint64_t bucketByteOff = static_cast<uint64_t>(item.bucketIndex) * 5u *
    //                                                     Renderer::RenderItemCommon::kMaxSubMeshRanges *
    //                                                     sizeof(uint32_t);
    //                      // instanceBuffer：阴影渲染用全局实例段（t12 gInstanceData 间接索引——
    //                      // ShadowRenderItem.instanceBuffer 未填充，用剔除层全局段地址；与主视口
    //                      // OpaqueRenderItem.instanceBuffer（globalInstanceBase）同源）
    //                      // 每桶 CullParamsL2c CBV（b4，2026-08-15 对齐主视口：gBucketBase = 本桶
    //                      // shadowAppend 起始偏移——VS gShadowAppend[gBucketBase+instanceID]；
    //                      // 阴影无材质语义 materialIndex=0；ObjectCB 256B 对齐分配（#710））
    //                      struct CullParamsL2cData {
    //                          uint32_t enabled;
    //                          uint32_t bucketBase;
    //                          uint32_t materialIndex;
    //                          uint32_t pad3;
    //                      };
    //                      const uint32_t shadowBucketOffset = culling.GetBucketOffset(item.bucketIndex);
    //                      CullParamsL2cData cbData{1u, shadowBucketOffset, 0u, 0u};
    //                      D3D12_GPU_VIRTUAL_ADDRESS cbAddr =
    //                          m_context->FrameResourceManager->Allocate("ObjectCB", &cbData, sizeof(cbData));
    //                      m_shadowRenderer->ExecuteIndirect(cmd, item.geometryHandle, culling.GetBufferAddress(),
    //                                                        shadowAppendAddr, shadowArgsRes, bucketByteOff,
    //                                                        item.subMeshRangeCount, cbAddr);
    //                  }
    //              }
    //
    //              m_shadowRenderer->EndOffscreen(cmd);
    //
    //              // 规则 10 对称屏障（2026-08-13 修复 #538）：出口 DEPTH_WRITE→COMMON（恢复初始状态）
    //              D3D12_RESOURCE_BARRIER bShadowDepthOut = CD3DX12_RESOURCE_BARRIER::Transition(
    //                  depthTexture, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
    //              cmd.Get()->ResourceBarrier(1, &bShadowDepthOut);
    //
    //              cmd.Close();
    //              m_context->FrameDriver->SubmitRenderCommand(RenderPhase::PrePass, cmdH);
    //              uint64_t seq = m_context->GetNextSequence();
    //              m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
    //          },
    //      .phase = TaskPhase::Render,
    //      .threadType = ThreadType::Render,
    //      .priority = TaskPriority::Normal,
    //      .renderPhase = RenderPhase::PrePass,
    //      .alwaysRun = true});
}
