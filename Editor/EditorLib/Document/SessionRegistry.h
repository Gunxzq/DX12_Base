#pragma once

// ============================================================================
// SessionRegistry — 编辑器**会话管理器**（2026-12-05 从 `EditorDocumentManager` 抽出）
//
// 用户定案（任务2）：它首先是**会话管理器**，其次才是"双击之后的被调用方"。
//   本轮把两块职责分开：
//     · 本类 = 会话管理（会话表 + 生命周期 + 归属登记 + 每会话 World）
//     · `DocumentOpenService` = 打开调度（排队 → 帧同步点 → 两段式 parse/build 分派）
//
// 本类**不认识任何资产类型、不认识任何编排器**：
//   不做解析、不提交构建、不 include `Scene/*TaskOrchestrator.h`。
//   于是"新增一种可打开格式"不需要动这里 —— 那是各编辑器注册 handler 的事。
//
// 职责清单：
//   · 会话表：CreateSession / CreateSceneSession / EraseSession / DestroySession / Close
//   · 活跃切换：Activate（含"活跃会话 ↔ 全局 `GameContext::SceneMgr` 引用"的绑定与回退）
//   · 每会话 World + SceneManager 的成对创建（2026-12-05 Step 3：不再需要 RenderScene 指针注入——
//     渲染侧基础设施由 GameContext 提供、管理器为进程级服务）
//   · 构建产物归属登记：OnEntitiesBuilt（登记 + MarkDirty + 相机聚焦回调）
//   · 预览实体卸载：DespawnPreview（内部私有，**仅** Close/Destroy 复用；
//     2026-12-05 起 Activate 不再卸载 —— 切会话只换绑定，销毁归会话结束）
// ============================================================================

#include "EditorSession.h"

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Boot {
class GameContext;
}
namespace DX12Engine::Scene {
class SceneManager;
}
namespace DX12Engine::World {
class WorldController;
}

namespace EditorDocs {

class SessionRegistry {
public:
    /// @param context 引擎上下文；控制器为 CORE 单例，不再由会话持有
    void Initialize(DX12Engine::Boot::GameContext *context,
                    DX12Engine::World::WorldController *defaultSceneMgr = nullptr);

    // ── 会话创建 / 销毁 ────────────────────────────────────────────────

    /// 创建一个会话（`kind != Text` 时成对创建它自己的 `World` + `SceneManager`）。
    ///   @param absPath 已解析的绝对路径；@param displayName Tab 标题
    ///   @return 会话 id（0 = 失败）
    uint64_t CreateSession(SessionKind kind, const std::string &absPath, const std::string &displayName);

    /// 打开失败回滚：只把占位会话从表里摘掉（**不**触发全局绑定回退与激活回调）
    void EraseSession(uint64_t id);

    /// 场景会话（`.scene`）：displayName 取文件名去扩展名（`city.json` → `city`）
    uint64_t CreateSceneSession(const std::string &absPath, uint64_t sceneId);

    /// 销毁会话（关 Tab）：活跃会话被销毁时回退默认 SceneMgr；不触发激活回调
    void DestroySession(uint64_t sessionId);

    // ── 身份去重（2026-12-05 S1）──────────────────────────────────────

    /// 会话身份键：路径的**比较用**归一化（通用分隔符 + 词法归一 + ASCII 小写）。
    ///   **只用于去重比较**，不改变会话里保存的原始路径（显示名/日志仍用原样路径）。
    static std::string MakePathKey(const std::string &absPath);

    /// 按路径查会话 id（0 = 该文件当前未打开）。
    ///   覆盖两条创建路径：`CreateSession`（文档/资产）与 `CreateSceneSession`（场景）。
    uint64_t FindSessionIdByPath(const std::string &absPath) const;

    // ── 活跃与查询 ────────────────────────────────────────────────────

    void Activate(uint64_t id);
    void Close(uint64_t id);

    const EditorSession *GetActive() const;
    const EditorSession *Find(uint64_t id) const;
    /// 可写查找（会话字段写入用；`unordered_map` 节点式容器，指针插入不失效）
    EditorSession *FindMutable(uint64_t id);
    const std::unordered_map<uint64_t, EditorSession> &GetAll() const { return m_sessions; }
    uint64_t GetActiveId() const { return m_activeId; }

    // ── 打开失败提示（2026-12-05）────────────────────────────────────
    //   [状态注记] "延迟激活 + 加载完成自动切 Tab"已回退（Tab 切换不稳定）；
    //   现行口径 = **打开不激活**（新 Tab 只出现，切换交由用户点击），失败则弹窗 + 销毁会话。
    void NotifySessionFailed(uint64_t id, const std::string &displayName);
    /// UI 取走失败提示（取一次即清，0 = 无待提示）
    bool ConsumeFailedOpenNotice(uint64_t &outSessionId, std::string &outDisplayName);

    // ── 运行时维护 ────────────────────────────────────────────────────

    /// 构建系统回报实体：只做归属登记（`asset.previewEntity/previewEntities`）+ MarkDirty + 相机聚焦
    void OnEntitiesBuilt(uint64_t ownerSessionId, const std::vector<uint64_t> &entities);

    // ── 回调与依赖注入 ────────────────────────────────────────────────

    void SetOnDocumentActivated(std::function<void(const EditorSession *)> cb) { m_onActivated = std::move(cb); }
    void SetOnPreviewSpawned(std::function<void(uint64_t)> cb) { m_onPreviewSpawned = std::move(cb); }

    DX12Engine::Boot::GameContext *GetContext() const { return m_context; }

private:
    /// 创建会话自己的 World（控制器是 CORE 单例，会话不再持有）
    void AttachSessionWorld(EditorSession &slot);

    /// 按会话归属卸载预览实体（优先用**会话自己的** Registry）
    void DespawnPreview(EditorSession &doc);

    DX12Engine::Boot::GameContext *m_context = nullptr;
    /// 默认场景管理器（活跃会话被销毁时的回退目标）；缺省取 `context->SceneMgr`
    DX12Engine::World::WorldController *m_defaultSceneMgr = nullptr;

    std::unordered_map<uint64_t, EditorSession> m_sessions;
    /// 路径键（`MakePathKey`）→ 会话 id：身份去重用。随 Create*/Erase/Destroy/Close 同步维护。
    std::unordered_map<std::string, uint64_t> m_pathIndex;
    uint64_t m_activeId = 0;
    uint64_t m_nextId = 1;
    uint64_t m_failedOpenId = 0;        ///< 最近一次失败的打开请求（UI 弹窗用；0 = 无）
    std::string m_failedOpenName;       ///< 失败会话的显示名（弹窗文案）

    std::function<void(const EditorSession *)> m_onActivated;
    std::function<void(uint64_t)> m_onPreviewSpawned; ///< 预览实体生成后的回调（相机 Frame 到内容）
};

} // namespace EditorDocs
