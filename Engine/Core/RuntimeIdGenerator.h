// RuntimeIdGenerator.h — 进程级运行时票号发号器
#pragma once

#include <atomic>
#include <cstdint>

namespace DX12Engine::Core {

// ============================================================================
// RuntimeIdGenerator — 运行时票号发号器（2026-12-04 定案）
//
// 定位：**中性的票号**，不承载任何语义。
//
// 为什么是这个形态（三条理由，见 Docs/architecture/core/GeneratorDispatchAndDataPool.md §八）：
//   1. 刻意**不叫** TaskId / GeneratorTaskId —— 一旦叫"生成器任务号"，就会被当成生成器专属物；
//   2. 刻意**不要求** sessionId == buildTicket —— "一次构建 = 一个会话"是错误约束，
//      中间结果 / 子任务 / 临时资源都需要票号，却都不该变成会话；
//   3. 进程级 static atomic → **多窗口天然安全**：各窗口、各管理器共用一个号段，永不撞号。
//      （此前 m_nextSceneId / m_nextId 都是管理器成员，多窗口各从 1 开始必然相撞。）
//
// 使用方（不限于）：
//   - 生成器构建票号（GeneratorTaskCompleteEvent 的 payload 低 32 位）
//   - 编辑器会话 id（EditorSession::id）
//   - 场景过滤 id（EditorSession::sceneId，**独立取号**，与 id 不等价）
//   - 异步请求关联 / 中间结果票号
//
// 约定：0 保留为"无效"，永不发出。
// ============================================================================
class RuntimeIdGenerator {
public:
    static constexpr uint32_t kInvalid32 = 0;
    static constexpr uint64_t kInvalid64 = 0;

    /// 32 位票号：进程生命周期内单调递增，从 1 开始（约 42 亿，够一个编辑器会话用）
    static uint32_t Next() {
        static std::atomic<uint32_t> s_next{kInvalid32};
        return s_next.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    /// 64 位票号：需要跨会话持久化关联的场景使用
    static uint64_t Next64() {
        static std::atomic<uint64_t> s_next{kInvalid64};
        return s_next.fetch_add(1, std::memory_order_relaxed) + 1;
    }
};

} // namespace DX12Engine::Core
