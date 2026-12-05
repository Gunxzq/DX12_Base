#pragma once
#include "RenderPhase.h"
#include <cstdint>

namespace DX12Engine::Scheduler {

// ============================================================================
// RenderContext — 渲染上下文（2026-12-03 定案）
//
// 用户口径：**"system 条件"不是开关 system 本身，而是上下文决定「剔除」与「各类 PASS」是否开启**。
//   例：预览上下文只需要**延迟渲染**（G-buffer → Lighting）+ **LDR 后处理**，
//   阴影/SSAO/SSR/透明/TAA/FSR/GPU 剔除等全部不需要。
//
// 用法：FrameDriver::SetRenderContext(ctx) → 内部换算成 profile；
//       ExecuteRenderPhase() 用 passMask 过滤；剔除系统读 cullingEnabled。
// 默认 EditorScene/Game = 全开（行为与改造前完全一致，零回归风险）。
// ============================================================================

enum class RenderContext : uint8_t {
    EditorScene = 0, ///< 编辑器主场景（默认：全 PASS + 剔除）
    Preview = 1,     ///< 资产/角色预览（只延迟渲染 + LDR，无剔除、无阴影）
    Game = 2,        ///< 游戏运行（同 EditorScene：全开）
    Idle = 3,        ///< **没有打开任何文档**：主视口管线整体不运行（0 PASS、无剔除、无阴影）
};

inline uint32_t RenderPhaseBit(RenderPhase phase) {
    return 1u << static_cast<uint32_t>(phase);
}

/// 上下文对应的渲染能力画像
struct RenderContextProfile {
    uint32_t passMask = 0xFFFFFFFFu; ///< 允许执行的 RenderPhase 位掩码
    bool cullingEnabled = true;      ///< 是否执行剔除（GPU 剔除 dispatch / 空间索引粗筛）
    bool shadowsEnabled = true;      ///< 是否执行阴影 pass（派生渲染项）
    // Bloom 与 Tonemap **同在 RenderPhase::LdrProcess**（见 RenderPhase.h 的相位定义），
    //   相位掩码分不开两者，因此单独一个画像开关：预览只要"延迟渲染 + LDR(Tonemap)"即 true→false。
    bool bloomEnabled = true;        ///< 是否执行 Bloom（LdrProcess 阶段内的泛光）

    bool Allows(RenderPhase phase) const { return (passMask & RenderPhaseBit(phase)) != 0u; }
};

inline RenderContextProfile GetRenderContextProfile(RenderContext ctx) {    RenderContextProfile p;
    switch (ctx) {
    case RenderContext::Idle: {
        // 没有打开任何文档（2026-12-03 用户定案）：**主视口管线不运行**，但编辑器外壳必须还在。
        //   - DerivedCollect：EditorMainClearSystem 在这里清交换链 backbuffer + depth（不清会残留上一帧）
        //   - UI：ImGui 在这里提交（DebugUIManager）—— 漏掉它整个编辑器界面都不渲染
        //   其余 PASS（PrePass/Opaque/Lighting/PostProcess/LdrProcess/Transparent…）一律不跑。
        p.passMask = RenderPhaseBit(RenderPhase::DerivedCollect) | RenderPhaseBit(RenderPhase::UI);
        p.cullingEnabled = false;
        p.shadowsEnabled = false;
        p.bloomEnabled = false;
        break;
    }
    case RenderContext::Preview: {
        // 只保留：清屏（DerivedCollect 清交换链 backbuffer+depth、PrePass 清视口 RT/深度；
        //        清屏**必须执行**，漏掉会花屏/残留上一帧）
        //        → G-buffer 不透明写入 → 延迟光照 → LDR（Bloom→Tonemap）→ UI
        // **不含**（2026-12-05 用户定案"预览只要延迟渲染 + LDR 处理，其他后处理都不需要"）：
        //   Dispatch(GPU 剔除) / HZB_Build / DynamicAOcclusion / SSR / Billboard / Transparent /
        //   PostProcess（天空盒 + 线框）/ TAA / FSR3_Upscale。
        // 每个 system 在自己内部按 IsRenderPhaseEnabled(<自身相位>) 提前 return（帧驱动器不做逐相位门控，
        // 见 FrameDriver::ExecuteRenderPhase 的注释：只跑部分 PASS 会让资源状态与命令分配器生命周期不一致）。
        p.passMask = RenderPhaseBit(RenderPhase::DerivedCollect) | RenderPhaseBit(RenderPhase::PrePass) |
                     RenderPhaseBit(RenderPhase::Opaque) | RenderPhaseBit(RenderPhase::Lighting) |
                     RenderPhaseBit(RenderPhase::LdrProcess) | RenderPhaseBit(RenderPhase::UI);
        p.cullingEnabled = false;
        p.shadowsEnabled = false;
        p.bloomEnabled = false;
        break;
    }
    case RenderContext::EditorScene:
    case RenderContext::Game:
    default:
        // 全开（保持既有行为）
        p.passMask = 0xFFFFFFFFu;
        p.cullingEnabled = true;
        p.shadowsEnabled = true;
        break;
    }
    return p;
}

} // namespace DX12Engine::Scheduler
