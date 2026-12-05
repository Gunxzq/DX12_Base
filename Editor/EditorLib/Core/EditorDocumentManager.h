#pragma once

// ============================================================================
// EditorDocumentManager — 文档系统**门面**（2026-12-05 拆解后）
//
// 用户定案（任务2）：它首先是**会话管理器**，其次是"双击之后的被调用方"。
//   本轮把这两块抽成独立类，本类退化为门面，保持既有调用点（Editor / EditorLayout /
//   SceneEditor / CharacterEditor）**一行都不用改**：
//     · `SessionRegistry`      —— 会话表、生命周期、每会话 World、归属登记（**不认识编排器**）
//     · `DocumentOpenService`  —— 打开排队、帧同步点消费、扩展名 → handler 两段式分派
//
// 本类仍暂时保留的（下一步再下沉）：
//   `Parse/BuildTextSession`、`SelectClip` —— "哪类文件怎么解析/怎么建"的知识，最终归各编辑器 handler。
//   **角色已下沉（2026-12-05）**：`.character` 的 parse/build、构造完成 system、装配实现
//   （`CharacterEditor::Construct`）都归 `CharacterEditor`；本类不再持有角色编排器。
//   **资产预览链路已整体拆除（2026-12-05）**：`AssetPreviewTaskOrchestrator`、预览 handler 注册、
//   预览 sink、`OnPreviewConstructReady` 一并删除；预览待重新规划后再接入。
// ============================================================================

#include "DocumentOpenService.h"
#include "EditorSession.h"
#include "SessionRegistry.h"

#include "Resource/Character/CharacterData.h"
#include "Resource/Struct/ClipHandle.h"
#include "Resource/Struct/GeometryHandle.h"
#include "Resource/Struct/SkeletonHandle.h"
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <utility> // std::move（转发回调）
#include <vector>

namespace DX12Engine::Boot {
class GameContext;
}
namespace DX12Engine::Scene {
class SceneManager;
} // namespace DX12Engine::Scene

namespace EditorDocs {

class EditorDocumentManager {
public:
    void Initialize(DX12Engine::Boot::GameContext *context); // 初始化注册表 + 注册内置 handler

    // ── 打开调度（转发到 DocumentOpenService）────────────────────────
    /// 打开服务本体：各编辑器在自己初始化时用它注册 handler（`.character` 归 CharacterEditor）
    DocumentOpenService &OpenService() { return m_openService; }

    void RegisterHandler(const std::string &ext, SessionKind kind, std::function<bool(EditorSession &)> parse,
                         std::function<bool(EditorSession &)> build);
    bool HasHandler(const std::string &ext) const { return m_openService.HasHandler(ext); }
    std::vector<std::string> GetRegisteredExtensions() const { return m_openService.GetRegisteredExtensions(); }
    bool Open(const std::string &path) { return m_openService.Open(path); }
    void ProcessPendingOpens() { m_openService.ProcessPendingOpens(); }

    // ── 会话管理（转发到 SessionRegistry）────────────────────────────
    uint64_t CreateSceneSession(const std::string &scenePath, uint64_t sceneId);
    void DestroySession(uint64_t sessionId) { m_registry.DestroySession(sessionId); }
    void OnEntitiesBuilt(uint64_t ownerSessionId, const std::vector<uint64_t> &entities) {
        m_registry.OnEntitiesBuilt(ownerSessionId, entities);
    }
    void Activate(uint64_t id) { m_registry.Activate(id); }
    void Close(uint64_t id) { m_registry.Close(id); }
    void EraseSession(uint64_t id) { m_registry.EraseSession(id); }

    // ── 打开失败提示（2026-12-05）：失败会话弹窗通知一次（延迟激活已回退）──
    void NotifySessionFailed(uint64_t id, const std::string &displayName) {
        m_registry.NotifySessionFailed(id, displayName);
    }
    bool ConsumeFailedOpenNotice(uint64_t &outSessionId, std::string &outDisplayName) {
        return m_registry.ConsumeFailedOpenNotice(outSessionId, outDisplayName);
    }

    const EditorSession *GetActive() const { return m_registry.GetActive(); }
    const EditorSession *Find(uint64_t id) const { return m_registry.Find(id); }
    EditorSession *FindMutable(uint64_t id) { return m_registry.FindMutable(id); }
    const std::unordered_map<uint64_t, EditorSession> &GetAll() const { return m_registry.GetAll(); }

    void SetOnDocumentActivated(std::function<void(const EditorSession *)> cb) {
        m_registry.SetOnDocumentActivated(std::move(cb));
    }
    void SetOnPreviewSpawned(std::function<void(uint64_t)> cb) { m_registry.SetOnPreviewSpawned(std::move(cb)); }
    void SetDefaultSceneMgr(DX12Engine::Scene::SceneManager *mgr) { m_registry.SetDefaultSceneMgr(mgr); }

    // ── 角色专属操作（下一步随 handler 下沉到 CharacterEditor）────────
    /// 切换 Character 会话的剪辑（属性卡调用）：加载 .anim → 写回会话 + 预览实体的 SkinnedComponent
    bool SelectClip(uint64_t sessionId, size_t clipIndex);

private:
    DX12Engine::Boot::GameContext *Context() const { return m_registry.GetContext(); }
    std::string ResolvePath(const std::string &path) const;

    // ── 类型化 handler（本轮暂留，下一步下沉给各编辑器）──────────────
    /// 阶段 1：文本 / 配置类会话的可读性检查（不读内容）
    bool ParseTextSession(EditorSession &session);
    /// 阶段 2：读入文本内容（上限 512KB，超限置截断标记）
    bool BuildTextSession(EditorSession &session);

    SessionRegistry m_registry;        ///< 会话管理器（会话表 / 生命周期 / 归属登记）
    DocumentOpenService m_openService; ///< 打开调度（队列 / handler 表 / 两段式分派）
};

} // namespace EditorDocs
