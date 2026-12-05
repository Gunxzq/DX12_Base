#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace DX12Engine::Boot {
class GameContext; // 与 GameContext.h 的 class 声明一致（否则 MSVC C4099）
}

namespace DX12Engine::DebugUI {

// ============================================================================
// MonitorHub — 声明式监控聚合（2026-12-03）
//
// 模型（跟随 DebugUI 的声明式设计，见 `Docs/architecture/core/EngineMonitor.md`）：
//   · **各模块自己注册 section**（`RegisterSection(name, drawFunc)`），自己读自己的计数器；
//   · MonitorHub 只负责**把它们聚合进同一个窗口的多子页**（ImGui TabBar），不采集业务数据；
//   · 只读：section 内不得修改任何引擎状态；
//   · 面板不可见 → section 的 drawFunc 不执行 → 零采样开销（与"清日志省 IO"同一动机）。
//
// 内置三个 section（同样走 RegisterSection，可被外部替换/追加）：
//   "Frame"    帧时/FPS/任务数/实体数 + 帧率曲线
//   "Systems"  按耗时降序的系统表（last ms / EMA ms / 占帧比）
//   "Resources" 显存、活跃 GPU 资源、异步任务 pending
// ============================================================================
class MonitorHub {
public:
    static MonitorHub &Get();

    /// 绑定上下文（Editor 侧调用；Game 不需要关心）
    void Initialize(Boot::GameContext *context);
    void Shutdown();
    bool IsInitialized() const { return m_initialized; }

    /// 声明式注册：任何模块都可以塞自己的只读 section 进来（同名覆盖不重复）
    void RegisterSection(const std::string &name, std::function<void()> drawFunc);

    /// 注册"Engine Monitor"面板（内部一个 TabBar 聚合所有 section）
    void RegisterPanel();

    /// 系统耗时采样入口（TaskGraphBuilder 调用；lock-free，worker 线程安全）
    void RecordSystemNanos(uint32_t systemId, const char *name, uint64_t nanos);

    /// 阶段耗时采样入口（FrameDriver 调用；lock-free）
    ///   Tick   = **FrameDriver::Tick 内部的分段**（输入/消息/DAG构建/帧资源/Immediate/FrameSync/渲染提交/更新/收尾）
    ///            —— 用户定案：这才是"阶段"的主口径
    ///   Task   = TaskPhase（EarlyUpdate/Update/LateUpdate/Render/PostRender）
    ///   Render = 渲染阶段（PrePass/Opaque/Lighting/…），用于算各渲染阶段占帧比
    enum class PhaseKind : uint32_t { Tick = 0, Task = 1, Render = 2 };
    void RecordPhaseNanos(PhaseKind kind, uint32_t index, const char *name, uint64_t nanos);

    /// 内存：声明式注册一个分配器（name + 当前字节查询），各自维护一条环形曲线。
    ///   按用户定案：**只统计各分配器自身占用，不做总和**（总和口径不靠谱）。
    void RegisterMemorySource(const std::string &name, std::function<uint64_t()> queryBytes);

    /// 模块统计（只读）：任意模块/System 声明 group + name + 查询回调，
    ///   每帧末采样一次并显示在 Modules 页（零耦合：渲染层不需要 include imgui）。
    void RegisterModuleStat(const std::string &group, const std::string &name, std::function<double()> query);

    /// 每帧末调用（FrameDriver 调用）：写帧时历史 + 合并系统耗时
    void OnFrameEnd(float deltaTime);

private:
    MonitorHub() = default;
    MonitorHub(const MonitorHub &) = delete;
    MonitorHub &operator=(const MonitorHub &) = delete;

    static constexpr uint32_t kMaxSystems = 512;
    static constexpr uint32_t kHistorySize = 240;
    static constexpr uint32_t kMaxTickStages = 16; // Tick 内部分段（主口径）
    static constexpr uint32_t kMaxTaskPhases =
        9; // TaskPhase::Count（Early/Update/Late/PreCulling/PostCulling/PreRender/FrameSync/Render/PostRender）
    static constexpr uint32_t kMaxRenderPhases = 24;
    static constexpr uint32_t kMemoryCurveLength = 120;

    struct Section {
        std::string name;
        std::function<void()> draw;
    };
    struct SystemStat {
        float lastMs = 0.0f;
        float emaMs = 0.0f;
        bool active = false;
    };
    struct PhaseStat {
        float lastMs = 0.0f;
        float emaMs = 0.0f;
        bool active = false;
    };
    struct MemorySource {
        std::string name;
        std::function<uint64_t()> query;
        uint64_t currentBytes = 0;
        std::vector<float> curve; // KB，容量 kMemoryCurveLength
    };
    struct ModuleStat {
        std::string group;
        std::string name;
        std::function<double()> query;
        double value = 0.0;
    };

    void DrawTabs();
    void DrawFrameSection();
    void DrawSystemsSection();
    void DrawResourcesSection();
    void DrawPhasesSection();
    void DrawMemorySection();
    void DrawModulesSection();
    /// 环形缓冲内存源**幂等懒注册**（2026-12-05）：`FrameResourceManager` / 配置尚未就绪时
    ///   `Initialize()` 一次注册会永远漏掉 ring buffer 条目（Memory 页看不到它们）。
    ///   按名去重（`RegisterMemorySource` 内部即按名覆盖），因此可由 Initialize 与帧末采样共同调用。
    void EnsureRingBufferSources();
    void MergePhaseArray(std::array<std::atomic<uint64_t>, kMaxTickStages> &nanos,
                         std::array<PhaseStat, kMaxTickStages> &stats);
    void MergePhaseArray(std::array<std::atomic<uint64_t>, kMaxTaskPhases> &nanos,
                         std::array<PhaseStat, kMaxTaskPhases> &stats);
    void MergePhaseArray(std::array<std::atomic<uint64_t>, kMaxRenderPhases> &nanos,
                         std::array<PhaseStat, kMaxRenderPhases> &stats);

    Boot::GameContext *m_context = nullptr;
    bool m_initialized = false;
    bool m_panelRegistered = false;
    bool m_ringSourcesRegistered = false; ///< ring buffer 内存源是否已全部注册（懒注册的短路标志）

    std::vector<Section> m_sections;

    // 系统耗时（无锁累加 → 帧末合并）
    std::array<std::atomic<uint64_t>, kMaxSystems> m_systemNanos;
    std::array<SystemStat, kMaxSystems> m_systemStats;
    std::array<std::string, kMaxSystems> m_systemNames;
    std::mutex m_nameMutex;

    // 阶段耗时（Tick 分段 / TaskPhase / RenderPhase 各一组：帧内原子累加 → 帧末合并 EMA）
    std::array<std::atomic<uint64_t>, kMaxTickStages> m_tickStageNanos;
    std::array<PhaseStat, kMaxTickStages> m_tickStageStats;
    std::array<std::string, kMaxTickStages> m_tickStageNames;
    std::array<std::atomic<uint64_t>, kMaxTaskPhases> m_taskPhaseNanos;
    std::array<PhaseStat, kMaxTaskPhases> m_taskPhaseStats;
    std::array<std::string, kMaxTaskPhases> m_taskPhaseNames;
    std::array<std::atomic<uint64_t>, kMaxRenderPhases> m_renderPhaseNanos;
    std::array<PhaseStat, kMaxRenderPhases> m_renderPhaseStats;
    std::array<std::string, kMaxRenderPhases> m_renderPhaseNames;

    // 内存分配器（name + 查询回调 + 环形曲线）
    std::vector<MemorySource> m_memorySources;

    // 模块统计（Modules 页：任意模块/System 自注册，只读查询）
    std::vector<ModuleStat> m_moduleStats;

    // 帧时历史
    std::vector<float> m_frameHistory;
    float m_frameMs = 0.0f;
    float m_frameMsEma = 0.0f;
    float m_fps = 0.0f;
    uint32_t m_frameNumber = 0;
};

} // namespace DX12Engine::DebugUI
