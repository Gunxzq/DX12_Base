#pragma once
#include <cstdint>
#include <string>

namespace DX12Engine::Construct {

// 构建产物元数据
struct ConstructIdentity {
    std::string name;
    uint32_t genType = 0;
    uint32_t taskId = 0;
    uint64_t ownerSessionId = 0;
};

// ========================================================================
// 生成器类型标识（用于 GeneratorTaskCompleteEvent 的 payload 高位编码）
// ========================================================================
constexpr uint32_t GENERATOR_TYPE_SCENE_CONSTRUCTOR = 0;     // 场景构建器的生成器类型 ID（payload 高位 32 bits）
constexpr uint32_t GENERATOR_TYPE_CHARACTER_CONSTRUCTOR = 1; // 角色构建器的生成器类型 ID（payload 高位 32 bits）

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

/// 环境产物在 SharedDataStore 里的 key（`<产物键>_environment`）。
///   为什么第二个键：引擎 CORE **不做**"环境 → 各管理器（天空盒/雾/天气/HDR/曝光/泛光）"的下发
///   —— 那是消费方（编辑器会话 / Game）的上下文相关行为；编排器只负责把**含 GPU 句柄**的
///   `World::WorldEnvironmentData` 算出来并交付。消费方拿到事件 payload 的 (genType, ticket)
///   就能同时算出产物键与环境键，不需要知道是哪个编排器写的。
///   历史教训（2026-12-06）：本函数此前只作为 .cpp 内的局部函数存在且**零调用点** ——
///   环境数据算完随局部 shared_ptr 释放，编辑器会话 `environment` 恒为默认值
///   → `skybox=false`、`SkyboxManager` 永远 invalid。入库点见 `SceneTaskOrchestrator` Step 4b。
inline std::string MakeEnvironmentKey(uint32_t genType, uint32_t ticket) {
    return MakeConstructKey(genType, ticket) + "_environment";
}

} // namespace DX12Engine::Construct
