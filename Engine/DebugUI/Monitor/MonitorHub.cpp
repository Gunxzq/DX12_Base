#include "MonitorHub.h"

#include "Background/BackgroundExecutor.h"
#include "Boot/GameContext.h"
#include "Boot/GameTimer.h"
#include "DebugUI/DebugUIManager.h"
#include "Renderer/FrameResources/FrameResourceManager.h" // 各 ring buffer 的 name/bytes（各分配器曲线）
#include "Renderer/RHI/Command/CommandManager.h"          // 命令池计数（Modules / Resources 页）
#include "Renderer/RHI/D3D12DeviceContext.h"              // GetCommandManager()
#include "Resource/GpuResourceManager.h"
#include "Resource/Manager/AnimationManager.h"        // 活跃动画数（Modules 页）
#include "Resource/Manager/GeometryResourceManager.h" // 活跃几何数（Modules 页）
#include "Resource/Manager/SkeletonManager.h"         // 活跃骨架数（Modules 页）
#include "Scheduler/FrameDriver.h"

#include "imgui.h"

#include <algorithm>
#include <cmath> // std::abs（Modules 页数值格式化）

using namespace DX12Engine::Boot;
using namespace DX12Engine::Resource;

namespace DX12Engine::DebugUI {

MonitorHub &MonitorHub::Get() {
    static MonitorHub hub;
    return hub;
}

void MonitorHub::Initialize(Boot::GameContext *context) {
    m_context = context;
    if (m_initialized)
        return;

    // 无锁采样槽显式清零（std::atomic 默认构造在旧标准下不保证零初始化）
    for (auto &slot : m_systemNanos)
        slot.store(0, std::memory_order_relaxed);
    for (auto &s : m_systemStats)
        s = SystemStat{};

    m_frameHistory.clear();
    m_frameHistory.reserve(kHistorySize);

    // 内置 section 也走**同一套声明式接口**，外部可以覆盖或追加
    RegisterSection("Frame", [this]() { DrawFrameSection(); });
    RegisterSection("Systems", [this]() { DrawSystemsSection(); });
    RegisterSection("Phases", [this]() { DrawPhasesSection(); });
    RegisterSection("Resources", [this]() { DrawResourcesSection(); });
    RegisterSection("Memory", [this]() { DrawMemorySection(); });

    // 阶段槽清零（同系统槽：atomic 默认构造不保证零初始化）
    for (auto &slot : m_tickStageNanos)
        slot.store(0, std::memory_order_relaxed);
    for (auto &slot : m_taskPhaseNanos)
        slot.store(0, std::memory_order_relaxed);
    for (auto &slot : m_renderPhaseNanos)
        slot.store(0, std::memory_order_relaxed);
    for (auto &stat : m_taskPhaseStats)
        stat = PhaseStat{};
    for (auto &stat : m_renderPhaseStats)
        stat = PhaseStat{};

    // 内置内存源：GPU 资源管理器（单分配器口径，**不做总和**）
    RegisterMemorySource("GPU (GpuResourceManager)", []() {
        return static_cast<uint64_t>(GpuResourceManager::GetInstance().GetTotalGpuMemoryUsage());
    });

    // 内置内存源：每个 ring buffer 各自一条曲线（name 来自 frame_resource.json 的键名）
    //   2026-12-05：改为**幂等懒注册**（`EnsureRingBufferSources`）—— 此前只在 Initialize 里注册一次，
    //   一旦此刻 FrameResourceManager / 配置尚未就绪，ring buffer 条目就**永远不会**出现在 Memory 页。
    EnsureRingBufferSources();

    // ── 模块统计（Modules 页，2026-12-03：按"尽可能接入模块内容"尽量铺开）──
    //   全部是只读 getter / 计数器；模块想加自己的指标，调 RegisterModuleStat 即可，无需改本文件。
    RegisterModuleStat("GPU", "Active resources",
                       []() { return static_cast<double>(GpuResourceManager::GetInstance().GetActiveCount()); });
    RegisterModuleStat("GPU", "Tracked KB", []() {
        return static_cast<double>(GpuResourceManager::GetInstance().GetTotalGpuMemoryUsage()) / 1024.0;
    });

    if (m_context) {
        if (m_context->BackgroundExecutor) {
            auto *executor = m_context->BackgroundExecutor;
            RegisterModuleStat("Async", "Pending tasks",
                               [executor]() { return static_cast<double>(executor->GetPendingCount()); });
        }
        if (m_context->DeviceContext) {
            auto *deviceContext = m_context->DeviceContext;
            auto poolQuery = [deviceContext](auto pick) {
                return [deviceContext, pick]() {
                    const auto stats = deviceContext->GetCommandManager().GetPoolStats();
                    return static_cast<double>(pick(stats));
                };
            };
            RegisterModuleStat("Command", "Direct allocators (in use)",
                               poolQuery([](const auto &s) { return s.directAllocatorsInUse; }));
            RegisterModuleStat("Command", "Direct allocators (total)",
                               poolQuery([](const auto &s) { return s.directAllocatorsTotal; }));
            RegisterModuleStat("Command", "Compute allocators (in use)",
                               poolQuery([](const auto &s) { return s.computeAllocatorsInUse; }));
            RegisterModuleStat("Command", "Copy allocators (in use)",
                               poolQuery([](const auto &s) { return s.copyAllocatorsInUse; }));
            RegisterModuleStat("Command", "Direct lists (in use)",
                               poolQuery([](const auto &s) { return s.directCommandListsInUse; }));
            RegisterModuleStat("Command", "Direct lists (total)",
                               poolQuery([](const auto &s) { return s.directCommandListsTotal; }));
        }
        if (m_context->GeometryResourceManager) {
            auto *geometry = m_context->GeometryResourceManager;
            RegisterModuleStat("Resource", "Geometry active",
                               [geometry]() { return static_cast<double>(geometry->GetActiveCount()); });
        }
        if (m_context->SkeletonMgr) {
            auto *skeleton = m_context->SkeletonMgr;
            RegisterModuleStat("Resource", "Skeletons active",
                               [skeleton]() { return static_cast<double>(skeleton->GetActiveCount()); });
        }
        if (m_context->AnimationMgr) {
            auto *animation = m_context->AnimationMgr;
            RegisterModuleStat("Resource", "Animations active",
                               [animation]() { return static_cast<double>(animation->GetActiveCount()); });
        }
    }

    m_initialized = true;
}

void MonitorHub::Shutdown() {
    m_sections.clear();
    m_frameHistory.clear();
    m_context = nullptr;
    m_initialized = false;
    m_panelRegistered = false;
}

void MonitorHub::RegisterSection(const std::string &name, std::function<void()> drawFunc) {
    for (auto &section : m_sections) {
        if (section.name == name) {
            section.draw = std::move(drawFunc);
            return;
        }
    }
    m_sections.push_back({name, std::move(drawFunc)});
}

void MonitorHub::RegisterPanel() {
    if (m_panelRegistered)
        return;
    // 单一窗口 + TabBar 聚合所有 section（容器只排版，不采集数据）
    DebugUIManager::Get().RegisterPanel({.name = "Engine Monitor",
                                         .group = "Performance",
                                         .drawFunc = [this](float, uint32_t) { DrawTabs(); },
                                         .visibleByDefault = true,
                                         .closable = true,
                                         .movable = true,
                                         .collapsible = true});
    m_panelRegistered = true;
}

void MonitorHub::RecordSystemNanos(uint32_t systemId, const char *name, uint64_t nanos) {
    if (!m_initialized || systemId >= kMaxSystems)
        return;
    m_systemNanos[systemId].fetch_add(nanos, std::memory_order_relaxed);
    if (!name)
        return;
    if (m_systemNames[systemId].empty()) {
        std::lock_guard<std::mutex> lock(m_nameMutex);
        if (m_systemNames[systemId].empty())
            m_systemNames[systemId] = name;
    }
}

void MonitorHub::OnFrameEnd(float deltaTime) {
    if (!m_initialized)
        return;
    if (deltaTime <= 0.0f)
        deltaTime = 1.0f / 60.0f;

    m_frameMs = deltaTime * 1000.0f;
    m_frameMsEma = (m_frameMsEma <= 0.0f) ? m_frameMs : m_frameMsEma * 0.9f + m_frameMs * 0.1f;
    m_fps = 1000.0f / m_frameMs;
    m_frameHistory.push_back(m_frameMs);
    if (m_frameHistory.size() > kHistorySize)
        m_frameHistory.erase(m_frameHistory.begin());
    ++m_frameNumber;

    // 阶段耗时合并（Tick 分段 / TaskPhase / RenderPhase）
    MergePhaseArray(m_tickStageNanos, m_tickStageStats);
    MergePhaseArray(m_taskPhaseNanos, m_taskPhaseStats);
    MergePhaseArray(m_renderPhaseNanos, m_renderPhaseStats);

    // 模块统计采样（各模块/System 自注册的只读标量）
    for (auto &stat : m_moduleStats) {
        stat.value = stat.query ? stat.query() : 0.0;
    }

    // 内存曲线采样（每个分配器各自一条；**不累加总和**——总和口径不可靠，用户定案）
    //   2026-12-05：单位 MB → **KB**（单条 ring buffer 占用常只有几十~几百 KB，MB 两位小数看不出变化）；
    //   并在采样前兜底补齐 ring buffer 内存源的注册（见 EnsureRingBufferSources）。
    if (!m_ringSourcesRegistered)
        EnsureRingBufferSources();
    for (auto &source : m_memorySources) {
        source.currentBytes = source.query ? source.query() : 0u;
        const float kb = static_cast<float>(source.currentBytes) / 1024.0f;
        source.curve.push_back(kb);
        if (source.curve.size() > kMemoryCurveLength)
            source.curve.erase(source.curve.begin());
    }

    // 合并本帧系统耗时（取走并清零，便于下一帧重新累加）
    for (uint32_t id = 0; id < kMaxSystems; ++id) {
        const uint64_t nanos = m_systemNanos[id].exchange(0, std::memory_order_relaxed);
        if (nanos == 0)
            continue;
        const float ms = static_cast<float>(nanos) / 1e6f;
        auto &stat = m_systemStats[id];
        stat.lastMs = ms;
        stat.emaMs = (stat.emaMs <= 0.0f) ? ms : stat.emaMs * 0.9f + ms * 0.1f;
        stat.active = true;
    }
}

void MonitorHub::DrawTabs() {
    if (!m_initialized)
        return;
    if (ImGui::BeginTabBar("##MonitorHubTabs")) {
        for (auto &section : m_sections) {
            if (ImGui::BeginTabItem(section.name.c_str())) {
                if (section.draw)
                    section.draw();
                ImGui::EndTabItem();
            }
        }
        ImGui::EndTabBar();
    }
}

void MonitorHub::DrawFrameSection() {
    ImGui::Text("FPS: %.1f   Frame: %.3f ms (EMA %.3f ms)", m_fps, m_frameMs, m_frameMsEma);
    ImGui::Text("Frame #%u", m_frameNumber);

    if (m_context && m_context->FrameDriver) {
        const auto &stats = m_context->FrameDriver->GetFrameStats();
        ImGui::Text("Tasks: %u   Active entities: %u", stats.taskCount, stats.activeEntities);
    }
    if (m_context && m_context->MainTimer) {
        ImGui::Text("Raw FPS: %.1f   Game time: %.1f s", 1.0f / m_context->MainTimer->GetRawDeltaTime(),
                    m_context->MainTimer->GetGameTime());
    }

    ImGui::Separator();
    ImGui::TextUnformatted("Frame time (ms, last 240)");
    if (!m_frameHistory.empty()) {
        const float budget = m_frameMsEma > 0.0f ? 1000.0f / 60.0f : 16.67f;
        ImGui::PlotLines("##FrameMs", m_frameHistory.data(), static_cast<int>(m_frameHistory.size()), 0, nullptr, 0.0f,
                         (std::max)(budget * 3.0f, 33.4f), ImVec2(0, 90));
        const auto minmax = std::minmax_element(m_frameHistory.begin(), m_frameHistory.end());
        ImGui::Text("min %.2f ms   max %.2f ms   60FPS budget %.2f ms", *minmax.first, *minmax.second, budget);
    }
}

void MonitorHub::DrawSystemsSection() {
    struct Row {
        uint32_t id;
        float lastMs;
        float emaMs;
    };
    std::vector<Row> rows;
    rows.reserve(32);
    for (uint32_t id = 0; id < kMaxSystems; ++id) {
        if (!m_systemStats[id].active)
            continue;
        rows.push_back({id, m_systemStats[id].lastMs, m_systemStats[id].emaMs});
    }
    std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.emaMs > b.emaMs; });

    ImGui::Text("System timings (sorted by EMA, frame EMA %.3f ms)", m_frameMsEma);
    if (rows.empty()) {
        ImGui::TextUnformatted("(no samples yet)");
        return;
    }

    if (ImGui::BeginTable("##SystemTimings", 4,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("System");
        ImGui::TableSetupColumn("Last ms", ImGuiTableColumnFlags_WidthFixed, 80.0f);
        ImGui::TableSetupColumn("EMA ms", ImGuiTableColumnFlags_WidthFixed, 80.0f);
        ImGui::TableSetupColumn("% frame", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableHeadersRow();

        for (const auto &row : rows) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const std::string &name = m_systemNames[row.id];
            ImGui::TextUnformatted(name.empty() ? "(unnamed)" : name.c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%.3f", row.lastMs);
            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%.3f", row.emaMs);
            ImGui::TableSetColumnIndex(3);
            const float pct = (m_frameMsEma > 1e-4f) ? (row.emaMs / m_frameMsEma * 100.0f) : 0.0f;
            ImGui::Text("%.1f%%", pct);
        }
        ImGui::EndTable();
    }
}

void MonitorHub::DrawResourcesSection() {
    auto &gpuMgr = GpuResourceManager::GetInstance();
    const float memKb = static_cast<float>(gpuMgr.GetTotalGpuMemoryUsage()) / 1024.0f;
    ImGui::Text("GPU memory (tracked): %.1f KB", memKb);
    ImGui::Text("Active GPU resources: %u", gpuMgr.GetActiveCount());

    if (m_context && m_context->BackgroundExecutor) {
        ImGui::Text("Async tasks pending: %zu", m_context->BackgroundExecutor->GetPendingCount());
    }

    ImGui::Separator();
    ImGui::TextUnformatted("帧时 / 资源画像的 GPU 侧时间戳尚未接入（FrameStats::gpuTime 目前无填充）");

    // 模块统计（GPU/异步/命令池/几何/骨架/动画…，各模块自行注册；保持 5 页结构不新增标签）
    ImGui::Separator();
    DrawModulesSection();
}

void MonitorHub::RecordPhaseNanos(PhaseKind kind, uint32_t index, const char *name, uint64_t nanos) {
    if (!m_initialized)
        return;
    if (kind == PhaseKind::Tick) {
        if (index >= kMaxTickStages)
            return;
        m_tickStageNanos[index].fetch_add(nanos, std::memory_order_relaxed);
        if (name && m_tickStageNames[index].empty()) {
            std::lock_guard<std::mutex> lock(m_nameMutex);
            if (m_tickStageNames[index].empty())
                m_tickStageNames[index] = name;
        }
        return;
    }
    if (kind == PhaseKind::Task) {
        if (index >= kMaxTaskPhases)
            return;
        m_taskPhaseNanos[index].fetch_add(nanos, std::memory_order_relaxed);
        if (name && m_taskPhaseNames[index].empty()) {
            std::lock_guard<std::mutex> lock(m_nameMutex);
            if (m_taskPhaseNames[index].empty())
                m_taskPhaseNames[index] = name;
        }
    } else {
        if (index >= kMaxRenderPhases)
            return;
        m_renderPhaseNanos[index].fetch_add(nanos, std::memory_order_relaxed);
        if (name && m_renderPhaseNames[index].empty()) {
            std::lock_guard<std::mutex> lock(m_nameMutex);
            if (m_renderPhaseNames[index].empty())
                m_renderPhaseNames[index] = name;
        }
    }
}

void MonitorHub::RegisterMemorySource(const std::string &name, std::function<uint64_t()> queryBytes) {
    for (auto &source : m_memorySources) {
        if (source.name == name) {
            source.query = std::move(queryBytes);
            return;
        }
    }
    MemorySource source;
    source.name = name;
    source.query = std::move(queryBytes);
    source.curve.reserve(kMemoryCurveLength);
    m_memorySources.push_back(std::move(source));
}

// ========================================================================
// 环形缓冲内存源懒注册（2026-12-05）
//   `RegisterMemorySource` 本身按名去重（同名只覆盖 query），因此本函数可以反复调用：
//     · `Initialize()` 里调一次（正常路径，此时 FrameResourceManager 已就绪）；
//     · 帧末采样时若标志未置位再调（兜底：Bootstrap 顺序变化 / 配置后加载 / 新段创建）。
//   每个 ring buffer 一条独立曲线，仍旧遵守"各分配器自身占用，**不计算总和**"的定案。
// ========================================================================
void MonitorHub::EnsureRingBufferSources() {
    if (m_ringSourcesRegistered)
        return;
    if (!m_context || !m_context->FrameResourceManager)
        return; // 帧资源未就绪：保留标志，下次再试

    auto *frameRes = m_context->FrameResourceManager;
    std::vector<Renderer::FrameResourceManager::RingBufferStat> bufferStats;
    frameRes->CollectRingBufferStats(bufferStats);
    if (bufferStats.empty())
        return; // 还没有条目（配置未加载）：下次再试

    for (const auto &stat : bufferStats) {
        const std::string sourceName = "RingBuffer:" + stat.name;
        RegisterMemorySource(sourceName,
                             [frameRes, name = stat.name]() { return frameRes->GetRingBufferUsageBytes(name); });
    }
    m_ringSourcesRegistered = true;
}

void MonitorHub::MergePhaseArray(std::array<std::atomic<uint64_t>, kMaxTickStages> &nanos,
                                 std::array<PhaseStat, kMaxTickStages> &stats) {
    for (uint32_t i = 0; i < kMaxTickStages; ++i) {
        const uint64_t ns = nanos[i].exchange(0, std::memory_order_relaxed);
        if (ns == 0)
            continue;
        const float ms = static_cast<float>(ns) / 1e6f;
        stats[i].lastMs = ms;
        stats[i].emaMs = (stats[i].emaMs <= 0.0f) ? ms : stats[i].emaMs * 0.9f + ms * 0.1f;
        stats[i].active = true;
    }
}

void MonitorHub::MergePhaseArray(std::array<std::atomic<uint64_t>, kMaxTaskPhases> &nanos,
                                 std::array<PhaseStat, kMaxTaskPhases> &stats) {
    for (uint32_t i = 0; i < kMaxTaskPhases; ++i) {
        const uint64_t ns = nanos[i].exchange(0, std::memory_order_relaxed);
        if (ns == 0)
            continue;
        const float ms = static_cast<float>(ns) / 1e6f;
        stats[i].lastMs = ms;
        stats[i].emaMs = (stats[i].emaMs <= 0.0f) ? ms : stats[i].emaMs * 0.9f + ms * 0.1f;
        stats[i].active = true;
    }
}

void MonitorHub::MergePhaseArray(std::array<std::atomic<uint64_t>, kMaxRenderPhases> &nanos,
                                 std::array<PhaseStat, kMaxRenderPhases> &stats) {
    for (uint32_t i = 0; i < kMaxRenderPhases; ++i) {
        const uint64_t ns = nanos[i].exchange(0, std::memory_order_relaxed);
        if (ns == 0)
            continue;
        const float ms = static_cast<float>(ns) / 1e6f;
        stats[i].lastMs = ms;
        stats[i].emaMs = (stats[i].emaMs <= 0.0f) ? ms : stats[i].emaMs * 0.9f + ms * 0.1f;
        stats[i].active = true;
    }
}

void MonitorHub::DrawPhasesSection() {
    const float frameMs = (m_frameMsEma > 1e-4f) ? m_frameMsEma : 0.0f;
    ImGui::Text("Frame EMA: %.3f ms（阶段占比均以它为分母）", frameMs);

    auto drawTable = [&](const char *tableId, auto &stats, auto &names, uint32_t count, const char *title) {
        ImGui::SeparatorText(title);
        if (!ImGui::BeginTable(tableId, 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
            return;
        }
        ImGui::TableSetupColumn("Phase");
        ImGui::TableSetupColumn("Last ms", ImGuiTableColumnFlags_WidthFixed, 80.0f);
        ImGui::TableSetupColumn("EMA ms", ImGuiTableColumnFlags_WidthFixed, 80.0f);
        ImGui::TableSetupColumn("% frame", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableHeadersRow();
        for (uint32_t i = 0; i < count; ++i) {
            if (!stats[i].active)
                continue;
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const std::string &name = names[i];
            ImGui::Text("%u %s", i, name.empty() ? "(unnamed)" : name.c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%.3f", stats[i].lastMs);
            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%.3f", stats[i].emaMs);
            ImGui::TableSetColumnIndex(3);
            ImGui::Text("%.1f%%", frameMs > 0.0f ? (stats[i].emaMs / frameMs * 100.0f) : 0.0f);
        }
        ImGui::EndTable();
    };

    drawTable("##TickStageTable", m_tickStageStats, m_tickStageNames, kMaxTickStages,
              "Tick 分段（FrameDriver::Tick 内部划分 —— 主口径）");
    drawTable("##TaskPhaseTable", m_taskPhaseStats, m_taskPhaseNames, kMaxTaskPhases, "帧驱动器阶段（TaskPhase）");
    drawTable("##RenderPhaseTable", m_renderPhaseStats, m_renderPhaseNames, kMaxRenderPhases,
              "渲染阶段（RenderPhase）");
}

void MonitorHub::DrawMemorySection() {
    if (m_memorySources.empty()) {
        ImGui::TextUnformatted("(没有注册任何内存分配器)");
        return;
    }
    ImGui::TextUnformatted("各分配器自身占用（KB）——按定案**不计算总和**");

    // 环形缓冲容量：与"当前占用"并列显示，用于区分"是分配过大还是回收滞后"
    //   （2026-12-05 用户要求：Memory 页要能看到 ring buffer 的内存情况）
    std::vector<Renderer::FrameResourceManager::RingBufferStat> ringStats;
    if (m_context && m_context->FrameResourceManager)
        m_context->FrameResourceManager->CollectRingBufferStats(ringStats);

    for (auto &source : m_memorySources) {
        const float currentKb = static_cast<float>(source.currentBytes) / 1024.0f;
        ImGui::SeparatorText(source.name.c_str());
        ImGui::Text("当前: %.1f KB", currentKb);

        for (const auto &rs : ringStats) {
            if (source.name != ("RingBuffer:" + rs.name))
                continue;
            const float capKb = static_cast<float>(rs.capacity) / 1024.0f;
            const float allocKb = static_cast<float>(rs.allocated) / 1024.0f;
            ImGui::Text("容量: %.1f KB   已分配: %.1f KB%s", capKb, allocKb,
                        (capKb > 0.0f && allocKb > capKb) ? "（已扩容多段）" : "");
            break;
        }

        if (source.curve.size() >= 2) {
            const auto minmax = std::minmax_element(source.curve.begin(), source.curve.end());
            const float hi = (std::max)(*minmax.second, 1e-3f);
            // 每条曲线独立 ID（源名是代码常量，非语言包文本 → 符合控件 ID 规则）
            ImGui::PushID(source.name.c_str());
            ImGui::PlotLines("##MemCurve", source.curve.data(), static_cast<int>(source.curve.size()), 0, nullptr, 0.0f,
                             hi * 1.15f, ImVec2(0, 60));
            ImGui::PopID();
            ImGui::Text("min %.1f   max %.1f KB", *minmax.first, *minmax.second);
        }
    }
}

void MonitorHub::RegisterModuleStat(const std::string &group, const std::string &name, std::function<double()> query) {
    for (auto &stat : m_moduleStats) {
        if (stat.group == group && stat.name == name) {
            stat.query = std::move(query);
            return;
        }
    }
    ModuleStat stat;
    stat.group = group;
    stat.name = name;
    stat.query = std::move(query);
    m_moduleStats.push_back(std::move(stat));
}

void MonitorHub::DrawModulesSection() {
    if (m_moduleStats.empty()) {
        ImGui::TextUnformatted("(没有注册任何模块统计)");
        return;
    }
    ImGui::Text("已接入 %zu 项模块统计（各模块自行注册，只读）", m_moduleStats.size());
    if (!ImGui::BeginTable("##ModuleStats", 3,
                           ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        return;
    }
    ImGui::TableSetupColumn("Group");
    ImGui::TableSetupColumn("Stat");
    ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, 110.0f);
    ImGui::TableHeadersRow();
    for (const auto &stat : m_moduleStats) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted(stat.group.c_str());
        ImGui::TableSetColumnIndex(1);
        ImGui::TextUnformatted(stat.name.c_str());
        ImGui::TableSetColumnIndex(2);
        const double magnitude = std::abs(stat.value);
        if (magnitude >= 1000.0)
            ImGui::Text("%.0f", stat.value);
        else if (magnitude >= 10.0)
            ImGui::Text("%.1f", stat.value);
        else
            ImGui::Text("%.2f", stat.value);
    }
    ImGui::EndTable();
}

} // namespace DX12Engine::DebugUI
