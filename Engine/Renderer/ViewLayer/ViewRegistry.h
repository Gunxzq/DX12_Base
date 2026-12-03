// ViewRegistry.h
#pragma once
// ========================================================================
// 多视口层（多视口管理器）— M1 骨架（2026-12-02）
//
// 定位：`HzbManager.h:46` 注释里那句"每帧由上层（知道视口/池的一层）解析后填表"的**实体化**。
//   它把原本散落三处的能力集中成一个归口：
//     · S7_ShadowCulling.md    → gViewMask + ViewFrustumData 每视口数组 + A1（每视口一次 dispatch）
//     · S5_HZBOcclusion.md     → hzbIndex / hzbMipCount 每视口元数据
//     · HzbChainModel.md       → sliceCount / depthSourceId（每视口吃哪个深度源）
//
// 职责边界（详见 Docs/architecture/culling/PerViewResources.md §〇）：
//   做：视口登记与身份（role / index / bit / HZB 链 / depthSource）、每视口资源租约、
//       每视口一次 dispatch 的调度、消费端查询（命令/紧凑地址、HZB 绑定）、每视口健康度日志。
//   不做：PSO/根签名（渲染器职责）、GPU 资源生命周期（GpuResourceManager/池职责）、
//         剔除算法（CullingLayer 职责）。
//
// M1 范围：只做**登记表 + 查询 API + 每视口资源描述**，执行仍走现有单次 dispatch
//   （`CullingLayer::Upload/DispatchCulling` 内部循环全部视口），因此**行为与现状逐字节一致**。
//   M2 起：每视口独立缓冲 + 每视口一次 dispatch；M3：删除共享段代码。
//
// 说明：本文件为 header-only（避免新增 cpp 牵动 CMake）；真源仍是
//   `CullingLayer::SetFrustum`（viewBit = 1u << key 的唯一分配点），本层只做登记与索引。
// ========================================================================

#include <array>
#include <cstdint>
#include <d3d12.h>

namespace DX12Engine::ViewLayer {

// ── M2 总开关（2026-12-02）──────────────────────────────────────────────
//   false = 现状：共享段（view0/view1 是同一资源的两段，viewCmdOff/compactViewAddr 手算偏移）
//   true  = 每视口独立缓冲：每个活跃视口各自 Allocate `DrawCommandsUAV_V{v}` /
//           `CompactInstanceData_V{v}`，逐视口 dispatch（`SetCullingViewIndex(v)`），
//           CS 走 `gCullingViewIndex` 分支（写 `[cmd]`/`[slot]`），消费端用本登记表地址。
//
// 启用前置（缺一不可）：
//   1) `frame_resource.json` 含 `DrawCommandsUAV_V{0,1}` / `CompactInstanceData_V{0,1}`（Editor 已加；
//      Game 端启用时需同样添加）；
//   2) 逐视口 dispatch 与**每视口模板拷贝**已接好（`CullingRenderer::BeginFrame` 现在只拷同一资源的多段）；
//   3) 消费端改为查询本登记表（删除手算偏移）。
// 过渡期内存：共享段与每视口条目会同时存在（约 +48MB），启用并删除共享段后回落。
// 2026-12-02 清理：`kPerViewResources` 开关已删除 —— **每视口独立资源是唯一路径**
//   （共享段代码已移除：无 v*B/v*N 分段索引、无多段模板拷贝、无共享
//    DrawCommandsUAV / CompactInstanceData 条目）。

// ── 阶段 B 开关（2026-12-02）：**启用阴影视口，验证多视口 GPU 剔除** ─────────────
//   true  = 阶段 B：两个视口各自 dispatch（各自独立缓冲），验收只看"命令发出且参数正常"，
//           阴影图是否生成/是否被采样都不要求（阴影采样已在光照侧强制关闭）。
//   false = 退回阶段 A：只调度 view0（单视口）。
inline constexpr bool kShadowViewEnabled = true;

// ── 视口角色 ──
enum class ViewRole : uint8_t {
    Main = 0, // 主视口（编辑器视口 / 游戏相机）
    Shadow,   // 方向光/点光/聚光阴影视口
    Ssr,      // 屏幕空间反射（预留：HZB 射线视口）
    Probe,    // 反射探针（预留）
    Count
};

/// 视口描述（登记时提供；相机/光源矩阵仍由 CullingLayer::SetFrustum 每帧刷新）
struct ViewDesc {
    ViewRole role = ViewRole::Main;
    uint32_t key = 0;                  // CullingLayer 的视锥槽位（0 = 主视口，1..N = 光源）
    uint32_t hzbChainId = 0xFFFFFFFFu; // 关联的 HZB 链（HzbManager），0xFFFFFFFF = 无
    uint32_t hzbSlice = 0xFFFFFFFFu;   // 该视口在 HZB 数组纹理中的 slice（= 视口索引）
    uint32_t depthSourceId = 0;        // 该视口吃哪个深度源（多视口区分，见 HzbManager.h:66）
    uint32_t lightIndex = 0xFFFFFFFFu; // 仅 Shadow 视口有效
    bool active = true;                // 未活跃视口：不分配、不调度、不消费
};

/// 每视口资源租约（M1 只做描述与登记；M2 由 FrameResourceManager 按视口条目填充）
struct ViewResources {
    D3D12_GPU_VIRTUAL_ADDRESS cmdAddr = 0;     // 本视口 DrawCommands 段
    D3D12_GPU_VIRTUAL_ADDRESS compactAddr = 0; // 本视口紧凑实例段
    uint32_t batchCount = 0;                   // 每视口命令数
    uint32_t instanceCount = 0;                // 每视口实例上限（紧凑段步长）
    uint32_t viewBit = 0;                      // 1u << viewIndex
    uint32_t ringSegment = 0;                  // 帧资源段号（诊断用）
};

// ── 多视口层 ──
class ViewRegistry {
public:
    /// 视口容量上限：与 SpatialHashGrid::kMaxCachedFrustums（1 主 + 8 光源）保持一致
    static constexpr uint32_t kMaxViews = 1 + 8;

    static ViewRegistry &GetInstance() {
        static ViewRegistry instance;
        return instance;
    }

    /// 登记视口，返回 viewIndex（越界返回 0xFFFFFFFF）。
    /// 约定：viewBit = 1u << viewIndex；viewIndex 由 key 决定（key 0 = 主视口、1..N = 光源），
    /// 与 SpatialHashGrid::SetFrustum 的 "f.viewBit = 1u << key" 严格同源。
    uint32_t RegisterView(const ViewDesc &desc) {
        if (desc.key >= kMaxViews)
            return 0xFFFFFFFFu;
        m_views[desc.key] = desc;
        m_views[desc.key].active = true;
        m_registered[desc.key] = true;
        return desc.key;
    }

    void UnregisterView(uint32_t viewIndex) {
        if (viewIndex >= kMaxViews)
            return;
        m_registered[viewIndex] = false;
        m_views[viewIndex] = ViewDesc{};
        m_resources[viewIndex] = ViewResources{};
    }

    void SetActive(uint32_t viewIndex, bool active) {
        if (viewIndex < kMaxViews && m_registered[viewIndex])
            m_views[viewIndex].active = active;
    }

    bool IsRegistered(uint32_t viewIndex) const { return viewIndex < kMaxViews && m_registered[viewIndex]; }
    bool IsActive(uint32_t viewIndex) const { return IsRegistered(viewIndex) && m_views[viewIndex].active; }

    const ViewDesc &GetDesc(uint32_t viewIndex) const {
        static const ViewDesc kEmpty{};
        return viewIndex < kMaxViews ? m_views[viewIndex] : kEmpty;
    }

    uint32_t GetViewBit(uint32_t viewIndex) const { return viewIndex < kMaxViews ? (1u << viewIndex) : 0u; }

    /// 活跃视口数（供 Upload/Dispatch 的 viewCount、HZB sliceCount 使用）
    uint32_t ActiveViewCount() const {
        uint32_t n = 0;
        for (uint32_t i = 0; i < kMaxViews; ++i)
            if (IsActive(i))
                ++n;
        return n;
    }

    // ── 每视口资源租约（M1：描述 + 存取；M2：BeginFrame 里由 FrameResourceManager 填充） ──
    void SetResources(uint32_t viewIndex, const ViewResources &res) {
        if (viewIndex < kMaxViews) {
            m_resources[viewIndex] = res;
            m_resources[viewIndex].viewBit = GetViewBit(viewIndex);
        }
    }
    const ViewResources &GetResources(uint32_t viewIndex) const {
        static const ViewResources kEmpty{};
        return viewIndex < kMaxViews ? m_resources[viewIndex] : kEmpty;
    }

    /// 清空登记表（场景切换 / Shutdown）
    void Clear() {
        m_views.fill(ViewDesc{});
        m_registered.fill(false);
        m_resources.fill(ViewResources{});
        m_writtenThisFrame.fill(false);
    }

    // ── 2026-12-02：本帧"输出已写入"标记 ──────────────────────────────
    //   背景：每视口缓冲由该视口的一次 dispatch 写入；若某视口本帧**没被调度**，
    //   而消费者仍按上一帧的地址去 ExecuteIndirect，就会读到模板/旧数据 → GPU 卡死。
    //   因此消费者必须先问 `WasFrameWritten(v)`，未写入就跳过绘制。
    void ResetFrameWritten() { m_writtenThisFrame.fill(false); }
    void MarkFrameWritten(uint32_t viewIndex) {
        if (viewIndex < kMaxViews)
            m_writtenThisFrame[viewIndex] = true;
    }
    bool WasFrameWritten(uint32_t viewIndex) const {
        return viewIndex < kMaxViews && m_writtenThisFrame[viewIndex];
    }

private:
    ViewRegistry() = default;

    std::array<ViewDesc, kMaxViews> m_views{};
    std::array<bool, kMaxViews> m_registered{};
    std::array<ViewResources, kMaxViews> m_resources{};
    std::array<bool, kMaxViews> m_writtenThisFrame{}; // 本帧该视口输出是否已写入（防消费者读未写入缓冲）
};

} // namespace DX12Engine::ViewLayer
