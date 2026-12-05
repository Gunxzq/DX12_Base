#pragma once

// ============================================================================
// ConstructIdentity — 构建**身份与路由**的共用定义（2026-12-05 从 SceneConstructData.h 抽出）
//
// 为什么单独一个头（用户定案）：
//   **所有编排器完成后发的事件名称是同一个**（`GeneratorTaskCompleteEvent`），只是负载不同；
//   是否处理某个负载由**负载里的身份信息**决定 —— 也就是本文件这几样：
//     · `IntegrationTarget`        落地语义（替换世界 / 追加到会话）——消费方的处理方式
//     · `MakeConstructPayload`     事件 payload 编码（高位 genType + 低位票号）
//     · `MakeConstructKey`         产物在 SharedDataStore 里的 key（同一对值编码，避免手拼漂移）
//     · `GENERATOR_TYPE_SCENE_CONSTRUCTOR`  场景的生成器类型 ID（0；也是 key 历史格式的判据）
//
// 这是**机制**层，不是"通用构造契约"：它不认识任何产物结构、不引用任何编排器类。
//   场景产物（`SceneConstructData`）与角色产物（`CharacterConstructData`）各自独立定义、
//   互不引用，但都能安全包含本头拿这三样东西 —— 于是"角色为了拿一个 genType 去 include
//   场景的头"这种事不会再发生。
//
// 各编排器自己的 genType 常量仍写在各自的头文件里（本文件只放场景的那个，因为
//   `MakeConstructKey` 的历史兼容规则依赖它）。
// ============================================================================

#include <cstdint>
#include <string>

namespace DX12Engine::Scene {

// ========================================================================
// 生成器类型标识（用于 GeneratorTaskCompleteEvent 的 payload 高位编码）
// ========================================================================

/// 场景构建器的生成器类型 ID（payload 高位 32 bits）
constexpr uint32_t GENERATOR_TYPE_SCENE_CONSTRUCTOR = 0;

// ------------------------------------------------------------------------
// 构建身份编码
//   事件 payload 只带索引：高位 = 生成器类型，低位 = 全局票号（RuntimeIdGenerator）。
//   产物在 SharedDataStore 里的 key 由同一对 (genType, ticket) 生成 —— 消费方拿到 payload
//   就能自己算出 key 取产物，不需要知道是哪个编排器写的。
// ------------------------------------------------------------------------

/// 打包事件 payload（高位 = 生成器类型，低位 = 票号）
constexpr uint64_t MakeConstructPayload(uint32_t genType, uint32_t ticket) {
    return (static_cast<uint64_t>(genType) << 32) | static_cast<uint64_t>(ticket);
}

/// 产物在 SharedDataStore 里的 key。
/// 兼容约定：genType == 0 时与历史格式 `"scene_construct_<id>"` **逐字节一致**
///   —— Game 端仍按旧格式查找，且既有日志断言不受影响。
inline std::string MakeConstructKey(uint32_t genType, uint32_t ticket) {
    if (genType == GENERATOR_TYPE_SCENE_CONSTRUCTOR)
        return "scene_construct_" + std::to_string(ticket);
    return "construct_" + std::to_string(genType) + "_" + std::to_string(ticket);
}

} // namespace DX12Engine::Scene
