#pragma once
// ========================================================================
// DepthConvention — 全引擎深度约定（Reversed-Z）
//
// 2026-11-30 迁移：由「正常 Z（近=0 远=1）」改为「Reversed-Z（近=1 远=0）」。
// 目的：把精度集中到近处（1/z 分布更均匀），并让 HZB 的 max 归约在数值上等于
//       「最近表面」，与 SSR 的空域跳过需求同向。
//
// 迁移后全引擎必须遵守的约定：
//   1. 投影矩阵一律经本文件的 PerspectiveFovLH / OrthographicLH /
//      OrthographicOffCenterLH 构造，禁止再直接调用 XMMatrix*LH；
//   2. 深度比较一律 GREATER（或 GREATER_EQUAL），禁止 LESS / LESS_EQUAL；
//   3. 深度清除值、深度缓冲「远值」一律为 0.0（kClearValue / kFarValue）；
//   4. 着色器判断「天空/未写深度」用「接近 0」，不再是「接近 1」；
//   5. 光栅化 DepthBias / SlopeScaledDepthBias 的**符号**在 Reversed-Z 下与正常 Z 相反，
//      未启用阴影时可暂不调整，阴影回归时必须重新标定（见 Docs 迁移记录）。
//
// 相关：`Docs/todos/SSR_Roadmap_20261130.md`（阶段 B 的 HZB 扩展前提）、
//       `Docs/bugs/BugFix_SSR_WaterGrayAndTrace_20261130.md`（SSR 判定空间）
// ========================================================================

#include <d3d12.h>

#include <DirectXMath.h>

namespace DX12Engine::Renderer::Depth {

// ── 深度值约定 ──
inline constexpr float kNearValue = 1.0f;  // 近平面（depth 缓冲最大值）
inline constexpr float kFarValue = 0.0f;   // 远平面 / 天空 / 未写深度
inline constexpr float kClearValue = 0.0f; // ClearDepthStencilView 的深度清除值

// ── 深度比较（PSO DepthStencilState） ──
inline constexpr D3D12_COMPARISON_FUNC kDepthFunc = D3D12_COMPARISON_FUNC_GREATER;
inline constexpr D3D12_COMPARISON_FUNC kDepthFuncEqual = D3D12_COMPARISON_FUNC_GREATER_EQUAL;

// ── 阴影 PCF 比较采样器（SamplerComparisonState） ──
inline constexpr D3D12_COMPARISON_FUNC kCmpFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;

// ========================================================================
// 投影矩阵：正常 Z → Reversed-Z
//
// 变换等价于 z' = 1 - z（w 不变），实现为右乘一个 Z 翻转矩阵：
//   v'' = (v · proj) · flip → z''/w'' = (-z + w)/w = 1 - z/w
// 对透视 / 正交 / OffCenter 通用，无需逐个手推 Z 行，避免公式抄错。
// ========================================================================
inline DirectX::XMMATRIX ReverseZ(const DirectX::XMMATRIX &proj) {
    DirectX::XMMATRIX flip = DirectX::XMMatrixIdentity();
    flip.r[2] = DirectX::XMVectorSet(0.0f, 0.0f, -1.0f, 0.0f);
    flip.r[3] = DirectX::XMVectorSet(0.0f, 0.0f, 1.0f, 1.0f);
    return DirectX::XMMatrixMultiply(proj, flip);
}

inline DirectX::XMMATRIX PerspectiveFovLH(float fovY, float aspectRatio, float nearZ, float farZ) {
    return ReverseZ(DirectX::XMMatrixPerspectiveFovLH(fovY, aspectRatio, nearZ, farZ));
}

inline DirectX::XMMATRIX OrthographicLH(float width, float height, float nearZ, float farZ) {
    return ReverseZ(DirectX::XMMatrixOrthographicLH(width, height, nearZ, farZ));
}

inline DirectX::XMMATRIX OrthographicOffCenterLH(float left, float right, float bottom, float top, float nearZ,
                                                 float farZ) {
    return ReverseZ(DirectX::XMMatrixOrthographicOffCenterLH(left, right, bottom, top, nearZ, farZ));
}

} // namespace DX12Engine::Renderer::Depth
