// RendererPairing.h
#pragma once

#include <cstdint>

namespace DX12Engine::Renderer {

// ========================================================================
// RendererPairing — 渲染项 ↔ 渲染器显式配对表（§4.2a 组合约束）
//
// 设计来源：RendererDataDriven.md §4.2a（公共字段提升 + 类型隔离 + 显式配对）
//
// 组合约束双保险：
//   1. 类型层：TRenderQueue<T> 强类型队列（编译期阻止随意组合）
//   2. 配对表：本表显式声明"渲染项种类 ↔ 渲染器"，渲染器管理器注册时消费（§2.2b）
//
// 与 RendererRegistration（§4.1a，材质组件 → 渲染器）并列：
//   - RendererRegistration：材质组件类型 → 渲染器（Builder 侧，收集）
//   - RendererPairing：渲染项种类 → 渲染器 + 默认变体（渲染器侧，消费）
// ========================================================================

// 渲染项种类（对应具体渲染项类型，如 OpaqueRenderItem/SkinnedRenderItem）
enum class RenderItemKind : uint8_t {
    Opaque,  // OpaqueRenderItem（差异字段 probeIndex）
    Skinned, // SkinnedRenderItem（差异字段 boneBufferAddress）
    Count
};

// 渲染器配对声明（渲染器管理器 AddRenderer 时消费）
struct RendererPairing {
    RenderItemKind itemKind;    // 渲染项种类（本渲染器消费的类型）
    const char *rendererName;   // 渲染器名（renderer.json 键：opaque/skinned/...）
    const char *defaultVariant; // 默认 PSO 变体（gbuffer/...）
};

/// 查询配对表（itemKind → RendererPairing）
/// 未命中返回 nullptr
inline const RendererPairing *FindRendererPairing(RenderItemKind kind) {
    static const RendererPairing kPairings[] = {
        {RenderItemKind::Opaque, "opaque", "gbuffer"},
        {RenderItemKind::Skinned, "skinned", "gbuffer"},
    };
    for (const auto &p : kPairings) {
        if (p.itemKind == kind)
            return &p;
    }
    return nullptr;
}

} // namespace DX12Engine::Renderer
