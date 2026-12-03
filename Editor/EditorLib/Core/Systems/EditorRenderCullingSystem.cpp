#include "Editor.h"
#include "EditorViewport.h"
#include "Event/MessageDispatcher.h"
#include "Framework/SystemRegistry.h"
#include "Logger/Logger.h"
#include "Renderer/CullingLayer/CullingLayer.h"
#include "Renderer/Effects/Hzb/HzbManager.h"
#include "Renderer/Effects/Fog/FogManager.h" // 雾的最大可见距离 → CullParams.maxViewDistance（阶段一截断）
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/Scene/LightManager/LightManager.h"
#include "Renderer/Pipeline/ShadowRenderer.h"                  // 阴影渲染器（间接绘制 ExecuteIndirect）
#include "Renderer/ViewLayer/ViewRegistry.h"                   // 多视口层（M2：每视口资源登记）
#include "Resource/Pool/DepthStencilPool.h"                    // 阴影图资源
#include "Scheduler/FrameDriver.h"
#include <DirectXMath.h>
#include <algorithm> // std::min/std::max（阴影盒 auto-fit 钳制）
#include <cmath>
#include <string>
#include <vector>

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;
using namespace DX12Engine::Scheduler;
using namespace DX12Engine::ECS;
using namespace DX12Engine::CullingLayer;

// 2026-12-02 阴影**保留间接绘制**（用户定案：不退回直绘）。
//   当前仍是"共用同一命令资源的不同段"的过渡形态（视口 0 = 主视口、视口 1 = 阴影视口），
//   已知风险见 §二十四与 `ShadowRender_Rollback_Snapshot_20261102.md:58-60`
//   （NumElements/段容量只按单视口 → 静默丢弃或越界 TDR；未扣 FirstElement → #345）。
//   正式方向：**独立视口独立资源**（每视口自己的命令缓冲/计数/紧凑列表），
//   设计见 `Docs/architecture/culling/PerViewResources.md`；落地后本开关的"段消费"分支将被替换。
//   守卫：间接分支仍要求 `cullCtx.viewCount > shadowViewIdx`，容量不足时拒绝执行而非越界读。
// 2026-12-02 清理：路径 A 开关 `kShadowUseIndirectDraw` 已删除——
//   共享段功能废弃后，**阴影只走间接绘制**（消费自己的 `_V1` 命令流），不再有直绘分支开关。

// 阶段 A/B 开关（是否启用阴影视口）统一放在 `ViewRegistry.h` 的 `kShadowViewEnabled`：
//   false = 只注册/调度 view0（先确保单视口可用）；true = 启用阴影视口（阶段 B，多视口非采样）。
// 两处（本文件调度循环 + EditorOctreeCullingSystem 注册处）必须用同一个值，故不在此重复定义。

void Editor::RegisterEditorCullingSystem() {    SystemRegistry::Register(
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
                 // 2026-12-02 M2 修复（首帧正常、后续空白的根因之一）：
                 //   CSMain 是 `for (v = 0; v < gViewCount; ++v)` 逐视口累积掩码。
                 //   若这里仍写 1，则只评估 gViewFrustums[0]，view1 的位永远不会被置上 →
                 //   **逐视口模式下 view1 分支过滤出 0 条 → 阴影视口输出为空**（渲染结果整个空）。
                 //   逐视口模式必须传真实视口数（至少 2，保证两个视锥都上传/都评估）。
                 // 视口数 = 实际活跃视口数（阶段 A 关闭阴影视口时 = 1）。
                 // 逐视口模式的下限取 1：强制 2 会让被关闭的视锥仍被评估/上传（浪费且易误导）。
                 // 视口数 = 实际活跃视口数（阶段 A 关闭阴影视口时 = 1）。
                 // 下限取 1：强制 2 会让被关闭的视锥仍被评估/上传（浪费且易误导）。
                 params.gViewCount =
                     (std::max)(1u, DX12Engine::ViewLayer::ViewRegistry::GetInstance().ActiveViewCount());
                 params.segmentCount = m_segmentCount;
                 params.batchCount = static_cast<uint32_t>(m_frameDrawCommands.size());
                 // 2026-12-03：雾的最大可见距离 → 阶段一对**主视口**做距离截断（0 = 禁用）。
                 //   与解析雾的 falloff 同源（FogManager），保证"雾吞掉多远，绘制列表就砍到多远"。
                 params.maxViewDistance = DX12Engine::Renderer::FogManager::GetInstance().GetMaxViewDistance();

                 // 2026-11-01：Upload 签名是 (params, CullDataCount, segmentCount, drawCommandsCount)，
                 // 此前漏传 params（构造完即丢弃）→ 退化成 3 实参调用。
                 // 诊断回读门控：告知剔除层"已完成围栏"，只有上一帧的回读拷贝确认完成才会 Map
                 culling.SetCompletedFence(m_context->GetCompletedFence());

                 {
                     // ── 2026-12-02：**逐视口 dispatch（唯一路径）** ──
                     //   每个活跃视口用自己的命令/紧凑缓冲（ViewRegistry 里已由 builder 填好地址），
                     //   CS 只评估本视口（`gCullingViewIndex`），写 [cmd]/[slot]，无 v*B/v*N 分段。
                     //   只有主视口做 HZB 遮挡（阴影视口无 HZB）。
                     auto &viewReg = DX12Engine::ViewLayer::ViewRegistry::GetInstance();
                     const uint32_t viewsToDispatch = viewReg.ActiveViewCount() > 0 ? viewReg.ActiveViewCount() : 1u;
                     for (uint32_t v = 0; v < viewsToDispatch; ++v) {
                         const auto &viewRes = viewReg.GetResources(v);
                         if (viewRes.cmdAddr == 0 || viewRes.compactAddr == 0) {
                             // 2026-12-02 修复：**不再静默跳过**。静默跳过会让消费者仍按上一帧地址
                             //   去 ExecuteIndirect 读未写入的缓冲（模板/旧数据）→ GPU 卡死。
                             static bool s_viewSkipWarned = false;
                             if (!s_viewSkipWarned && m_context->Logging) {
                                 s_viewSkipWarned = true;
                                 m_context->Logging->Error("[CullingLayer] 视口 {} 资源缺失（cmd=0x{:X} compact=0x{:X}）"
                                                           "→ 本帧跳过该视口（消费者将以 WasFrameWritten 判定不绘制）",
                                                           v, static_cast<unsigned long long>(viewRes.cmdAddr),
                                                           static_cast<unsigned long long>(viewRes.compactAddr));
                             }
                             continue;
                         }

                         culling.SetCullingViewIndex(v);
                         culling.SetDrawCommandsUAVAddr(viewRes.cmdAddr);
                         culling.SetCompactInstanceDataAddr(viewRes.compactAddr);
                         culling.Upload(params, static_cast<uint32_t>(m_frameCullData.size()), m_segmentCount,
                                        static_cast<uint32_t>(m_frameDrawCommands.size()));
                         culling.DispatchCulling(cmd, v == 0 ? hzbSRV : D3D12_GPU_DESCRIPTOR_HANDLE{},
                                                 v == 0 ? hzbRes : nullptr);
                         viewReg.MarkFrameWritten(v); // 本帧该视口输出已写入
                     }
                     culling.SetCullingViewIndex(0xFFFFFFFFu); // 恢复默认（共享段语义），避免污染后续/下一帧

                     // ── 2026-12-02 M2 修复（材质/实例错配根因）──
                     //   `Upload()` 每次都覆盖 `m_currentCtx`，逐视口循环结束后它指向**最后一个视口（view1）**；
                     //   而 opaque / billboard / water 等消费者读 `CurrentCtx()` 取命令流与紧凑列表地址，
                     //   于是"用阴影视口的命令/实例去画主视口"→ 实例与命令对不上（材质错乱、网格尚可）。
                     //   这里把上下文输出指回**主视口（view0）**，与共享段模式的语义对齐。
                     // 逐视口循环后 `m_currentCtx` 停在最后一个视口 → 复位到主视口快照。
                     // （"per-view 上下文"落地后不再需要手工改 3 个字段；`OverrideContextOutput` 保留备用）
                     culling.SetCurrentContextToView(0);

                 }

                 // 2026-12-02 清理：原先"从共享段基址推算每视口地址"的登记块已删除——
                 //   每视口地址统一由 builder 写入 ViewRegistry（ViewResources），不再有共享段推导。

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
                     // 2026-12-02 间接模式（路径 A）下 **跳过**：它与主视口 dispatch 共用
                     //   gGroupCounts/gDrawCommands，会把命令流改写成"阴影剔除结果"，而不透明渲染器
                     //   随后消费同一份命令流 → 画面内容错误。要两者共存必须做 S7 的 Step 2（按视口分段）。
                     for (uint32_t li = 0; false && li < frustumCount; ++li) { // 2026-12-02 废弃：逐光源直绘路径（共享段时代）不再使用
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

    // ── EditorShadowDirectDiagSystem（2026-12-02）：阴影**直绘诊断** ──
    // 目的：绕过 GPU 剔除（三阶段 CS + gShadowAppend 间接索引），改用传统非间接绘制参数直绘少量
    //       物体到阴影图，用来判定"阴影异常"到底来自剔除链路，还是阴影图本身（矩阵/深度/bias/采样）。
    // 路径：ShadowRenderer::BeginOffscreen 绑的是 m_pso（DirShadowVS：gInstanceData[SV_InstanceID].World）
    //       → 逐物体 DrawInstanced（slot2 = 本系统自建的实例缓冲段）
    //       → EndOffscreen；**不绑** t13 gShadowAppend，**不绑** b4 CullParamsL2c。
    // 读数方式：
    //   · 直绘正常、间接模式异常 → 问题在剔除/间接参数；
    //   · 直绘也异常 → 问题在阴影图本身（矩阵/深度约定/PSO/采样）。
    // 切回间接模式：把 kShadowDirectDiagEnabled 置 false，并恢复下方被注释的 EditorShadowRenderSystem。
    {
        // 2026-12-02 用户定案：**恢复阴影图生成**用于验证（阴影采样仍关闭，只看阴影图是否正确生成）。
        constexpr bool kShadowDirectDiagEnabled = true;
        // 2026-12-03 直绘验证模式（用户要求"暂时不走间接绘制，先验证阴影图生成本身"）：
        // 2026-12-03 清理（用户定案）：**移除直绘路径及其开关**。
        //   阴影固定走"间接绘制 + 光源视口(view1)"这一条路径；此前的
        //   `kShadowUseDirectDraw` / `kShadowUseMainViewCommands` / `kMaxDiagObjects` 一并删除。
        //   根因已定位在着色器（`gStartInstance` 未真正绑定 b5，见 BugFix §二十一）。
        SystemRegistry::Register(
            {.name = "EditorShadowDirectDiagSystem",
             .func =
                 [this](const MessageContext &) {
                     if (!kShadowDirectDiagEnabled || !m_shadowRenderer || !m_context || !m_context->DeviceContext)
                         return;
                     auto &lightMgr = LightManager::GetInstance();

                     // 1) 存在"投射阴影"的方向光才需要阴影图
                     bool hasDirShadow = false;
                     const uint32_t dirCount = lightMgr.GetLightCount(LightType::Directional);
                     for (uint32_t di = 0; di < dirCount; ++di) {
                         const auto *l = lightMgr.GetLight(LightType::Directional, di);
                         if (l && l->CastShadow > 0.5f) {
                             hasDirShadow = true;
                             break;
                         }
                     }
                     if (!hasDirShadow)
                         return;

                     // 2) **确保光照侧采样**（2026-12-02 修复"没有观察到阴影图采样"）
                     //    光照着色器的采样条件是 `light.CastShadow > 0.5 && gHasShadow > 0.5`
                     //    （lighting.hlsl:115）。此前 SetHasShadow(true) 放在本函数**末尾**，
                     //    而中间有多处 early-return（无 LODSystem / 场景 registry 为空 / 阴影图未就绪 /
                     //    方向光无投影标记……）——任何一条命中，gHasShadow 就永远停在 0，
                     //    光照 Pass 看都不看阴影图，表现就是"采样没发生"。
                     //    现在只要存在投射阴影的方向光就先点亮开关（SetHasShadow 内部等值早退、置 dirty，
                     //    下一帧 RebuildLightConstants 写入 LightConstants.Pad[0] = 1）。
                     // 2026-12-02 恢复采样：`gHasShadow` 的**唯一判定点**移到光照 Pass
                     //   （EditorRenderPipelineSystems 里按 `GetShadowDataSRV/GetShadowMapSRV` 是否有效判定），
                     //   此处不再强制置 false —— 否则会与可用性判定互相覆盖，导致"有时采样、有时不采样"。
                     //   本系统只负责让阴影图**生成**（下面 BeginOffscreen/ExecuteIndirect）。
                     {
                         static bool s_samplingLogged = false;
                         if (!s_samplingLogged && m_context->Logging) {
                             s_samplingLogged = true;
                             m_context->Logging->Info(
                                 "[ShadowDirectDiag] 光照侧阴影采样已开启（gHasShadow=1，lighting.hlsl 将采样 "
                                 "gShadowMaps）；若画面仍无阴影，检查 light.CastShadow 与 gShadowParams 上传");
                         }
                     }
                     if (!m_context->SceneMgr || !m_context->LODSystem)
                         return;
                     auto *registry = m_context->SceneMgr->GetRegistry();
                     if (!registry)
                         return;

                     // 2) 阴影图（首次 2048，对齐 Game 端先例）
                     if (!lightMgr.HasShadow(LightType::Directional))
                         lightMgr.CreateShadowMapForDirectionalLight(0, 2048u, m_context->GetNextFence());
                     const auto &shadowRes = lightMgr.GetDirShadowResource();
                     ID3D12Resource *depthTexture = DepthStencilPool::GetInstance().GetResource(shadowRes.handle);
                     if (!depthTexture || !shadowRes.isValid || shadowRes.cbvAddress == 0)
                         return;

                     // ── 2026-12-03：阴影盒改为**跟随主相机 + 紧凑尺寸**（参考大型引擎紧凑单级联）──
                     // 起因：此前 auto-fit 把盒收紧到"场景实体范围"，City 下被钳到 300 →
                     //       盒 600×600 摊在 2048² 上 texel≈0.29 世界单位 → 阴影必糊，且覆盖几乎整张地图。
                     // 做法（对齐 UE CSM cascade0 / Unity 主光阴影）：盒中心 = 主相机位置（光空间 texel 对齐），
                     //       半宽 = kEditorShadowHalfRange（默认 60 → texel≈0.059），只覆盖相机附近；
                     //       同时 ClearShadowCenter() 释放固定中心，让 LightManager 走跟随分支。
                     // 代价：盒外投射体不再投影（标准单级联限制）；盒边缘由 ShadowSampling 的 2 texel 淡出收口。
                     {
                         constexpr float kEditorShadowHalfRange = 60.0f;
                         lightMgr.ClearShadowCenter();
                         lightMgr.SetShadowFollowCamera(true);
                         lightMgr.SetShadowDistance(kEditorShadowHalfRange);

                         static bool s_fitLogged = false;
                         if (!s_fitLogged && m_context->Logging) {
                             s_fitLogged = true;
                             const float texel = (2.0f * kEditorShadowHalfRange) /
                                                 static_cast<float>(shadowRes.resolution);
                             m_context->Logging->Info(
                                 "[ShadowFit] 阴影盒跟随相机: halfRange={:.1f} → texel={:.4f} 世界单位"
                                 "（原 auto-fit 场景范围最大 300 → 0.29）",
                                 kEditorShadowHalfRange, texel);
                         }
                     }

                     // 5) DSV（规则 17：编辑器多堆模式必须显式 HeapTag）
                     D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = m_context->DescriptorHeaps->GetCpuHandle(
                         PartitionType::Dsv, shadowRes.dsvSlot, HeapTag::EditorViewport);
                     if (dsvHandle.ptr == 0)
                         return;

                     // 6) 命令列表（规则 26：所有 early-return 必须在 Acquire 之前）
                     auto &cmdMgr = m_context->DeviceContext->GetCommandManager();
                     uint64_t fence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
                     auto allocH = cmdMgr.AcquireAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(fence);
                     auto *alloc = cmdMgr.GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH);
                     auto cmdH = cmdMgr.AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
                     auto cmd = cmdMgr.GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdH);

                     // 7) 对称屏障（规则 10）：COMMON → DEPTH_WRITE → 清图/直绘 → 回 COMMON
                     D3D12_RESOURCE_BARRIER bIn = {};
                     bIn.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                     bIn.Transition.pResource = depthTexture;
                     bIn.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                     bIn.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                     bIn.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
                     cmd.Get()->ResourceBarrier(1, &bIn);

                     // 2026-12-03 清理（用户定案）：直绘路径与相关开关已删除 → **间接绘制为唯一路径**。
                     //   PSO 固定 m_indirectPSO（DirShadowVS_Indirect 用 b5 gStartInstance + SV_InstanceID）。
                     m_shadowRenderer->SetUseIndirectPipeline(true);
                     m_shadowRenderer->BeginOffscreen(cmd, shadowRes.cbvAddress, dsvHandle, shadowRes.resolution,
                                                      shadowRes.resolution);
                     {
                         // ── 间接路径（路径 A：消费主视口的 56B 命令流 + 紧凑实例列表）──
                         // 命令由剔除三阶段产出（OpaqueIndirectCommand 56B：VBV/IBV/CONSTANT→b5/DRAW_INDEXED），
                         // 阴影签名已与之对齐；此处只做 t12 绑定 + 资源状态转换 + ExecuteIndirect。
                         auto &cullingInst = DX12Engine::CullingLayer::CullingLayer::GetInstance();
                         auto &cullCtx = cullingInst.CurrentCtx();
                         // ── 2026-12-02 M2-4：阴影消费端 ──
                         //   共享段模式（默认）：阴影取同一资源内的 **view1 段**（手算 viewCmdOff / compactViewAddr）；
                         //   每视口独立模式（kPerViewResources）：每视口有各自的 `_V0` / `_V1`，
                         //   地址由 ViewRegistry 提供，段内偏移为 0。
                         // 2026-12-03 清理：阴影固定消费**光源视口(view1)** 自己的命令流与紧凑列表。
                         const uint32_t shadowViewIdx = 1u;
                         const D3D12_GPU_VIRTUAL_ADDRESS compactAddr = cullCtx.compactInstanceDataAddr; // 诊断对照用
                         ID3D12Resource *shadowCmdRes = cullCtx.drawCommandsUAVRes;
                         D3D12_GPU_VIRTUAL_ADDRESS shadowCmdAddr = cullCtx.drawCommandsUAVAddr;
                         D3D12_GPU_VIRTUAL_ADDRESS compactViewAddr = cullCtx.compactInstanceDataAddr;
                         uint64_t viewCmdOff = 0;

                         // 2026-12-02 清理：唯一路径 = 每视口独立资源 → 段内偏移 0。
                         {
                             const auto &shadowViewRes =
                                 DX12Engine::ViewLayer::ViewRegistry::GetInstance().GetResources(shadowViewIdx);
                             shadowCmdRes =
                                 m_context->FrameResourceManager->GetBufferResource("DrawCommandsUAV_V1");
                             shadowCmdAddr = shadowViewRes.cmdAddr;
                             compactViewAddr = shadowViewRes.compactAddr;
                             viewCmdOff = 0;
                         }

                         // 2026-12-02 稳定性加固（长跑崩溃 / RenderDoc 抓帧失败排查）：
                         //   ExecuteIndirect 会按 56B 步长逐条读取命令，若 cmdCount 超出【本帧命令段容量】
                         //   或 segOff+cmdCount×56 越出资源范围，就会读到段外内存——其中的 VB/IB 地址是垃圾
                         //   → GPU 页错误 → DEVICE_REMOVED / 长跑崩溃，且抓帧时不稳。
                         //   因此：①按段容量钳制 cmdCount；②校验 8B 对齐与资源内越界；③日志带容量值。
                         const uint32_t segCapacity = cullCtx.drawCommandsCount;
                         // 2026-12-03：阴影消费**自己构建器产出的段**（ShadowRenderItemBuilder）——
                         //   命令区间 = [段表[idx-1], 段表[idx])；不再吃不透明构建器的材质子网格切段。
                         //   （历史：2026-08-15 曾因"阴影按主视口子网格区间绘制"导致屋顶/本体阴影割裂，
                         //     见 Docs/bugs/BugFix_ShadowMap_SubMeshSplit_StaticArgs.md）
                         uint32_t cmdStart = 0;
                         uint32_t cmdWanted = 0;
                         if (m_shadowSegmentIndex < m_frameBatchSegTable.size()) {
                             cmdStart = (m_shadowSegmentIndex > 0) ? m_frameBatchSegTable[m_shadowSegmentIndex - 1]
                                                                   : 0u;
                             cmdWanted = m_frameBatchSegTable[m_shadowSegmentIndex] - cmdStart;
                         }
                         const uint32_t cmdCount =
                             (segCapacity > 0 && cmdWanted > segCapacity) ? segCapacity : cmdWanted;
                         const uint64_t segOff = (shadowCmdRes && shadowCmdAddr != 0)
                                                     ? (shadowCmdAddr - shadowCmdRes->GetGPUVirtualAddress())
                                                     : 0;
                         const uint64_t segBytes = static_cast<uint64_t>(cmdCount) * sizeof(OpaqueIndirectCommand);
                         // 段内命令起始偏移：阴影段的命令不是从段首开始，而是 [cmdStart, cmdStart+cmdCount)
                         const uint64_t cmdStartBytes =
                             static_cast<uint64_t>(cmdStart) * sizeof(OpaqueIndirectCommand);
                         const uint64_t resBytes = shadowCmdRes ? shadowCmdRes->GetDesc().Width : 0;
                         const bool segAligned = ((segOff + viewCmdOff + cmdStartBytes) % 8u) == 0;
                         const bool segInRange =
                             shadowCmdRes && (segOff + viewCmdOff + cmdStartBytes + segBytes) <= resBytes;
                         if (!segAligned || !segInRange) {
                             static bool s_segWarned = false;
                             if (!s_segWarned && m_context->Logging) {
                                 s_segWarned = true;
                                 m_context->Logging->Error(
                                     "[ShadowDirectDiag] 间接绘制段越界/未对齐 → 跳过：segOff={} align8={} cmdCount={} "
                                     "segBytes={} resBytes={} segCapacity={} wanted={}",
                                     segOff, segAligned ? 1 : 0, cmdCount, segBytes, resBytes, segCapacity, cmdWanted);
                             }
                         }
                         // 守卫（2026-12-02 M2-4 模式感知）：
                         //   共享段模式 → 要求 `viewCount > 1`（view1 段必须存在）；
                         //   每视口独立模式 → 阴影有自己的资源，不再依赖共享段数目。
                         // 2026-12-02 清理：唯一路径 = 每视口独立资源 → 只要本帧写过该视口就绘制。
                         if (shadowCmdRes && compactViewAddr != 0 && cmdCount > 0 && segAligned && segInRange &&
                             DX12Engine::ViewLayer::ViewRegistry::GetInstance().WasFrameWritten(shadowViewIdx)) {
                             // t12,space1（阴影根签名 slot 2）= 紧凑实例列表段地址；绑 0 会让 GPU 读地址 0
                             cmd.Get()->SetGraphicsRootShaderResourceView(2, compactViewAddr);
                             D3D12_RESOURCE_BARRIER bIArgs = {};
                             bIArgs.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                             bIArgs.Transition.pResource = shadowCmdRes;
                             bIArgs.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                             bIArgs.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                             bIArgs.Transition.StateAfter = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
                             cmd.Get()->ResourceBarrier(1, &bIArgs);
                             m_shadowRenderer->DrawInstancedGBufferIndirect(cmd, shadowCmdRes,
                                                                           segOff + viewCmdOff + cmdStartBytes,
                                                                           cmdCount);
                             D3D12_RESOURCE_BARRIER bIArgsBack = {};
                             bIArgsBack.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                             bIArgsBack.Transition.pResource = shadowCmdRes;
                             bIArgsBack.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                             bIArgsBack.Transition.StateBefore = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
                             bIArgsBack.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                             cmd.Get()->ResourceBarrier(1, &bIArgsBack);

                             static bool s_indirectLogged = false;
                             if (!s_indirectLogged && m_context->Logging) {
                                 s_indirectLogged = true;
                                 m_context->Logging->Info(
                                     "[ShadowDirectDiag] 间接模式：ExecuteIndirect cmds={} segOff={} viewCmdOff={} "
                                     "compact=0x{:X} | 命令流来源 view={}（{}）",
                                     cmdCount, segOff, viewCmdOff,
                                     static_cast<unsigned long long>(compactViewAddr), shadowViewIdx, "光源视口 V1");
                             }
                         } else {
                             static bool s_indirectWarned = false;
                             if (!s_indirectWarned && m_context->Logging) {
                                 s_indirectWarned = true;
                                 m_context->Logging->Error(
                                     "[ShadowDirectDiag] 间接模式跳过绘制：cmdsRes={} compactAddr=0x{:X} cmdCount={}",
                                     shadowCmdRes != nullptr ? 1 : 0,
                                     static_cast<unsigned long long>(compactViewAddr), cmdCount);
                             }
                         }
                     }
                     // 2026-12-03 清理：直绘路径（逐物体 DrawInstanced）及其 CPU 侧实例缓冲
                     //   （objs 收集 / s_instBuf 每帧 Map+填充）已**全部删除**；间接绘制为唯一路径。
                     m_shadowRenderer->EndOffscreen(cmd);
                     m_shadowRenderer->SetUseIndirectPipeline(false);

                     D3D12_RESOURCE_BARRIER bOut = {};
                     bOut.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                     bOut.Transition.pResource = depthTexture;
                     bOut.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                     bOut.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
                     bOut.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                     cmd.Get()->ResourceBarrier(1, &bOut);

                     cmd.Close();
                     m_context->FrameDriver->SubmitRenderCommand(RenderPhase::PrePass, cmdH);
                     uint64_t seq = m_context->GetNextSequence();
                     m_context->ReleaseAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocH, seq);

                     // 8) 光照侧阴影采样开关已在本函数**开头**统一打开（见步骤 2 的注释：
                     //    必须早于所有 early-return，否则 gHasShadow 可能永远为 0 → 光照不采样）。
                 },
             .phase = TaskPhase::Render,
             .threadType = ThreadType::Render,
             .priority = TaskPriority::Normal,
             .renderPhase = RenderPhase::PrePass,
             .alwaysRun = true});
    }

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
