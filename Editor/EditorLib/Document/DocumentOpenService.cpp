#include "DocumentOpenService.h"

// ============================================================================
// DocumentOpenService 的实现（2026-12-05 从 `EditorDocumentManager.cpp` 搬迁，行为逐字保留）
//
// 打开顺序（不许改）：
//   Open(path)：查表 + 去重 + 入队 —— **不建资源**（UI/渲染相位里只能到这里）
//   ProcessPendingOpens()：帧同步点（帧首、各相位之前）消费队列
//   OpenImmediate()：经 `SessionRegistry` 建会话 → handler.parse → handler.build → Activate
// 历史教训见 `Docs/architecture/editor/EditorDocumentModel.md §4.5.0-b`：文档打开必须走帧同步点。
// ============================================================================

#include "Document/SessionRegistry.h"

#include "Boot/GameContext.h"
#include "Core/Vfs.h" // 文档路径统一解析（虚拟根 = 项目根）

#include <algorithm>
#include <cctype>
#include <filesystem>

namespace EditorDocs {

std::string ResolveDocumentPath(const std::string &path) {
    // 2026-12-05：统一走 Core::Vfs（虚拟根 = 项目根）。
    //   资产浏览器双击传入的已是绝对路径（原样归一化）；相对请求按虚拟根解析。
    return DX12Engine::Core::Vfs::ResolveFromRoot(path);
}

std::string LowerExtOf(const std::string &path) {
    const auto dot = path.find_last_of('.');
    if (dot == std::string::npos)
        return {};
    std::string e = path.substr(dot);
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return e;
}

void DocumentOpenService::Initialize(SessionRegistry *registry) { m_registry = registry; }

/**
 * @brief 注册文档 Handler（扩展名 → 处理器）
 * @param ext 文档扩展名（如 ".character"）
 * @param kind 文档类型（如 SessionKind::CharacterPreview）
 * @param parse  阶段 1：解析（文件 → 中间表示，纯 CPU，不建 GPU 资源）
 * @param build  阶段 2：提交构建（帧内安全点，调用对应构建器/编排器）
 * @date 2026-12-04
 */
void DocumentOpenService::RegisterHandler(const std::string &ext, SessionKind kind,
                                          std::function<bool(EditorSession &)> parse,
                                          std::function<bool(EditorSession &)> build) {
    std::string e = ext;
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (e.empty() || e[0] != '.')
        e = "." + e;
    SessionHandler handler;
    handler.ext = e;
    handler.kind = kind;
    handler.parse = std::move(parse);
    handler.build = std::move(build);
    m_handlers[e] = std::move(handler);

    auto *context = m_registry ? m_registry->GetContext() : nullptr;
    if (context && context->Logging)
        context->Logging->Info("[Document] handler registered: {} -> kind={}", e, static_cast<int>(kind));
}

std::vector<std::string> DocumentOpenService::GetRegisteredExtensions() const {
    std::vector<std::string> exts;
    exts.reserve(m_handlers.size());
    for (const auto &kv : m_handlers)
        exts.push_back(kv.first);
    std::sort(exts.begin(), exts.end());
    return exts;
}

/**
 * @brief 打开文档（异步队列化，帧同步点消费，避免 UI 相位里建资源）
 * @param path 文档路径（如 "assets/character/hero.character"）
 * @return bool 是否成功入队（真正打开在 `ProcessPendingOpens`）
 * @date 2026-12-04
 */
bool DocumentOpenService::Open(const std::string &path) {
    if (!m_registry)
        return false;

    auto *context = m_registry->GetContext();
    const std::string abs = ResolveDocumentPath(path);
    const std::string ext = LowerExtOf(abs);

    if (m_handlers.find(ext) == m_handlers.end()) {
        if (context && context->Logging)
            context->Logging->Warn("[Document] 打开失败（未注册的格式）: {} (ext='{}')", abs, ext);
        return false;
    }

    // ── 身份去重（2026-12-05 S1，对齐 UE/Unity/Godot 的"已打开则置前"）──
    //   同一文件已打开 → 激活已有会话；仍在打开中（Queued/Opening）→ 忽略重复请求，
    //   绝不新建第二个会话（否则会出现两套 World / 两套实体）。
    if (const uint64_t existing = m_registry->FindSessionIdByPath(abs); existing != 0) {
        const EditorSession *slot = m_registry->Find(existing);
        if (slot && slot->IsOpening()) {
            if (context && context->Logging)
                context->Logging->Info("[Document] 已在打开中，忽略重复请求: {} (session={})", abs, existing);
            return false;
        }
        m_registry->Activate(existing);
        if (context && context->Logging)
            context->Logging->Info("[Document] 已打开 → 激活已有会话: id={} path={}", existing, abs);
        return true;
    }

    for (const auto &queued : m_pendingOpens) {
        if (queued == abs)
            return false; // 已在队列，避免重复打开
    }

    m_pendingOpens.push_back(abs);

    if (context && context->Logging)
        context->Logging->Info("[Document] open queued (deferred to sync point): {}", abs);

    return true;
}

void DocumentOpenService::ProcessPendingOpens() {
    if (m_pendingOpens.empty())
        return;
    std::vector<std::string> pending = std::move(m_pendingOpens);
    m_pendingOpens.clear();
    for (const auto &abs : pending)
        OpenImmediate(abs);
}

/**
 * @brief 立即打开文档（帧同步点内）：建会话 → 两段式 → 激活
 * @return uint64_t 会话 id（0 = 失败，会话已回滚）
 * @date 2026-12-04
 */
uint64_t DocumentOpenService::OpenImmediate(const std::string &absPath) {
    if (!m_registry)
        return 0;

    auto *context = m_registry->GetContext();
    const std::string ext = LowerExtOf(absPath);

    const auto it = m_handlers.find(ext);
    if (it == m_handlers.end()) {
        if (context && context->Logging)
            context->Logging->Info("[Document] no handler for '{}' (ext='{}') — 未注册的格式", absPath, ext);
        return 0;
    }

    // 安全网（S1）：队列里同路径出现两条时，第二条直接复用已有会话，不重复建会话/构建
    if (const uint64_t existing = m_registry->FindSessionIdByPath(absPath); existing != 0) {
        // [状态注记] 2026-12-05 的"延迟激活 / 就绪后自动切 Tab"已回退：打开**不激活**任何会话，
        //   在途的会话也只是存在，切换交给用户点击它的 Tab。
        if (const EditorSession *es = m_registry->Find(existing); es && es->IsOpening()) {
            if (context && context->Logging)
                context->Logging->Info("[Document] 打开去重（在途中，等待用户点击切换）: id={} path={}", existing,
                                       absPath);
            return existing;
        }
        m_registry->Activate(existing);
        if (context && context->Logging)
            context->Logging->Info("[Document] 打开去重：复用已有会话 id={} path={}", existing, absPath);
        return existing;
    }

    // 会话创建（World / SceneManager 由注册表负责，本类不碰）
    const uint64_t id = m_registry->CreateSession(it->second.kind, absPath,
                                                  std::filesystem::path(absPath).filename().string());
    EditorSession *slot = m_registry->FindMutable(id);
    if (!slot)
        return 0;

    // 两段式（C3）：先解析（纯 CPU），再提交构建（帧首相位安全点）
    if (!it->second.parse || !it->second.parse(*slot) || !it->second.build || !it->second.build(*slot)) {
        // 2026-12-05：失败 → 登记 UI 提示（编辑器弹窗）+ 回滚会话（Tab 不残留）
        m_registry->NotifySessionFailed(id, slot->displayName);
        m_registry->EraseSession(id);
        if (context && context->Logging)
            context->Logging->Error("[Document] 打开失败（解析/构建被拒）: {} — 具体原因见 handler 日志", absPath);
        return 0;
    }

    // 打开状态（S2）：handler 在 build 里把 `loading` 置 true = 异步在途 → Opening；
    //   否则视为同步完成 → Ready（文本类）。异步完成由消费方改回 Ready/Failed。
    slot->openState = slot->loading ? EditorSession::OpenState::Opening : EditorSession::OpenState::Ready;

    // ── 激活口径（2026-12-05 回退 + 2026-12-06 判据收窄）──
    //   2026-12-05：延迟激活（LIFO + 就绪自动切）当日回退 → "打开不激活"；
    //   2026-12-06：判据收窄为**"当前没有活跃会话"** —— 首次打开（或全部关闭后再打开）自动激活，
    //   已有活跃会话时仍不自动切换（不抢用户当前视图，保留 12-05 的稳定性收益）。
    //   为什么必须激活：未激活时 `WorldController` 未绑 World →
    //   `EditorBuilderUpload` 取 `GetRegistry()` 得 nullptr 直接返回
    //   （`EditorRenderBuilderSystems.cpp:80-83`）→ 桶不分发、无绘制、剔除数据恒 0。
    //   激活的是**会话**而非"就绪的内容"：场景实体的异步补建完成后再由
    //   `EditorSceneConstructSystem → OnSceneConstructReady` 把内容与环境接上。
    if (m_registry->GetActive() == nullptr) {
        m_registry->Activate(id);
        if (context && context->Logging)
            context->Logging->Info("[Document] 无活跃会话 → 自动激活: id={} path={}", id, absPath);
    } else if (context && context->Logging) {
        context->Logging->Info("[Document] 会话已创建（已有活跃会话，不自动切换，等用户点击 Tab）: id={} path={}", id,
                               absPath);
    }
    return id;
}

} // namespace EditorDocs
