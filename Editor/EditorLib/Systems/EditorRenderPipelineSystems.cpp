#include "Editor.h"
#include "Container/ViewportHost/EditorViewport.h" // m_viewport（GetGBufferRTVs/GetDSVHandle/GetGBufferResource/GetSceneColorResource 等）
#include "Event/MessageDispatcher.h"
#include "Framework/SystemRegistry.h"
#include "Renderer/World/Runtime/CullingLayer/CullingLayer.h" // 剔除层门面（IsCullingReady/Resources().GetAppendBufferHandle）
#include "Renderer/Effects/AO/AmbientOcclusionManager.h"       // GetAmbientMapSRV（Lighting 绑定）
#include "Renderer/Effects/AutoExposure/AutoExposureManager.h" // 自动曝光（RenderPhase::AutoExposure）
#include "Renderer/Effects/Bloom/BloomManager.h"               // Bloom（Tonemap 前，同相位依赖排序）
#include "Renderer/World/Environment/Fog/FogManager.h"
#include "Renderer/World/Environment/Weather/WeatherManager.h"
#include "Renderer/World/Environment/Hdr/HdrManager.h"
#include "Renderer/World/Scene/Water/WaterManager.h"               // 大气环境层（统一入口：Fog/Weather/Water/Hdr）
#include "Renderer/World/Environment/Hdr/HdrManager.h"                 // HDR 参数（设备上下文已不再持有，2026-12-05）
#include "Renderer/World/Environment/Fog/FogManager.h"                    // 雾：完整类型（FogManager::GetCBAddress 等）
#include "Renderer/World/Environment/Weather/WeatherManager.h"            // 天气/雨参数（sceneEnvironment.weather 唯一来源）
#include "Renderer/Effects/Hzb/HzbManager.h"                   // GetHzbResource/GetHzbSRV（水 pass 绑定）
#include "Renderer/Effects/SSR/SsrManager.h"                   // GetReflectionSRV（水 pass 反射图）
#include "Renderer/Effects/Taa/TaaManager.h"                   // TAA（Tonemap 前，同相位依赖排序）
#include "Resource/Material/MaterialManager.h"
#include "Renderer/Pipeline/LightingRenderer.h"
#include "Renderer/Pipeline/OpaqueRenderer.h"
#include "Renderer/Pipeline/WaterRenderer.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/RenderItemBuilder/TRenderQueue.h" // WaterRenderItem（m_waterQueue）
#include "Renderer/World/Scene/LightManager/LightManager.h"
#include "Renderer/World/Environment/Sky/SkyboxManager.h"    // GetCubeSRV（Lighting 环境贴图）
#include "Renderer/World/Scene/Water/WaterManager.h"     // GetWaterCBAddress/GetEnvironmentMap（水 pass）
#include "Renderer/ViewLayer/ViewRegistry.h" // 二分实验：WasFrameWritten(viewIndex)
#include "Resource/GpuResourceManager.h"     // GetResource（间接绘制命令缓冲）
#include "Scheduler/FrameDriver.h"
#include <DirectXMath.h>

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::World; // 环境/场景管理器已迁入 World
using namespace DX12Engine::Resource;
using namespace DX12Engine::Scheduler;
using namespace DX12Engine::ECS;

// ========================================================================
// Editor::RegisterEditorPipelineSystems — 主渲染管线 System 注册（EditorRenderPipelineSystems.cpp）
//
// 拆分来源：Editor.cpp 的 RegisterEditorRenderSystems（2026-08-19 重构——Editor.cpp 2880 行
// 拆分为多个文件）。内容：EditorOpaqueRenderSystem / EditorLightingRenderSystem /
// EditorWaterRenderSystem。均为 Render 阶段全屏 PASS（资源屏障对称规则 10，命令池配对规则 26）。
// ========================================================================
void Editor::RegisterEditorPipelineSystems() {
    // ── EditorOpaqueRenderSystem：G-buffer 通道（RenderPhase::Opaque） ──
    // 使用 EditorViewport 的 WindowFrameResources 作为 G-buffer
    SystemRegistry::Register(
        {.name = "EditorOpaqueRenderSystem",
         .func =
             [this](const MessageContext &) {
                 // 相位守卫（2026-12-03 用户定案）：模块照常执行，但禁用相位**不录制也不提交**
                 if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                     !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::Opaque))
                     return;
                 if (!m_opaqueRenderer)
                     return;
                 auto *gbufRTVs = m_viewport ? m_viewport->GetGBufferRTVs() : nullptr;
                 if (!gbufRTVs || gbufRTVs[0].ptr == 0)
                     return;

                 // 资源可用性检查必须全部在 Acquire 之前完成（API_Constraints.md 附录 §1：
                 // early-return 不能发生在分配器获取之后，否则 cmdH/allocH 每帧泄漏，池无限增长）
                 D3D12_CPU_DESCRIPTOR_HANDLE rtvs[6] = {
                     gbufRTVs[0], gbufRTVs[1], gbufRTVs[2], gbufRTVs[3],
                     gbufRTVs[4], // Emissive
                     gbufRTVs[5], // Velocity（TAA P3，2026-12-02）
                 };
                 if (rtvs[0].ptr == 0 || rtvs[1].ptr == 0 || rtvs[2].ptr == 0 || rtvs[3].ptr == 0 || rtvs[4].ptr == 0 ||
                     rtvs[5].ptr == 0)
                     return;
                 auto dsvHandle = m_viewport ? m_viewport->GetDSVHandle() : D3D12_CPU_DESCRIPTOR_HANDLE{};
                 if (dsvHandle.ptr == 0)
                     return;

                 uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                 auto allocH = m_context->GetAllocatorHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                 auto alloc = m_context->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                 auto cmdH = m_context->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                 auto cmd = m_context->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                 // 资源屏障：COMMON → RENDER_TARGET
                 auto barrierRT = [&](ID3D12Resource *res) {
                     if (!res)
                         return;
                     auto b = CD3DX12_RESOURCE_BARRIER::Transition(res, D3D12_RESOURCE_STATE_COMMON,
                                                                   D3D12_RESOURCE_STATE_RENDER_TARGET);
                     cmd.Get()->ResourceBarrier(1, &b);
                 };
                 for (int i = 0; i < DX12Engine::Renderer::WindowFrameResources::kGBufferCount; ++i)
                     barrierRT(m_viewport->GetGBufferResource(i));

                 // 设置视口和裁剪矩形（使用 EditorViewport 尺寸，与 G-buffer RT 匹配）
                 D3D12_VIEWPORT vp = {0, 0, (float)m_viewport->GetWidth(), (float)m_viewport->GetHeight(), 0, 1};
                 D3D12_RECT sr = {0, 0, (LONG)m_viewport->GetWidth(), (LONG)m_viewport->GetHeight()};
                 cmd.Get()->RSSetViewports(1, &vp);
                 cmd.Get()->RSSetScissorRects(1, &sr);

                 ID3D12DescriptorHeap *heaps[] = {m_context->DescriptorHeaps->GetHeap(
                     D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, HeapTag::EditorViewport)};
                 cmd.Get()->SetDescriptorHeaps(1, heaps);

                 // 深度缓冲屏障：COMMON → DEPTH_WRITE
                 ID3D12Resource *depthRes = m_viewport ? m_viewport->GetDepthResource() : nullptr;
                 if (depthRes) {
                     auto depthBarrier = CD3DX12_RESOURCE_BARRIER::Transition(depthRes, D3D12_RESOURCE_STATE_COMMON,
                                                                              D3D12_RESOURCE_STATE_DEPTH_WRITE);
                     cmd.Get()->ResourceBarrier(1, &depthBarrier);
                 }

                 cmd.Get()->OMSetRenderTargets(6, rtvs, FALSE, &dsvHandle);

                 // 一次性诊断（2026-12-02）：按"渲染器是否启用"上报 G-buffer 参与者与靶数。
                 // 排查 "render target format in slot N does not match PSO" 时先看这条：
                 // 2026-12-02 清理：G-buffer 靶数一次性诊断已移除（kGBufferCount 契约见 FormatConsistency.md）

                 const float clearColor[4] = {0, 0, 0, 0};
                 cmd.Get()->ClearRenderTargetView(rtvs[0], clearColor, 0, nullptr);
                 cmd.Get()->ClearRenderTargetView(rtvs[1], clearColor, 0, nullptr);
                 cmd.Get()->ClearRenderTargetView(rtvs[2], clearColor, 0, nullptr);
                 cmd.Get()->ClearRenderTargetView(rtvs[3], clearColor, 0, nullptr);
                 cmd.Get()->ClearRenderTargetView(rtvs[4], clearColor, 0, nullptr);
                 cmd.Get()->ClearRenderTargetView(rtvs[5], clearColor, 0, nullptr); // Velocity：0 = 无运动
                 cmd.Get()->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.0f, 0,
                                                  0, nullptr); // Reversed-Z：远值 = 0

                 D3D12_GPU_VIRTUAL_ADDRESS passCBAddr = m_context->FrameResourceManager->GetPassCBAddress();
                 D3D12_GPU_DESCRIPTOR_HANDLE matSRV = m_context->MaterialMgr->GetMaterialBufferSRV();
                 D3D12_GPU_DESCRIPTOR_HANDLE texHeapStart = m_context->DescriptorHeaps->GetPartitionGpuHandle(
                     PartitionType::Texture, 0, HeapTag::EditorViewport);

                 // 2026-12-02 清理：matSRV 逐段诊断已移除

                 m_opaqueRenderer->BeginFrameGBuffer(cmd, passCBAddr, matSRV, texHeapStart);

                 auto &culling = CullingLayer::CullingLayer::GetInstance();
                 const auto &drawCmds = m_opaqueBuilder->GetIndirectDrawCommands();

                 // 2026-12-03 清理（二分实验结项）：主视口固定消费 **view0**（相机视口）的剔除结果。
                 //   实验结论：把 view1 数据喂给主视口后出现的错乱，主因不在数据侧，而在
                 //   `Shadow.hlsl` 的 `gStartInstance` 未真正绑定到 b5（见 BugFix §二十一）。
                 constexpr uint32_t consumerView = 0u;
                 const auto &consumerViewCtx = culling.GetContext(consumerView);
                 const bool consumerWritten =
                     DX12Engine::ViewLayer::ViewRegistry::GetInstance().WasFrameWritten(consumerView);

                 // 2026-11-01 修复（#741 + #744）：
                 // ① 参数缓冲必须是 DrawCommandsUAV（default 堆 + ALLOW_UNORDERED_ACCESS）。
                 //    drawCommandsUploadRes 是 DrawCommands —— upload 堆、flags=none，只允许 GENERIC_READ，
                 //    对它做 NPSR→INDIRECT_ARGUMENT 屏障非法 → #741 RESOURCE_BARRIER_INVALID_HEAP。
                 //    而且 upload 侧只是 CPU 模板，阶段三回填的 instanceCount 写在 UAV 那份上。
                 // ② 偏移必须在【同一资源】内算：原式 drawCommandsUAVAddr - drawCommandsUploadAddr
                 //    是两个独立 ring buffer 的 GPU 地址相减，差值无意义（可能为负→转 uint64 天文数字）
                 //    → 传给 ExecuteIndirect 就是 #744 Argument buffer overflow。
                 ID3D12Resource *drawCommandsUAVRes = consumerViewCtx.drawCommandsUAVRes;

                 // 2026-11-01 修复：t12（gCompactInstanceList）必须绑【紧凑列表】段地址。
                 // VS 用的索引是 gStartInstance + instanceID = 紧凑列表槽位（阶段三写入的顺序），
                 // 而此前这里绑的是源实例段（instanceSegmentAddr）→ 用紧凑索引读源数组 →
                 // 只要剔除/合并后顺序与源顺序不同，取到的就是别的实例的矩阵 → 位置错乱。
                 const D3D12_GPU_VIRTUAL_ADDRESS compactListAddr = consumerViewCtx.compactInstanceDataAddr;

                 // 守卫：t12 是 Root SRV（裸 GPU 地址，无描述符边界），绑 0 等于让 GPU 从地址 0 读实例
                 // → 页错误 → 设备移除。空批次帧（FrameSync 未分配 CompactInstanceData）就会出现 0，
                 // 该帧必须整帧跳过绘制。
                 if (!drawCmds.empty() && compactListAddr == 0) {
                     static bool s_t12WarnedOnce = false;
                     if (!s_t12WarnedOnce) {
                         s_t12WarnedOnce = true;
                         m_context->Logging->Error("[OpaqueRender] compactInstanceDataAddr == 0（本帧紧凑列表未"
                                                   "分配）—— 跳过间接绘制；t12 绑地址 0 会让 GPU 读地址 0");
                     }
                 }

                 // ── 无剔除直绘通路（2026-12-03 用户定案）──
                 //   剔除关闭（预览上下文）时没有 indirect args（没人写 DrawCommandsUAV）→ ExecuteIndirect 零绘制。
                 //   因此这里逐条直绘：桶内容已由 BuilderUpload 的 `Dispatch` 提供（剔除关闭时
                 //   喂的是 EditorOctreeCulling 产出的恒真可见集合，2026-12-05）；蒙皮本来就是直绘。
                 const bool cullingEnabled =
                     (m_context->FrameDriver != nullptr && m_context->FrameDriver->IsCullingEnabled());
                 if (!cullingEnabled) {
                     // 隔离实验结论（2026-12-04）：直绘不是设备移除的原因（真因是实例地址恒 0，
                     //   已在 FrameSync 补齐上传回填 + SkinnedRenderer 加 0 地址防护）→ 恢复正常直绘。
                     if (!m_opaqueQueue.GetItems().empty()) {
                         for (const auto &item : m_opaqueQueue.GetItems()) {
                             if (!item.IsValid())
                                 continue;
                             m_opaqueRenderer->DrawInstancedGBuffer(
                                 cmd, item.geometryHandle, item.instanceBuffer, item.instanceCount, item.startIndex,
                                 item.startVertex, item.indexCount, item.vbAddress, item.vbStride, item.vbSizeBytes,
                                 item.ibAddress, item.ibSizeBytes, item.indexFormat, item.topology);
                         }
                     }
                 } else if (!drawCmds.empty() && consumerWritten && drawCommandsUAVRes && compactListAddr != 0) {
                     const uint64_t segmentOffset =
                         consumerViewCtx.drawCommandsUAVAddr - drawCommandsUAVRes->GetGPUVirtualAddress();
                     const uint64_t cmdByteOffset =
                         segmentOffset + static_cast<uint64_t>(m_opaqueBuilder->GetGlobalCommandOffset()) *
                                             sizeof(OpaqueIndirectCommand);

                     // 入口状态 UNORDERED_ACCESS（与 frame_resource.json 的 initialState 一致）
                     D3D12_RESOURCE_BARRIER bIndirect =
                         CD3DX12_RESOURCE_BARRIER::Transition(drawCommandsUAVRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                              D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                     cmd.Get()->ResourceBarrier(1, &bIndirect);

                     m_opaqueRenderer->DrawInstancedGBufferIndirect(cmd, drawCommandsUAVRes, cmdByteOffset,
                                                                    static_cast<uint32_t>(drawCmds.size()),
                                                                    compactListAddr);

                     // 对称恢复（规则 10）：下一帧 CullingRenderer::BeginFrame 的 COPY 以 UNORDERED_ACCESS 作
                     // StateBefore
                     D3D12_RESOURCE_BARRIER bIndirectBack = CD3DX12_RESOURCE_BARRIER::Transition(
                         drawCommandsUAVRes, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                     cmd.Get()->ResourceBarrier(1, &bIndirectBack);
                 }
                 // 2026-12-02 清理：此处原为 `Logging->Info("OpaqueIndirectCommand buffer is empty")`，
                 // 每帧刷一条（实测单次运行 497 条）。命令流为空是**正常状态**（无可见批次/首帧），
                 // 属稳定模块的高频噪声，直接静默（帧健康/主循环诊断日志已于 2026-12-03 整体移除）。

                 // ── 蒙皮（2026-12-03，标准管线）：与不透明同阶段画进 G-buffer ──
                 //   数据链：AnimationAdvancer → Skinning 段 → SkinnedRenderItem → 这里
                 // 诊断（2026-12-03）：确认"队列有内容 → 直绘命令真的发出去"（只在数值变化时打）
                 // 隔离实验结论（2026-12-04）：直绘非真因（真因=实例地址恒 0，已修）→ 恢复蒙皮直绘；
                 //   SkinnedRenderer 内部保留"地址为 0 则跳过"的防护（规则 33）。
                 if (m_skinnedRenderer && !m_skinnedQueue.GetItems().empty()) {
                     m_skinnedRenderer->BeginFrameGBuffer(cmd, passCBAddr, matSRV, texHeapStart);
                     m_skinnedRenderer->DrawGBuffer(cmd, m_skinnedQueue);
                     m_skinnedRenderer->EndFrameGBuffer();
                 }
                 m_opaqueRenderer->EndFrameGBuffer();

                 // 屏障：RENDER_TARGET → COMMON
                 auto barrierBack = [&](ID3D12Resource *res) {
                     auto b = CD3DX12_RESOURCE_BARRIER::Transition(res, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                                   D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &b);
                 };
                 for (int i = 0; i < DX12Engine::Renderer::WindowFrameResources::kGBufferCount; ++i)
                     barrierBack(m_viewport->GetGBufferResource(i));

                 // 深度缓冲恢复 COMMON，供后续 PrePass/PostProcess 系统正确过渡
                 if (depthRes) {
                     auto depthBack = CD3DX12_RESOURCE_BARRIER::Transition(depthRes, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                                           D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &depthBack);
                 }

                 cmd.Close();
                 m_context->FrameDriver->SubmitRenderCommand(RenderPhase::Opaque, cmdH);
                 uint64_t seq = m_context->GetNextSequence();
                 m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
             },
         .phase = TaskPhase::Render,
         .threadType = ThreadType::Render,
         .priority = TaskPriority::Normal,
         .renderPhase = RenderPhase::Opaque,
         .alwaysRun = true});

    // ── EditorLightingRenderSystem：光照 Pass（RenderPhase::Lighting） ──
    SystemRegistry::Register(
        {.name = "EditorLightingRenderSystem",
         .func =
             [this](const MessageContext &) {
                 // 相位守卫（2026-12-05 用户定案）：**删除"有没有不透明内容"这一门控**。
                 //   大型引擎（UE5 FDeferredShadingSceneRenderer / Unity Deferred Lighting）的延迟光照是
                 //   **按视口/按调度计划固定执行**的，裁剪来源只有 ① 上下文相位 ② 资源就绪；
                 //   "某个桶为空"从来不是裁剪条件。空内容帧 = 在清屏后的 G-buffer 上跑一次全屏光照，
                 //   输出清屏色，与大型引擎一致（有内容时本就要跑，不增加额外开销）。
                 //   历史教训：2026-08-23 曾因 `m_opaqueQueue` 恒空而改用"间接绘制命令非空"作为判据；
                 //   一旦数据换了产出路径（蒙皮 → `m_skinnedQueue`、公告牌、水），判据没跟着换，
                 //   PASS 就无声消失 —— 角色预览正是如此：G-buffer 有 8 条蒙皮绘制、光照却整帧没录。
                 //   G-buffer 的新鲜度由 EditorOpaqueRenderSystem 每帧开头的 6×ClearRenderTargetView 保证。
                 if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                     !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::Lighting))
                     return;
                 if (!m_lightingRenderer)
                     return;
                 if (!m_viewport || m_viewport->GetSceneColorResource() == nullptr ||
                     m_viewport->GetRTVHandle().ptr == 0)
                     return;

                 uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                 auto allocH = m_context->GetAllocatorHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                 auto alloc = m_context->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                 auto cmdH = m_context->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                 auto cmd = m_context->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                 // 屏障：G-buffer 状态 COMMON → PIXEL_SHADER_RESOURCE（光照恒执行 → 恒需要；规则 10 出口对称）
                 {
                     auto barrierToSRV = [&](ID3D12Resource *res) {
                         auto b = CD3DX12_RESOURCE_BARRIER::Transition(res, D3D12_RESOURCE_STATE_COMMON,
                                                                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                         cmd.Get()->ResourceBarrier(1, &b);
                     };
                     for (int i = 0; i < DX12Engine::Renderer::WindowFrameResources::kGBufferCount; ++i)
                         barrierToSRV(m_viewport->GetGBufferResource(i));
                 }

                 // 屏障：场景颜色 RT COMMON → RENDER_TARGET（Wireframe 与光照都画到这里，始终需要；
                 // sceneColorRes 非空已在上方 Acquire 前检查，此处直接取用不再判空）
                 ID3D12Resource *sceneColorRes = m_viewport->GetSceneColorResource();
                 {
                     auto sceneBarrier = CD3DX12_RESOURCE_BARRIER::Transition(
                         sceneColorRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
                     cmd.Get()->ResourceBarrier(1, &sceneBarrier);
                 }

                 // 设置描述符堆
                 ID3D12DescriptorHeap *heaps[] = {m_context->DescriptorHeaps->GetHeap(
                     D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, HeapTag::EditorViewport)};
                 cmd.Get()->SetDescriptorHeaps(1, heaps);

                 // 绑定场景颜色 RT 为渲染目标
                 D3D12_CPU_DESCRIPTOR_HANDLE sceneRTV = m_viewport->GetRTVHandle();
                 if (sceneRTV.ptr == 0)
                     return;
                 cmd.Get()->OMSetRenderTargets(1, &sceneRTV, FALSE, nullptr);

                 // 设置视口和裁剪矩形（使用 EditorViewport 尺寸，与 RT 匹配）
                 D3D12_VIEWPORT vp = {0, 0, (float)m_viewport->GetWidth(), (float)m_viewport->GetHeight(), 0, 1};
                 D3D12_RECT sr = {0, 0, (LONG)m_viewport->GetWidth(), (LONG)m_viewport->GetHeight()};
                 cmd.Get()->RSSetViewports(1, &vp);
                 cmd.Get()->RSSetScissorRects(1, &sr);

                 // 光照（恒执行：上下文相位允许即执行，不看内容多少——与大型引擎的延迟光照一致）
                 {
                     // 2026-08-10 改造：ssaoSrv/envMapSrv 不再设标志（SetHasSsao/SetHasEnvMap 已移除）——
                     // AmbientOcclusionManager/SkyboxManager get 无实际时返回 BlankTextureProvider
                     // 默认纹理（white2D/blackCube），着色器直采（lighting.hlsl 无 gHasSsao/gHasEnvMap 分支）；
                     // LightingRenderer 对空句柄条件跳过绑定（ptr!=0 才 SetGraphicsRootDescriptorTable）。
                     auto ssaoSrv = DX12Engine::Renderer::AmbientOcclusionManager::GetInstance().GetAmbientMapSRV();
                     auto envMapSrv = DX12Engine::World::SkyboxManager::GetInstance().GetCubeSRV();
                     // 阴影标志（保留——比较采样需 gShadowParams/gShadowMaps 根参数绑定保护）
                     auto *lightMgr = &DX12Engine::World::LightManager::GetInstance();
                     if (lightMgr) {
                         // 2026-12-02 恢复采样的**唯一判定点**：只有阴影参数与阴影图 SRV 都有效时才允许着色器采样，
                         //   `lighting.hlsl` 的采样门控是 `light.CastShadow > 0.5 && gHasShadow > 0.5`。
                         //   任一句柄为空 → gHasShadow=0 → 不访问根参数 [10]/[11]（避免 GBV #935 / 读到遗留描述符）。
                         const bool shadowReady =
                             lightMgr->GetShadowDataSRV().ptr != 0 && lightMgr->GetShadowMapSRV().ptr != 0;
                         lightMgr->SetHasShadow(shadowReady);
                     }
                     // ── 解析雾（2026-12-03）：每帧刷新参数并上传 b3 cbFog ──
                     //   相机位置 = 主相机；太阳 = 第一盏方向光（Direction 是**光传播方向**，取反得"指向光源"）。
                     //   同一份参数也决定 3) 里的剔除截断距离（GetMaxViewDistance），两边共用不会漂移。
                     auto &fogMgr = DX12Engine::World::FogManager::GetInstance();
                     fogMgr.SetCameraPos(m_context->CameraMgr->GetMainCamera().Position);
                     if (lightMgr) {
                         const uint32_t dirCount =
                             lightMgr->GetLightCount(DX12Engine::World::LightType::Directional);
                         if (dirCount > 0) {
                             if (const auto *sun = lightMgr->GetLight(DX12Engine::World::LightType::Directional, 0)) {
                                 fogMgr.SetSun({-sun->Direction.x, -sun->Direction.y, -sun->Direction.z},
                                               {sun->Strength.x, sun->Strength.y, sun->Strength.z});
                             }
                         }
                     }
                     // 地表湿润度 → 雾常量的空闲通道 CameraPos.w（lighting.hlsl 用它做"湿地面"）
                     fogMgr.SetSurfaceWetness(DX12Engine::World::WeatherManager::GetInstance().GetWetness());
                     // 积水阈值（2026-12-03 P2-1）：WeatherManager（场景文件）→ 雾常量 SurfaceParams.z → lighting.hlsl
                     fogMgr.SetPuddleThreshold(
                         DX12Engine::World::WeatherManager::GetInstance().GetPuddleThreshold());
                     // 贴地水雾的噪声滚动时间（秒）
                     fogMgr.AddTime(m_context->MainTimer ? m_context->MainTimer->GetDeltaTime() : 0.0f);
                     // 闪电（2026-12-03）：WeatherManager 状态机 → ①方向光强度倍率 ②雾色/散射提亮。
                     //   倍率只在变化时置脏（LightManager::SetLightningFlash），不闪的帧零开销。
                     {
                         auto &weatherMgr = DX12Engine::World::WeatherManager::GetInstance();
                         const float flash = weatherMgr.TickLightning(
                             m_context->MainTimer ? m_context->MainTimer->GetDeltaTime() : 0.0f);
                         if (lightMgr)
                             lightMgr->SetLightningFlash(flash);
                         // 雾常量 SunDirection.w（空闲通道）→ 闪电瞬间照亮整片雨幕
                         fogMgr.SetLightningFlash(flash);
                     }
                     fogMgr.Update(fence, m_context->GetCompletedFence());

                     m_lightingRenderer->BeginFrame(
                         cmd, m_context->FrameResourceManager->GetPassCBAddress(),
                         DX12Engine::World::LightManager::GetInstance().GetLightCBAddress(),
                         m_viewport->GetGBufferSRV(0), m_viewport->GetGBufferSRV(1), m_viewport->GetGBufferSRV(2),
                         m_viewport->GetGBufferSRV(3), m_viewport->GetGBufferSRV(4), ssaoSrv, envMapSrv,
                         {} /* cubemapArraySrv */,
                         lightMgr ? lightMgr->GetShadowDataSRV() : D3D12_GPU_DESCRIPTOR_HANDLE{},
                         lightMgr ? lightMgr->GetShadowMapSRV() : D3D12_GPU_DESCRIPTOR_HANDLE{},
                         m_viewport->GetDepthSRV(), // 主相机深度（2026-08-13：worldPos 深度重建）
                         fogMgr.GetCBAddress());    // slot13 b3 cbFog（解析雾参数）
                     m_lightingRenderer->Draw(cmd);
                     m_lightingRenderer->EndFrame();
                 }

                 // 屏障回退：G-buffer SRV → COMMON（规则 10：入口转 PSR，出口必须对称恢复）
                 {
                     auto barrierToCommon = [&](ID3D12Resource *res) {
                         auto b = CD3DX12_RESOURCE_BARRIER::Transition(res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                                       D3D12_RESOURCE_STATE_COMMON);
                         cmd.Get()->ResourceBarrier(1, &b);
                     };
                     for (int i = 0; i < DX12Engine::Renderer::WindowFrameResources::kGBufferCount; ++i)
                         barrierToCommon(m_viewport->GetGBufferResource(i));
                 }

                 // 屏障：场景颜色 RT RENDER_TARGET → COMMON
                 if (sceneColorRes) {
                     auto sceneBack = CD3DX12_RESOURCE_BARRIER::Transition(
                         sceneColorRes, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &sceneBack);
                 }

                 cmd.Close();
                 m_context->FrameDriver->SubmitRenderCommand(RenderPhase::Lighting, cmdH);
                 uint64_t seq = m_context->GetNextSequence();
                 m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
             },
         .phase = TaskPhase::Render,
         .threadType = ThreadType::Render,
         .priority = TaskPriority::Normal,
         .renderPhase = RenderPhase::Lighting,
         .alwaysRun = true});

    // ── EditorWaterRenderSystem：水体渲染（RenderPhase::Transparent，Lighting 之后） ──
    if (m_waterRenderer && m_waterBuilder) {
        SystemRegistry::Register(
            {.name = "EditorWaterRenderSystem",
             .func =
                 [this](const MessageContext &) {
                     if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                         !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::Transparent))
                         return;
                     if (m_waterQueue.Empty() || !m_viewport)
                         return;
                     if (!m_context->DeviceContext)
                         return;

                     // 资源可用性检查必须全部在 Acquire 之前完成（API_Constraints.md 附录 §1 /
                     // .atomcode.md 规则 26：early-return 不能发生在分配器获取之后，否则 cmdH/allocH 泄漏）
                     ID3D12Resource *sceneColorRes = m_viewport->GetSceneColorResource();
                     if (!sceneColorRes)
                         return;
                     D3D12_CPU_DESCRIPTOR_HANDLE sceneRTV = m_viewport->GetRTVHandle();
                     if (sceneRTV.ptr == 0)
                         return;

                     uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                     auto allocH = m_context->GetAllocatorHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                     auto alloc = m_context->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                     auto cmdH = m_context->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                     auto cmd = m_context->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                     // 屏障：sceneColor COMMON → RENDER_TARGET（水绘制输出）
                     // （2026-08-12 更新：预水快照拷贝已移除——SSR 合成（RenderPhase::SSR）已把
                     //   sceneColor 拷贝到预水快照做合成基底；水改用反射图采样（gSsrReflection），
                     //   不再依赖预水快照。水系统只需 sceneColor 直接转 RENDER_TARGET 画水）
                     auto sceneBarrier = CD3DX12_RESOURCE_BARRIER::Transition(
                         sceneColorRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
                     cmd.Get()->ResourceBarrier(1, &sceneBarrier);

                     // 屏障：深度缓冲 COMMON → DEPTH_READ | PIXEL_SHADER_RESOURCE
                     // （水 pass 同时：①深度测试读（PSO DepthEnable=TRUE）②PS 采样深度 SRV t11（water.hlsl:106）
                     //   GBV #942：单独 DEPTH_READ 不含 PS 采样位 → 需组合状态）
                     ID3D12Resource *depthRes = m_viewport->GetDepthResource();
                     if (depthRes) {
                         auto depthBarrier = CD3DX12_RESOURCE_BARRIER::Transition(
                             depthRes, D3D12_RESOURCE_STATE_COMMON,
                             D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                         cmd.Get()->ResourceBarrier(1, &depthBarrier);
                     }

                     // 屏障：HZB COMMON → PIXEL_SHADER_RESOURCE（PS 采样 t12 水面反射层级步进——
                     // 规则 10 对称：出口恢复 COMMON；HZB_Build 阶段后为 COMMON，此处转入）
                     auto &hzbMgr = DX12Engine::Renderer::HzbManager::GetInstance();
                     ID3D12Resource *hzbRes = hzbMgr.GetHzbResource();
                     if (hzbRes) {
                         auto hzbBarrier = CD3DX12_RESOURCE_BARRIER::Transition(
                             hzbRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                         cmd.Get()->ResourceBarrier(1, &hzbBarrier);
                     }

                     // 视口和裁剪矩形
                     D3D12_VIEWPORT vp = {0, 0, (float)m_viewport->GetWidth(), (float)m_viewport->GetHeight(), 0, 1};
                     D3D12_RECT sr = {0, 0, (LONG)m_viewport->GetWidth(), (LONG)m_viewport->GetHeight()};
                     cmd.Get()->RSSetViewports(1, &vp);
                     cmd.Get()->RSSetScissorRects(1, &sr);

                     // 描述符堆
                     ID3D12DescriptorHeap *heaps[] = {m_context->DescriptorHeaps->GetHeap(
                         D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, HeapTag::EditorViewport)};
                     cmd.Get()->SetDescriptorHeaps(1, heaps);

                     // 绑定场景颜色 RT + 深度缓冲（PSO 要求 DSV 非空，否则 D3D12 报错 #615；
                     // sceneRTV 已在 Acquire 前检查非空）
                     D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = m_viewport->GetDSVHandle();
                     cmd.Get()->OMSetRenderTargets(1, &sceneRTV, FALSE, dsvHandle.ptr != 0 ? &dsvHandle : nullptr);

                     // 全局 CB 地址
                     D3D12_GPU_VIRTUAL_ADDRESS passCBAddr = m_context->FrameResourceManager->GetPassCBAddress();
                     D3D12_GPU_VIRTUAL_ADDRESS lightCBAddr =
                         DX12Engine::World::LightManager::GetInstance().GetLightCBAddress();
                     D3D12_GPU_DESCRIPTOR_HANDLE matSRV = m_context->MaterialMgr->GetMaterialBufferSRV();
                     D3D12_GPU_VIRTUAL_ADDRESS waterCBAddr =
                         DX12Engine::World::WaterManager::GetInstance().GetWaterCBAddress();

                     // 2026-12-02 防护：水面常量缓冲地址为 0（分配失败）时**跳过水面绘制**，
                     // 绝不以 CBV 地址 0 绑定——地址 0 会让 GPU 从无效地址读常量 → 页错误 → 设备丢失
                     // （长跑 0x887A0005 的直接触发点）。相关归因见 WaterManager::UpdateAndUpload 的 Reclaim 修复。
                     if (waterCBAddr == 0) {
                         static bool s_waterSkipWarned = false;
                         if (!s_waterSkipWarned && m_context->Logging) {
                             s_waterSkipWarned = true;
                             m_context->Logging->Warn(
                                 "[WaterPass] waterCBAddr == 0（水面常量缓冲未分配）→ 本帧跳过水面绘制");
                         }
                     } else {
                         m_waterRenderer->BeginFrame(
                             cmd, passCBAddr, lightCBAddr, matSRV, waterCBAddr,
                             m_context->DescriptorHeaps->GetPartitionGpuHandle(
                                 DX12Engine::Resource::PartitionType::Texture, 0, HeapTag::EditorViewport),
                             m_viewport ? m_viewport->GetDepthSRV() : D3D12_GPU_DESCRIPTOR_HANDLE{},
                             DX12Engine::Renderer::HzbManager::GetInstance().GetHzbSRV(),
                             m_viewport ? m_viewport->GetPreWaterSceneColorSRV() : D3D12_GPU_DESCRIPTOR_HANDLE{},
                             DX12Engine::Renderer::SsrManager::GetInstance().GetReflectionSRV(),
                             DX12Engine::World::FogManager::GetInstance().GetCBAddress());

                         auto &waterMgr = DX12Engine::World::WaterManager::GetInstance();
                         D3D12_GPU_DESCRIPTOR_HANDLE envMapSRV = waterMgr.GetEnvironmentMap();

                         auto &items = m_waterQueue.GetItems();
                         for (const auto &item : items) {
                             if (!item.IsValid())
                                 continue;
                             m_waterRenderer->DrawWater(cmd, item.geometryHandle, item.worldMatrix,
                                                        item.objectCBAddress, envMapSRV);
                         }
                         m_waterRenderer->EndFrame();
                     }

                     // 屏障：sceneColor RENDER_TARGET → COMMON
                     auto sceneBack = CD3DX12_RESOURCE_BARRIER::Transition(
                         sceneColorRes, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &sceneBack);

                     // 屏障：深度缓冲 DEPTH_READ | PIXEL_SHADER_RESOURCE → COMMON（对称屏障，规则 10）
                     if (depthRes) {
                         auto depthBack = CD3DX12_RESOURCE_BARRIER::Transition(
                             depthRes, D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_COMMON);
                         cmd.Get()->ResourceBarrier(1, &depthBack);
                     }

                     // 屏障：HZB PIXEL_SHADER_RESOURCE → COMMON（对称恢复，规则 10——入口 COMMON→PSR）
                     if (hzbRes) {
                         auto hzbBack = CD3DX12_RESOURCE_BARRIER::Transition(
                             hzbRes, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                         cmd.Get()->ResourceBarrier(1, &hzbBack);
                     }

                     cmd.Close();
                     m_context->FrameDriver->SubmitRenderCommand(RenderPhase::Transparent, cmdH);
                     uint64_t seq = m_context->GetNextSequence();
                     m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
                 },
             .phase = TaskPhase::Render,
             .threadType = ThreadType::Render,
             .priority = TaskPriority::Normal,
             .renderPhase = RenderPhase::Transparent,
             .alwaysRun = true});
    }

    // ── EditorRainRenderSystem：雨丝（RenderPhase::Transparent，**水之后**）──
    //   形态：实例化 + 程序化轮廓（无纹理资产）、GPU 回绕（零 CPU 模拟）、soft particle 深度渐隐、
    //         参与解析雾（b3）。深度：测试开 / 写关（半透明不污染深度），反向 Z → PSO 用 GREATER_EQUAL。
    //   资源状态：`sceneColor` COMMON→RENDER_TARGET、深度 `COMMON→DEPTH_READ|PIXEL_SHADER_RESOURCE`
    //   （DSV 与深度 SRV 同时需要 → 组合状态，与水面 pass 同款），出口**对称恢复**（规则 10）。
    if (m_rainRenderer) {
        std::vector<DX12Engine::Scheduler::SystemId> rainDeps;
        if (auto *waterSys = SystemRegistry::GetSystemByName("EditorWaterRenderSystem"))
            rainDeps.push_back(waterSys->id); // 雨必须在水之后画

        SystemRegistry::Register(
            {.name = "EditorRainRenderSystem",
             .func =
                 [this](const MessageContext &) {
                     if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                         !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::Transparent))
                         return;
                     auto &rain = *m_rainRenderer;
                     if (!m_viewport || !m_context->DeviceContext)
                         return;
                     if (!rain.IsReady() || !rain.GetParams().enabled)
                         return;

                     // 资源可用性检查**全部在 Acquire 之前**（规则 26：Acquire 之后 early-return 会泄漏池条目）
                     ID3D12Resource *sceneColorRes = m_viewport->GetSceneColorResource();
                     if (!sceneColorRes)
                         return;
                     D3D12_CPU_DESCRIPTOR_HANDLE sceneRTV = m_viewport->GetRTVHandle();
                     if (sceneRTV.ptr == 0)
                         return;
                     ID3D12Resource *depthRes = m_viewport->GetDepthResource();

                     uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                     auto allocH = m_context->GetAllocatorHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                     auto alloc = m_context->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                     auto cmdH = m_context->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                     auto cmd = m_context->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                     // 入口屏障
                     auto toRT = CD3DX12_RESOURCE_BARRIER::Transition(
                         sceneColorRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
                     cmd.Get()->ResourceBarrier(1, &toRT);
                     if (depthRes) {
                         auto toDepth = CD3DX12_RESOURCE_BARRIER::Transition(
                             depthRes, D3D12_RESOURCE_STATE_COMMON,
                             D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                         cmd.Get()->ResourceBarrier(1, &toDepth);
                     }

                     D3D12_VIEWPORT vp = {0, 0, (float)m_viewport->GetWidth(), (float)m_viewport->GetHeight(), 0, 1};
                     D3D12_RECT sr = {0, 0, (LONG)m_viewport->GetWidth(), (LONG)m_viewport->GetHeight()};
                     cmd.Get()->RSSetViewports(1, &vp);
                     cmd.Get()->RSSetScissorRects(1, &sr);

                     ID3D12DescriptorHeap *heaps[] = {m_context->DescriptorHeaps->GetHeap(
                         D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, HeapTag::EditorViewport)};
                     cmd.Get()->SetDescriptorHeaps(1, heaps);

                     // 场景色 + 深度（PSO 要求 DSV 非空）
                     D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = m_viewport->GetDSVHandle();
                     cmd.Get()->OMSetRenderTargets(1, &sceneRTV, FALSE, dsvHandle.ptr != 0 ? &dsvHandle : nullptr);

                     // 参数：相机位置 / 时间累加 / 主相机 viewProj
                     const auto &cam = m_context->CameraMgr->GetMainCamera();
                     // 雨参数每帧从 WeatherManager 拉取（= sceneEnvironment.weather.rain 的唯一来源），
                     // 场景里改 intensity/风/长宽即生效，不用碰 C++ 默认值。
                     auto &weatherMgr = DX12Engine::World::WeatherManager::GetInstance();
                     rain.SetParams(weatherMgr.GetRainParams());
                     // 镜头雨效（2026-12-03 P2-1）：水滴/暗角的数据主权在 WeatherManager（随场景保存）
                     rain.SetLensParams(weatherMgr.GetLensParams());
                     rain.SetCameraPos(cam.Position);
                     rain.Update(m_context->MainTimer ? m_context->MainTimer->GetDeltaTime() : 0.0f);

                     rain.BeginFrame(cmd, cam.ViewProjMatrix, m_viewport->GetDepthSRV(),
                                     DX12Engine::World::FogManager::GetInstance().GetCBAddress());
                     rain.Draw(cmd);
                     rain.DrawLensDrops(cmd);      // 镜头水滴：屏幕空间贴片（同 pass、只切 PSO）
                     rain.DrawWetLensOverlay(cmd); // 湿镜头暗角：全屏 quad（同 pass，再切一次 PSO）
                     rain.EndFrame();

                     // 出口屏障（对称恢复，规则 10）
                     auto backRT = CD3DX12_RESOURCE_BARRIER::Transition(
                         sceneColorRes, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &backRT);
                     if (depthRes) {
                         auto backDepth = CD3DX12_RESOURCE_BARRIER::Transition(
                             depthRes, D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_COMMON);
                         cmd.Get()->ResourceBarrier(1, &backDepth);
                     }

                     cmd.Close();
                     m_context->FrameDriver->SubmitRenderCommand(RenderPhase::Transparent, cmdH);
                     uint64_t seq = m_context->GetNextSequence();
                     m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
                 },
             .phase = TaskPhase::Render,
             .threadType = ThreadType::Render,
             .priority = TaskPriority::Normal,
             .renderPhase = RenderPhase::Transparent,
             .dependencies = rainDeps,
             .alwaysRun = true});
    }

    // ── EditorBillboardRenderSystem：公告牌渲染（RenderPhase::Billboard）──
    // 语义（FrameDriver.cpp:194）：复用 Opaque 深度、**不写深度**（PSO DepthWriteMask=ZERO）。
    // 绘制形态：**直接绘制** DrawInstanced(12, instanceCount)——不涉及间接绘制命令，
    // 与不透明实体的 ExecuteIndirect 完全隔离（P2 若加 GPU 剔除再单独加间接入口）。
    if (m_billboardRenderer && m_billboardBuilder) {
        SystemRegistry::Register(
            {.name = "EditorBillboardRenderSystem",
             .func =
                 [this](const MessageContext &) {
                     // 相位守卫（2026-12-05）：公告牌录在 RenderPhase::Billboard → 预览上下文不录
                     if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                         !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::Billboard))
                         return;
                     // 2026-12-01：改走间接绘制（与不透明同链路），队列形式已停用——
                     // 判据换成"构建器是否产出了命令"
                     if (!m_billboardBuilder || !m_billboardRenderer || !m_viewport)
                         return;
                     if (!m_context->DeviceContext)
                         return;

                     // 资源可用性检查必须全部在 Acquire 之前完成（规则 26：否则 cmdH/allocH 每帧泄漏）
                     ID3D12Resource *sceneColorRes = m_viewport->GetSceneColorResource();
                     if (!sceneColorRes)
                         return;
                     D3D12_CPU_DESCRIPTOR_HANDLE sceneRTV = m_viewport->GetRTVHandle();
                     D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = m_viewport->GetDSVHandle();
                     ID3D12Resource *depthRes = m_viewport->GetDepthResource();
                     if (sceneRTV.ptr == 0 || dsvHandle.ptr == 0 || !depthRes)
                         return;

                     uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                     auto allocH = m_context->GetAllocatorHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                     auto alloc = m_context->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                     auto cmdH = m_context->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                     auto cmd = m_context->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                     // 入口屏障（规则 10 对称：出口恢复）
                     auto sceneBarrier = CD3DX12_RESOURCE_BARRIER::Transition(
                         sceneColorRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
                     cmd.Get()->ResourceBarrier(1, &sceneBarrier);
                     // 深度：公告牌写深度（配合 alpha clip，保证树与树之间也正确遮挡）
                     // → DEPTH_WRITE；出口对称恢复 COMMON（规则 10）
                     auto depthBarrier = CD3DX12_RESOURCE_BARRIER::Transition(depthRes, D3D12_RESOURCE_STATE_COMMON,
                                                                              D3D12_RESOURCE_STATE_DEPTH_WRITE);
                     cmd.Get()->ResourceBarrier(1, &depthBarrier);

                     D3D12_VIEWPORT vp = {0, 0, (float)m_viewport->GetWidth(), (float)m_viewport->GetHeight(), 0, 1};
                     D3D12_RECT sr = {0, 0, (LONG)m_viewport->GetWidth(), (LONG)m_viewport->GetHeight()};
                     cmd.Get()->RSSetViewports(1, &vp);
                     cmd.Get()->RSSetScissorRects(1, &sr);

                     ID3D12DescriptorHeap *heaps[] = {m_context->DescriptorHeaps->GetHeap(
                         D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, HeapTag::EditorViewport)};
                     cmd.Get()->SetDescriptorHeaps(1, heaps);

                     cmd.Get()->OMSetRenderTargets(1, &sceneRTV, FALSE, &dsvHandle);

                     D3D12_GPU_VIRTUAL_ADDRESS passCBAddr = m_context->FrameResourceManager->GetPassCBAddress();
                     D3D12_GPU_VIRTUAL_ADDRESS lightCBAddr =
                         DX12Engine::World::LightManager::GetInstance().GetLightCBAddress();
                     D3D12_GPU_DESCRIPTOR_HANDLE matSRV = m_context->MaterialMgr->GetMaterialBufferSRV();
                     D3D12_GPU_DESCRIPTOR_HANDLE texHeapStart = m_context->DescriptorHeaps->GetPartitionGpuHandle(
                         DX12Engine::Resource::PartitionType::Texture, 0, HeapTag::EditorViewport);

                     // 公告牌专用 Texture2DArray 供给链尚未建立 → 传空句柄（渲染器只在非空时绑定；
                     // 着色器改为按材质 BaseColorTexIndex 采共享纹理堆，不依赖该槽位）
                     m_billboardRenderer->BeginFrame(cmd, passCBAddr, lightCBAddr, matSRV, texHeapStart,
                                                     D3D12_GPU_DESCRIPTOR_HANDLE{});

                     // ── 间接绘制（与不透明实体同链路：CS 三阶段紧缩后的命令 + 紧凑实例列表）──
                     auto &bbCulling = DX12Engine::CullingLayer::CullingLayer::GetInstance();
                     ID3D12Resource *drawCommandsRes = bbCulling.CurrentCtx().drawCommandsUAVRes;
                     const D3D12_GPU_VIRTUAL_ADDRESS bbCompactAddr = bbCulling.CurrentCtx().compactInstanceDataAddr;
                     const auto &bbCmds = m_billboardBuilder->GetCommands();

                     if (!bbCmds.empty() && drawCommandsRes && bbCompactAddr != 0) {
                         const uint64_t segOffset =
                             bbCulling.CurrentCtx().drawCommandsUAVAddr - drawCommandsRes->GetGPUVirtualAddress();
                         const uint64_t cmdByteOffset =
                             segOffset + static_cast<uint64_t>(m_billboardBuilder->GetGlobalCommandOffset()) *
                                             sizeof(DX12Engine::Renderer::OpaqueIndirectCommand);

                         auto bIn = CD3DX12_RESOURCE_BARRIER::Transition(drawCommandsRes,
                                                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                                         D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                         cmd.Get()->ResourceBarrier(1, &bIn);

                         m_billboardRenderer->DrawBillboardIndirect(
                             cmd, drawCommandsRes, cmdByteOffset, static_cast<uint32_t>(bbCmds.size()), bbCompactAddr);

                         auto bOut = CD3DX12_RESOURCE_BARRIER::Transition(drawCommandsRes,
                                                                          D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                                                                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                         cmd.Get()->ResourceBarrier(1, &bOut);
                     } else {
                         static bool s_bbWarned = false;
                         if (!s_bbWarned && m_context->Logging) {
                             s_bbWarned = true;
                             m_context->Logging->Warn(
                                 "[BillboardRender] 跳过间接绘制：cmds={} cmdRes={} compact=0x{:X}", bbCmds.size(),
                                 reinterpret_cast<uintptr_t>(drawCommandsRes), bbCompactAddr);
                         }
                     }

                     // 出口屏障（对称恢复）
                     auto sceneBack = CD3DX12_RESOURCE_BARRIER::Transition(
                         sceneColorRes, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &sceneBack);
                     auto depthBack = CD3DX12_RESOURCE_BARRIER::Transition(depthRes, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                                           D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &depthBack);

                     cmd.Close();
                     m_context->FrameDriver->SubmitRenderCommand(RenderPhase::Billboard, cmdH);
                     uint64_t seq = m_context->GetNextSequence();
                     m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
                 },
             .phase = TaskPhase::Render,
             .threadType = ThreadType::Render,
             .priority = TaskPriority::Normal,
             .renderPhase = RenderPhase::Billboard,
             .alwaysRun = true});
    }

    // ── EditorAutoExposureSystem：自动曝光测量+适应（录在 RenderPhase::TAA，与 TAA 同阶段靠依赖排序）──
    // 2026-12-02 定案：不为"线性流程"单开渲染相位——同相位内用 SystemRegistry::AddDependency 保证顺序即可。
    // 关闭自动曝光时系统不注册；sceneColor 只作 SRV 读取，状态对称恢复（规则 10），
    // 命令池 Acquire/Release 配对（规则 26：所有早退都在 Acquire 之前）。
    SystemId autoExposureSystemId = 0;
    if (DX12Engine::World::AutoExposureManager::GetInstance().GetParams().enabled) {
        autoExposureSystemId = SystemRegistry::Register(
            {.name = "EditorAutoExposureSystem",
             .func =
                 [this](const MessageContext &) {
                     // 相位守卫（2026-12-05）：自动曝光录在 RenderPhase::TAA → 预览上下文不录
                     if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                         !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::TAA))
                         return;
                     auto &ae = DX12Engine::World::AutoExposureManager::GetInstance();
                     if (!ae.IsInitialized() || !m_viewport)
                         return;
                     ID3D12Resource *sceneColorRes = m_viewport->GetSceneColorResource();
                     const auto hdrSRV = m_viewport->GetSceneColorSRV();
                     if (!sceneColorRes || hdrSRV.ptr == 0)
                         return;

                     uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                     auto allocH = m_context->GetAllocatorHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                     auto alloc = m_context->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                     auto cmdH = m_context->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                     auto cmd = m_context->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                     // 入口：sceneColor COMMON → NON_PIXEL_SHADER_RESOURCE（计算着色器采样）
                     auto bIn = CD3DX12_RESOURCE_BARRIER::Transition(sceneColorRes, D3D12_RESOURCE_STATE_COMMON,
                                                                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                     cmd.Get()->ResourceBarrier(1, &bIn);

                     ae.Execute(cmd, hdrSRV, m_viewport->GetWidth(), m_viewport->GetHeight(), 0.0f);

                     // 出口对称恢复
                     auto bOut = CD3DX12_RESOURCE_BARRIER::Transition(
                         sceneColorRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &bOut);

                     cmd.Close();
                     m_context->FrameDriver->SubmitRenderCommand(RenderPhase::TAA, cmdH);
                     uint64_t seq = m_context->GetNextSequence();
                     m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
                 },
             .phase = TaskPhase::Render,
             .threadType = ThreadType::Render,
             .priority = TaskPriority::Normal,
             .renderPhase = RenderPhase::TAA,
             .alwaysRun = true});
    }

    // ── EditorBloomRenderSystem：HDR Bloom（录在 RenderPhase::LdrProcess，靠依赖声明排在 Tonemap 之前）──
    // 关闭 bloom 时系统不注册；sceneColor 仅作 SRV，UAV 链在 BloomManager 内部闭合，状态对称（规则 10）。
    SystemId bloomSystemId = 0;
    if (DX12Engine::World::BloomManager::GetInstance().GetParams().enabled) {
        bloomSystemId = SystemRegistry::Register(
            {.name = "EditorBloomRenderSystem",
             .func =
                 [this](const MessageContext &) {
                     // 相位守卫（2026-12-05）：Bloom 录在 RenderPhase::LdrProcess；
                     //   但 Bloom 与 Tonemap 同相，相位掩码分不开 → 另用上下文画像 bloomEnabled
                     //   （预览只要"延迟渲染 + LDR"，不需要泛光这类后处理）。
                     if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                         !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::LdrProcess) ||
                         !m_context->FrameDriver->IsBloomEnabled())
                         return;
                     auto &bloom = DX12Engine::World::BloomManager::GetInstance();
                     if (!bloom.IsInitialized() || !m_viewport) {
                         // 系统已注册但管理器/资源未就绪：只报一次，避免每帧刷屏
                         static bool s_warnedBloomNotReady = false;
                         if (!s_warnedBloomNotReady && m_context->Logging) {
                             s_warnedBloomNotReady = true;
                             m_context->Logging->Warn(
                                 "[BloomRender] 跳过：bloomInit={} viewport={}（本相位无 Dispatch 的原因）",
                                 bloom.IsInitialized(), m_viewport != nullptr);
                         }
                         return;
                     }
                     // 源：TAA 相位**启用**时才采样 **TAA 结果**（TAA 在平滑类后处理之前，避免模糊被累积进历史）；
                     //   相位被禁（如预览上下文）时 TAA 系统本帧不录制 → 历史图是陈旧的，必须退回 sceneColor。
                     ID3D12Resource *sceneColorRes = m_viewport->GetSceneColorResource();
                     D3D12_GPU_DESCRIPTOR_HANDLE hdrSRV = m_viewport->GetSceneColorSRV();
                     if (m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::TAA)) {
                         auto &taaMgrForBloom = Renderer::TaaManager::GetInstance();
                         if (taaMgrForBloom.IsInitialized()) {
                             if (ID3D12Resource *taaRes = taaMgrForBloom.GetResultResource()) {
                                 const auto taaSRV = taaMgrForBloom.GetResultSRV();
                                 if (taaSRV.ptr != 0) {
                                     sceneColorRes = taaRes;
                                     hdrSRV = taaSRV;
                                 }
                             }
                         }
                     }
                     if (!sceneColorRes || hdrSRV.ptr == 0)
                         return;

                     uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                     auto allocH = m_context->GetAllocatorHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                     auto alloc = m_context->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                     auto cmdH = m_context->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                     auto cmd = m_context->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                     // 入口：sceneColor COMMON → NON_PIXEL_SHADER_RESOURCE（CS 采样）
                     auto bIn = CD3DX12_RESOURCE_BARRIER::Transition(sceneColorRes, D3D12_RESOURCE_STATE_COMMON,
                                                                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                     cmd.Get()->ResourceBarrier(1, &bIn);

                     bloom.Execute(cmd, hdrSRV, m_viewport->GetWidth(), m_viewport->GetHeight());

                     auto bOut = CD3DX12_RESOURCE_BARRIER::Transition(
                         sceneColorRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &bOut);

                     cmd.Close();
                     m_context->FrameDriver->SubmitRenderCommand(RenderPhase::LdrProcess, cmdH);
                     uint64_t seq = m_context->GetNextSequence();
                     m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
                 },
             .phase = TaskPhase::Render,
             .threadType = ThreadType::Render,
             .priority = TaskPriority::Normal,
             .renderPhase = RenderPhase::LdrProcess,
             .alwaysRun = true});
    }

    // ── EditorTaaRenderSystem：TAA resolve（录在独立相位 RenderPhase::TAA；其后的 LDR 处理阶段可并行）──
    SystemId taaSystemId = 0;
    {
        taaSystemId = SystemRegistry::Register(
            {.name = "EditorTaaRenderSystem",
             .func =
                 [this](const MessageContext &) {
                     // 相位守卫（2026-12-05）：TAA resolve 录在 RenderPhase::TAA → 预览上下文不录
                     if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                         !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::TAA))
                         return;
                     auto &taa = Renderer::TaaManager::GetInstance();
                     if (!taa.IsInitialized() || !m_viewport || !m_context->CameraMgr)
                         return;
                     ID3D12Resource *sceneColorRes = m_viewport->GetSceneColorResource();
                     ID3D12Resource *depthRes = m_viewport->GetDepthResource();
                     // P2：法线失配剔除需要 G-buffer 世界法线（GBufferSlot::Normal = 1）
                     ID3D12Resource *normalRes = m_viewport->GetGBufferResource(1);
                     // 契约规则⑤：材质（粗糙度）判断反光像素 + SSR 命中掩码
                     ID3D12Resource *materialRes = m_viewport->GetGBufferResource(2);
                     // P3：速度缓冲（GBufferSlot::Velocity = 5）
                     ID3D12Resource *velocityRes = m_viewport->GetGBufferResource(5);
                     auto &ssrMgrForTaa = Renderer::SsrManager::GetInstance();
                     ID3D12Resource *ssrMaskRes = ssrMgrForTaa.GetReflectionResource();
                     const auto colorSRV = m_viewport->GetSceneColorSRV();
                     const auto depthSRV = m_viewport->GetDepthSRV();
                     const auto normalSRV = m_viewport->GetGBufferSRV(1);
                     const auto materialSRV = m_viewport->GetGBufferSRV(2);
                     const auto velocitySRV = m_viewport->GetGBufferSRV(5);
                     const auto ssrMaskSRV = ssrMgrForTaa.GetReflectionSRV();
                     if (!sceneColorRes || !depthRes || !normalRes || !materialRes || !velocityRes || !ssrMaskRes ||
                         colorSRV.ptr == 0 || depthSRV.ptr == 0 || normalSRV.ptr == 0 || materialSRV.ptr == 0 ||
                         velocitySRV.ptr == 0 || ssrMaskSRV.ptr == 0)
                         return;

                     // 重投影用**未抖动**矩阵；jitter 从 NDC 转 UV（y 翻转）
                     const auto &cam = m_context->CameraMgr->GetMainCamera();
                     const DirectX::XMMATRIX invUnjit = DirectX::XMMatrixInverse(nullptr, cam.ViewProjUnjittered);
                     DirectX::XMFLOAT4X4 invM{}, prevM{};
                     DirectX::XMStoreFloat4x4(&invM, invUnjit);
                     DirectX::XMStoreFloat4x4(&prevM, cam.PrevViewProjUnjittered);
                     const float jU = cam.JitterX * 0.5f;
                     const float jV = -cam.JitterY * 0.5f;
                     const float pjU = cam.PrevJitterX * 0.5f;
                     const float pjV = -cam.PrevJitterY * 0.5f;

                     uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                     auto allocH = m_context->GetAllocatorHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                     auto alloc = m_context->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                     auto cmdH = m_context->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                     auto cmd = m_context->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                     // 入口：sceneColor / depth / normal → NON_PIXEL_SHADER_RESOURCE（CS 采样）
                     auto bInColor = CD3DX12_RESOURCE_BARRIER::Transition(
                         sceneColorRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                     cmd.Get()->ResourceBarrier(1, &bInColor);
                     auto bInDepth = CD3DX12_RESOURCE_BARRIER::Transition(
                         depthRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                     cmd.Get()->ResourceBarrier(1, &bInDepth);
                     auto bInNormal = CD3DX12_RESOURCE_BARRIER::Transition(
                         normalRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                     cmd.Get()->ResourceBarrier(1, &bInNormal);
                     auto bInMaterial = CD3DX12_RESOURCE_BARRIER::Transition(
                         materialRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                     cmd.Get()->ResourceBarrier(1, &bInMaterial);
                     auto bInVelocity = CD3DX12_RESOURCE_BARRIER::Transition(
                         velocityRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                     cmd.Get()->ResourceBarrier(1, &bInVelocity);
                     auto bInSsrMask = CD3DX12_RESOURCE_BARRIER::Transition(
                         ssrMaskRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                     cmd.Get()->ResourceBarrier(1, &bInSsrMask);

                     taa.Execute(cmd, colorSRV, depthSRV, normalSRV, materialSRV, ssrMaskSRV, velocitySRV,
                                 m_viewport->GetWidth(), m_viewport->GetHeight(), &invM.m[0][0], &prevM.m[0][0], jU, jV,
                                 pjU, pjV, false);

                     // 出口对称恢复（规则 10）
                     auto bOutVelocity = CD3DX12_RESOURCE_BARRIER::Transition(
                         velocityRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &bOutVelocity);
                     auto bOutSsrMask = CD3DX12_RESOURCE_BARRIER::Transition(
                         ssrMaskRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &bOutSsrMask);
                     auto bOutMaterial = CD3DX12_RESOURCE_BARRIER::Transition(
                         materialRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &bOutMaterial);
                     auto bOutNormal = CD3DX12_RESOURCE_BARRIER::Transition(
                         normalRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &bOutNormal);
                     auto bOutDepth = CD3DX12_RESOURCE_BARRIER::Transition(
                         depthRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &bOutDepth);
                     auto bOutColor = CD3DX12_RESOURCE_BARRIER::Transition(
                         sceneColorRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &bOutColor);

                     cmd.Close();
                     m_context->FrameDriver->SubmitRenderCommand(RenderPhase::TAA, cmdH);
                     uint64_t seq = m_context->GetNextSequence();
                     m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
                 },
             .phase = TaskPhase::Render,
             .threadType = ThreadType::Render,
             .priority = TaskPriority::Normal,
             .renderPhase = RenderPhase::TAA,
             .alwaysRun = true});
    }

    // ── EditorTonemapRenderSystem：HDR → LDR 色调映射（RenderPhase::LdrProcess，2026-12-02）──
    // HDR 已锁死：本段恒执行（早退条件只剩 renderer/viewport 未就绪，且都在 Acquire 之前，规则 26）；
    // 资源状态严格对称：入口 COMMON→(PSR / RENDER_TARGET)，出口恢复 COMMON（规则 10）。
    if (m_tonemapRenderer) {
        SystemId tonemapSystemId = SystemRegistry::Register(
            {.name = "EditorTonemapRenderSystem",
             .func =
                 [this](const MessageContext &) {
                     // 相位守卫（2026-12-05）：Tonemap 录在 RenderPhase::LdrProcess
                     if (!m_context->FrameDriver || !m_context->FrameDriver->IsRenderPipelineActive() ||
                         !m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::LdrProcess))
                         return;
                     if (!m_tonemapRenderer || !m_viewport)
                         return;

                     ID3D12Resource *hdrRes = m_viewport->GetSceneColorResource();
                     ID3D12Resource *ldrRes = m_viewport->GetLdrOutputResource();
                     const auto ldrRTV = m_viewport->GetLdrOutputRTV();
                     auto hdrSRV = m_viewport->GetSceneColorSRV();

                     // t0 源：**TAA 相位启用**时采样 TAA 结果（历史 ping-pong 的当前块），否则采样原始 sceneColor。
                     //   2026-12-05 修复：此前只判 TaaManager 是否初始化（Editor 里是无条件 Initialize）→ 相位被禁
                     //   （预览上下文）时 TAA 系统本帧不录，t0 仍指向**陈旧的 TAA 历史图** → 画面停在旧帧。
                     auto &taaMgr = Renderer::TaaManager::GetInstance();
                     if (m_context->FrameDriver->IsRenderPhaseEnabled(RenderPhase::TAA) && taaMgr.IsInitialized()) {
                         if (ID3D12Resource *taaRes = taaMgr.GetResultResource()) {
                             const auto taaSRV = taaMgr.GetResultSRV();
                             if (taaSRV.ptr != 0) {
                                 hdrRes = taaRes;
                                 hdrSRV = taaSRV;
                             }
                         }
                     }
                     // 资源就绪检查全部在 Acquire 之前（API_Constraints.md 附录 §1）
                     if (!hdrRes || !ldrRes || ldrRTV.ptr == 0 || hdrSRV.ptr == 0)
                         return;

                     uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                     auto allocH = m_context->GetAllocatorHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                     auto alloc = m_context->GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                     auto cmdH = m_context->AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                     auto cmd = m_context->GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                     // 入口：sceneColor → PSR（作为 t0 采样）、LDR → RENDER_TARGET
                     auto bInHdr = CD3DX12_RESOURCE_BARRIER::Transition(hdrRes, D3D12_RESOURCE_STATE_COMMON,
                                                                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                     cmd.Get()->ResourceBarrier(1, &bInHdr);
                     auto bInLdr = CD3DX12_RESOURCE_BARRIER::Transition(ldrRes, D3D12_RESOURCE_STATE_COMMON,
                                                                        D3D12_RESOURCE_STATE_RENDER_TARGET);
                     cmd.Get()->ResourceBarrier(1, &bInLdr);

                     // 自动曝光的适应结果作为 t1 传入；关闭时用 hdrSRV 占位（着色器不会采样）
                     auto &aeMgr = DX12Engine::World::AutoExposureManager::GetInstance();
                     D3D12_GPU_DESCRIPTOR_HANDLE adaptSRV = hdrSRV;
                     ID3D12Resource *adaptRes = nullptr;
                     if (aeMgr.GetParams().enabled && aeMgr.IsInitialized()) {
                         adaptSRV = aeMgr.GetAdaptedSRV();
                         adaptRes = aeMgr.GetAdaptedResource();
                         if (adaptRes) {
                             auto bInAdapt = CD3DX12_RESOURCE_BARRIER::Transition(
                                 adaptRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                             cmd.Get()->ResourceBarrier(1, &bInAdapt);
                         }
                     }

                     // Bloom 合成源（t2）：关闭时用 hdrSRV 占位（着色器不会采样）
                     auto &bloomMgr = DX12Engine::World::BloomManager::GetInstance();
                     D3D12_GPU_DESCRIPTOR_HANDLE bloomSRV = hdrSRV;
                     ID3D12Resource *bloomRes = nullptr;
                     if (bloomMgr.GetParams().enabled && bloomMgr.IsInitialized()) {
                         const auto srv = bloomMgr.GetBloomSRV();
                         bloomRes = bloomMgr.GetBloomResource();
                         if (srv.ptr != 0 && bloomRes) {
                             bloomSRV = srv;
                             auto bInBloom = CD3DX12_RESOURCE_BARRIER::Transition(
                                 bloomRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                             cmd.Get()->ResourceBarrier(1, &bInBloom);
                         } else {
                             bloomRes = nullptr; // 资源未就绪 → 不采样、不做屏障
                         }
                     }

                     m_tonemapRenderer->Render(cmd, hdrSRV, adaptSRV, bloomSRV, ldrRTV, m_viewport->GetWidth(),
                                               m_viewport->GetHeight(),
                                               DX12Engine::World::HdrManager::GetInstance().GetTonemapOperator());

                     if (bloomRes) {
                         auto bOutBloom = CD3DX12_RESOURCE_BARRIER::Transition(
                             bloomRes, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                         cmd.Get()->ResourceBarrier(1, &bOutBloom);
                     }

                     if (adaptRes) {
                         auto bOutAdapt = CD3DX12_RESOURCE_BARRIER::Transition(
                             adaptRes, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                         cmd.Get()->ResourceBarrier(1, &bOutAdapt);
                     }

                     // 出口对称恢复
                     auto bOutHdr = CD3DX12_RESOURCE_BARRIER::Transition(
                         hdrRes, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &bOutHdr);
                     auto bOutLdr = CD3DX12_RESOURCE_BARRIER::Transition(ldrRes, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                                         D3D12_RESOURCE_STATE_COMMON);
                     cmd.Get()->ResourceBarrier(1, &bOutLdr);

                     cmd.Close();
                     m_context->FrameDriver->SubmitRenderCommand(RenderPhase::LdrProcess, cmdH);
                     uint64_t seq = m_context->GetNextSequence();
                     m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);
                 },
             .phase = TaskPhase::Render,
             .threadType = ThreadType::Render,
             .priority = TaskPriority::Normal,
             .renderPhase = RenderPhase::LdrProcess,
             .alwaysRun = true});

        // 阶段拆分（2026-12-02）：TAA 独立成阶段，其后的 LDR 处理阶段内只剩 Bloom → Tonemap。
        //   · TAA 阶段内：AE 测量 → TAA resolve（本次依赖只在本阶段内排序）
        //   · LDR 处理阶段内：Bloom 采样 TAA 结果 → Tonemap 采样 Bloom(t2)/AE(t1)/TAA 结果(t0)
        //   · 跨阶段顺序由 FrameDriver 的相位执行顺序保证，不再需要跨阶段 AddDependency
        if (taaSystemId != 0 && autoExposureSystemId != 0)
            SystemRegistry::AddDependency(taaSystemId, autoExposureSystemId); // AE 先于 TAA（同属 TAA 阶段）
        if (bloomSystemId != 0 && tonemapSystemId != 0)
            SystemRegistry::AddDependency(tonemapSystemId, bloomSystemId); // Tonemap 依赖 Bloom（同属 LDR 阶段）
    }
}
