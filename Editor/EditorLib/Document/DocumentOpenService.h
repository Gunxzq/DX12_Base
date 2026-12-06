#pragma once

// ============================================================================
// DocumentOpenService — 文档**打开调度**（2026-12-05 从 `EditorDocumentManager` 抽出）
//
// 用户定案（任务2）：`EditorDocumentManager` 首先是会话管理器，其次是"双击之后的被调用方"。
//   本类只负责后者这一块：
//     · `Open(path)`：**排队**（绝不在 UI/渲染相位里建资源 —— 见 EditorDocumentModel.md §4.5.0-b）
//     · `ProcessPendingOpens()`：帧同步点消费队列
//     · `OpenImmediate(...)`：建会话（交给 `SessionRegistry`）→ 调 handler 的 **parse → build** 两段式
//     · handler 表：扩展名 → { kind, parse, build }（VS Code 式注册）
//
// 本类**不认识任何资产类型、不认识任何编排器**：
//   "`.character` 怎么解析、怎么构建"由 CharacterEditor 等**消费方自己注册**进来。
//   本轮先把分派机制抽干净；各编辑器的 handler 下沉是下一步（类型化构建暂留在门面类里）。
//
// 依赖方向：`DocumentOpenService` → `SessionRegistry`（单向，反之不存在）。
// ============================================================================

#include "EditorSession.h"

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace EditorDocs {

class SessionRegistry;

/// 文档路径解析（虚拟绝对 / 相对路径 → 物理绝对路径；虚拟根 = 项目根）
std::string ResolveDocumentPath(const std::string &path);

/// 小写扩展名（含点；无扩展名返回空串）
std::string LowerExtOf(const std::string &path);

// ========================================================================
// 扩展名 → 处理器（VS Code 式，2026-12-03 / 两段式 C3）
// ========================================================================
struct SessionHandler {
    std::string ext; ///< 小写带点：".character"
    SessionKind kind = SessionKind::Unknown;
    /// 阶段 1 — **解析**（纯 CPU；返回 false = 不可打开）。只做"文件 → 中间表示"：
    ///   不建 GPU 资源、不提交构建；中间表示落在会话上（如 `asset.parsed`）供阶段 2 复用。
    std::function<bool(EditorSession &)> parse;
    /// 阶段 2 — **提交构建**（帧首相位安全点）。这里才调用对应构建器/编排器。
    std::function<bool(EditorSession &)> build;
};

class DocumentOpenService {
public:
    /// @param registry 会话注册表（创建/回滚/激活会话都通过它；本类不直接持有会话表）
    void Initialize(SessionRegistry *registry);

    /// 注册 handler（扩展名大小写不敏感、自动补前导点）
    void RegisterHandler(const std::string &ext, SessionKind kind, std::function<bool(EditorSession &)> parse,
                         std::function<bool(EditorSession &)> build);
    bool HasHandler(const std::string &ext) const { return m_handlers.find(ext) != m_handlers.end(); }
    std::vector<std::string> GetRegisteredExtensions() const;

    /// 打开文档（**排队**，帧同步点消费；未注册的扩展名直接拒绝）
    bool Open(const std::string &path);

    /// 帧同步点处理（Editor 在 Immediate 回调里每帧调用一次：帧首、各相位之前）
    void ProcessPendingOpens();

private:
    /// 帧同步点内的实际打开：建会话 → 两段式 parse/build → 激活；失败则回滚会话
    uint64_t OpenImmediate(const std::string &absPath);

    SessionRegistry *m_registry = nullptr;
    std::vector<std::string> m_pendingOpens; ///< 待打开队列（避免 UI 相位里建资源）
    std::unordered_map<std::string, SessionHandler> m_handlers; ///< 扩展名 → 处理器
};

} // namespace EditorDocs
