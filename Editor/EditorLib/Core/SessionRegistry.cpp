#include "SessionRegistry.h"

// ============================================================================
// SessionRegistry 的实现（2026-12-05 从 `EditorDocumentManager.cpp` 搬迁，行为逐字保留）
//
// 搬迁原则：只搬"会话管理"这一块 —— 会话表、生命周期、每会话 World/SceneManager、
//   归属登记、场景标签对齐、预览实体卸载。**没有**任何资产类型分支、没有编排器调用。
// ============================================================================

#include "Boot/GameContext.h"
#include "ECS/Core/Registry.h"
#include "ECS/World.h"             // W1：会话级 World
#include "Renderer/PipelineLayer/RenderSlotCache.h"
#include "Renderer/Scene/LightManager/LightManager.h" // 会话 RenderScene 注入（否则渲染相位空指针闪退）
#include "Scene/SceneManager.h"                       // W1：会话级 SceneManager

#include <algorithm> // std::transform（路径键小写化）
#include <cctype>    // std::tolower
#include <filesystem>
#include <memory>
#include <utility>

namespace EditorDocs {

using namespace DX12Engine;

// ========================================================================
// 为"会话自己的" SceneManager 补齐 RenderScene 注入（P2 崩溃修复，2026-12-04）
//
// 为什么必须有：`SceneManager::Initialize` 只 `make_unique<RenderScene>()`（空壳，
//   `RenderScene::m_lightMgr` 等全为 null），这些指针原本只在 **Bootstrap 里给默认
//   SceneManager** 注入一次（Bootstrap.cpp:655 起）。会话新建的 SceneManager 若跳过这一步，
//   P2b 把它绑到 `m_context->SceneMgr` 后，渲染相位 `EditorRenderPipelineSystems.cpp:395`
//   会直接 `GetRenderScene()->GetLightManager()->GetLightCBAddress()` → 空指针成员访问闪退
//   （栈顶落在被内联的 `LightManager.h:156`）。`SceneManager::SetWorld` 的注释里已记录过同一坑。
//
// 注入项与 Bootstrap 对齐：LightManager（单例）+ DescriptorHeaps + DeviceContext。
//   ReflectionProbeManager / AmbientOcclusionManager：GameContext 未暴露、也无可用单例入口，
//   且当前**没有消费点**（`GetReflectionProbeManager/GetAmbientOcclusionManager` 全工程零调用），
//   故留空；将来启用时由 Editor 注入（届时需要把这两个管理器指针透传进来）。
// ========================================================================
namespace {
void ConfigureSessionRenderScene(DX12Engine::Scene::SceneManager *sceneMgr, DX12Engine::Boot::GameContext *ctx) {
    if (!sceneMgr)
        return;
    if (ctx && ctx->RenderSlotCache)
        sceneMgr->SetRenderSlotCache(ctx->RenderSlotCache);

    auto *rs = sceneMgr->GetRenderScene();
    if (!rs)
        return;
    rs->SetLightManager(&DX12Engine::Renderer::LightManager::GetInstance());
    if (ctx) {
        rs->SetDescriptorHeaps(ctx->DescriptorHeaps);
        rs->SetDeviceContext(ctx->DeviceContext);
    }
}
} // namespace

void SessionRegistry::Initialize(DX12Engine::Boot::GameContext *context,
                                 DX12Engine::Scene::SceneManager *defaultSceneMgr) {
    m_context = context;
    // 默认场景管理器可能先于 Initialize 注入（`SetDefaultSceneMgr`），此处只在显式给出时覆盖
    if (defaultSceneMgr)
        m_defaultSceneMgr = defaultSceneMgr;
}

// ========================================================================
// 身份去重（2026-12-05 S1）：路径键 + 反向查找
//   为什么要归一化：Windows 文件系统大小写不敏感、分隔符可混用、路径可能带 `..`——
//   直接用原串比较会把"同一个文件"当成两份，从而重复建会话（两套 World / 两套实体）。
//   键只用于**比较**；会话里保存的仍是原始绝对路径（显示名与日志用原样）。
// ========================================================================
std::string SessionRegistry::MakePathKey(const std::string &absPath) {
    if (absPath.empty())
        return {};
    std::string key = std::filesystem::path(absPath).lexically_normal().generic_string();
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return key;
}

uint64_t SessionRegistry::FindSessionIdByPath(const std::string &absPath) const {
    const std::string key = MakePathKey(absPath);
    if (key.empty())
        return 0;
    auto it = m_pathIndex.find(key);
    if (it == m_pathIndex.end())
        return 0;
    // 索引必须与会话表一致：表里没有就当未打开（防御脏索引）
    return m_sessions.find(it->second) != m_sessions.end() ? it->second : 0;
}

// ========================================================================
// 会话创建
// ========================================================================

void SessionRegistry::AttachSessionWorld(EditorSession &slot) {
    slot.world = std::make_shared<DX12Engine::ECS::World>();
    slot.world->Initialize();
    slot.sceneMgr = std::make_shared<DX12Engine::Scene::SceneManager>();
    slot.sceneMgr->Initialize(slot.world.get());
    if (m_context && m_context->RenderSlotCache)
        slot.sceneMgr->SetRenderSlotCache(m_context->RenderSlotCache);
    // 关键：补齐 RenderScene 注入（LightManager/Heaps/Device）—— 缺它渲染相位会空指针闪退
    ConfigureSessionRenderScene(slot.sceneMgr.get(), m_context);
}

uint64_t SessionRegistry::CreateSession(SessionKind kind, const std::string &absPath,
                                        const std::string &displayName) {
    const uint64_t id = m_nextId++;

    EditorSession doc;
    doc.id = id;
    doc.kind = kind;
    doc.path = absPath;
    doc.displayName = displayName;

    // 先登记占位：handler 内部会启动异步加载，回调按 id 找回会话
    m_sessions.emplace(id, std::move(doc));
    EditorSession &slot = m_sessions[id];
    m_pathIndex[MakePathKey(absPath)] = id; // 身份索引（S1）：同路径再次打开时命中本会话

    // ── W1（2026-12-04 用户方案）：会话级 World + SceneManager 成对创建 ──
    //   "切换场景 = 换 SceneManager 引用"，所以每个会话必须拥有独立实例；
    //   该会话的实体（角色预览 / 资产预览）落在这个 World 里，与其它会话互不干扰。
    //   注：文本类会话不产生实体，不建世界（避免白建一份 RenderScene 渲染上下文）。
    if (slot.kind != SessionKind::Text)
        AttachSessionWorld(slot);

    return id;
}

void SessionRegistry::EraseSession(uint64_t id) {
    // 打开失败回滚：只摘表，不触发全局绑定回退、不发激活回调（会话从未激活过）
    auto it = m_sessions.find(id);
    if (it == m_sessions.end())
        return;
    // 2026-12-05 加固：延迟激活后"加载中手动点过 Tab"会让失败会话也变成活跃会话 →
    //   必须先回退全局绑定并清活跃 id，否则 `m_context->SceneMgr` 会指向已释放的 SceneManager（悬空）。
    if (m_context && it->second.sceneMgr && m_context->SceneMgr == it->second.sceneMgr.get())
        m_context->SceneMgr = m_defaultSceneMgr;
    if (m_activeId == id)
        m_activeId = 0;
    {
        const std::string key = MakePathKey(it->second.path);
        auto idx = m_pathIndex.find(key);
        if (idx != m_pathIndex.end() && idx->second == id)
            m_pathIndex.erase(idx);
    }
    m_sessions.erase(it);
}

uint64_t SessionRegistry::CreateSceneSession(const std::string &absPath, uint64_t sceneId) {
    const uint64_t id = m_nextId++;

    EditorSession doc;
    doc.id = id;
    doc.sceneId = sceneId;
    doc.kind = SessionKind::Scene;
    doc.path = absPath;
    // Tab 标题沿用旧 `SceneTab::name` 的口径：文件名去扩展名（`city.json` → `city`）。
    //   T2 起 Tab 标题直接取本字段，若用 filename() 会把 `.json` 带进 Tab 栏与保存确认弹窗。
    doc.displayName = std::filesystem::path(absPath).stem().string();

    m_sessions.emplace(id, std::move(doc));
    EditorSession &slot = m_sessions[id];
    m_pathIndex[MakePathKey(absPath)] = id; // 身份索引（S1）：场景会话同样可被"按路径"查到

    // 场景会话同样拥有自己的世界（与资产会话一致）：实体将落在它自己的 World 里，
    //   跨会话隔离**完全由 World 承担**（实体级场景标签已退役，2026-12-05）。
    AttachSessionWorld(slot);

    if (m_context && m_context->Logging)
        m_context->Logging->Info("[Session] 场景会话已创建: id={} sceneId={} path={}", id, sceneId, absPath);
    return id;
}

void SessionRegistry::DestroySession(uint64_t sessionId) {
    auto it = m_sessions.find(sessionId);
    if (it == m_sessions.end())
        return;

    // 若它正绑在全局指针上：先回退默认，再让它随 shared_ptr 释放
    if (m_context && it->second.sceneMgr && m_context->SceneMgr == it->second.sceneMgr.get())
        m_context->SceneMgr = m_defaultSceneMgr;

    DespawnPreview(it->second);
    if (m_context && m_context->Logging)
        m_context->Logging->Info("[Session] 销毁会话: id={} kind={} path={}", sessionId,
                                 static_cast<int>(it->second.kind), it->second.path);
    {
        const std::string pathKey = MakePathKey(it->second.path);
        auto idx = m_pathIndex.find(pathKey);
        if (idx != m_pathIndex.end() && idx->second == sessionId)
            m_pathIndex.erase(idx);
    }
    m_sessions.erase(it);

    // 关 Tab = 销毁会话（T2/T3）：若销毁的正是活跃会话，必须清掉 m_activeId ——
    //   否则 `GetActive()` 会返回一个已不在表里的 id（左右面板按悬空 id 找会话 → 回退默认内容）。
    //   这里**不触发** m_onActivated：场景 Tab 的切换由 `SceneEditor::ApplyTabState` 负责绑定，
    //   若在此回调一次 nullptr，会把刚绑好的邻居会话又打回默认实例。下一次 Activate 会自愈。
    if (m_activeId == sessionId)
        m_activeId = 0;
}

// ========================================================================
// 活跃切换与关闭
// ========================================================================

void SessionRegistry::Activate(uint64_t id) {
    if (m_sessions.find(id) == m_sessions.end())
        return;
    // 2026-12-05 修复：切会话**不再销毁**上一个会话的预览实体。
    //   此前这里是 `DespawnPreview(prev->second)`：从角色 Tab 切走 → 实体被 Destroy 且
    //   `previewEntities` 清空，而切回时 `openState` 已是 Ready → **没有任何重建路径**
    //   → 角色永久不回来（表现为"新开文件 Tab 来回切换闪动/消失"）。
    //   现在每会话独立 World：视口只渲染**活跃会话**的 Registry（全局 `SceneMgr` 已切到它），
    //   非活跃会话的实体天然不可见 → "切走"只需换绑定，不需要销毁。
    //   实体销毁归 `Close` / `DestroySession`（会话真正结束）。
    m_activeId = id;

    // ── W1：切换全局 SceneMgr 引用 ──
    //   用户方案："切换场景只需要换 SceneManager 实例的引用"，因此所有
    //   `m_context->SceneMgr->GetRegistry()` 消费者（33 处）自动跟随，无需逐点改动。
    if (m_context) {
        auto &active = m_sessions[id];
        if (active.sceneMgr)
            m_context->SceneMgr = active.sceneMgr.get();
    }

    // 会话激活：不再需要对齐实体场景标签 —— 每会话一个 World，实体天然属于本会话
    if (m_onActivated)
        m_onActivated(&m_sessions[id]);
}

// ========================================================================
// 打开失败提示（2026-12-05）
//
//   [状态注记] 2026-12-05 曾实现"延迟激活 + 加载完成自动切 Tab"，因 **Tab 切换不稳定已回退**。
//   现行口径 = **打开不激活**：会话/Tab 只出现，切换完全交给用户点击；
//   失败则弹窗提示一次 + 由调用方销毁该会话（Tab 一并消失，视口留在原会话）。
// ========================================================================
void SessionRegistry::NotifySessionFailed(uint64_t id, const std::string &displayName) {
    if (id == 0)
        return;
    m_failedOpenId = id;
    m_failedOpenName = displayName;
}

bool SessionRegistry::ConsumeFailedOpenNotice(uint64_t &outSessionId, std::string &outDisplayName) {
    if (m_failedOpenId == 0)
        return false;
    outSessionId = m_failedOpenId;
    outDisplayName = m_failedOpenName;
    m_failedOpenId = 0;
    m_failedOpenName.clear();
    return true;
}

void SessionRegistry::Close(uint64_t id) {
    auto it = m_sessions.find(id);
    if (it == m_sessions.end())
        return;
    // 先用**本会话自己的** Registry 卸实体（此时全局 SceneMgr 可能指向别的会话）
    DespawnPreview(it->second);
    if (m_activeId == id) {
        m_activeId = 0;
        // W1：回退到默认场景管理器 —— 全局 `SceneMgr` 被 33 处每帧读取，不能留悬空指针
        if (m_context && m_defaultSceneMgr)
            m_context->SceneMgr = m_defaultSceneMgr;
        if (m_onActivated)
            m_onActivated(nullptr);
    }
    {
        const std::string pathKey = MakePathKey(it->second.path);
        auto idx = m_pathIndex.find(pathKey);
        if (idx != m_pathIndex.end() && idx->second == id)
            m_pathIndex.erase(idx);
    }
    m_sessions.erase(it);
}

const EditorSession *SessionRegistry::GetActive() const {
    auto it = m_sessions.find(m_activeId);
    return it == m_sessions.end() ? nullptr : &it->second;
}

const EditorSession *SessionRegistry::Find(uint64_t id) const {
    auto it = m_sessions.find(id);
    return it == m_sessions.end() ? nullptr : &it->second;
}

EditorSession *SessionRegistry::FindMutable(uint64_t id) {
    auto it = m_sessions.find(id);
    return it == m_sessions.end() ? nullptr : &it->second;
}

// ========================================================================
// 归属登记与运行时对齐
// ========================================================================

// 构建系统回报（2026-12-04）：实体已由场景同一条 ECS 创建路径建好并打好场景标签，
//   会话侧只做归属登记 + MarkDirty + 相机聚焦。
void SessionRegistry::OnEntitiesBuilt(uint64_t ownerSessionId, const std::vector<uint64_t> &entities) {
    auto it = m_sessions.find(ownerSessionId);
    if (it == m_sessions.end())
        return;
    if (entities.empty()) {
        if (m_context && m_context->Logging)
            m_context->Logging->Warn("[Session] 构建回报为空: doc={}", it->second.displayName);
        return;
    }

    it->second.asset.previewEntity = entities.front();
    it->second.asset.previewEntities = entities;

    // [W1 下沉] 默认方向光已迁到 `CharacterEditor::OnConstructReady`（灯属"该 World 的策略"，
    //   不是会话属性；且那里用的是**会话自己的** Registry，不依赖全局指针的当前指向）。

    if (m_context && m_context->RenderSlotCache)
        m_context->RenderSlotCache->MarkDirty();
    if (m_onPreviewSpawned)
        m_onPreviewSpawned(it->second.asset.previewEntity);
    if (m_context && m_context->Logging)
        m_context->Logging->Info("[Session][ECS] entity created by builder: entity={} count={} doc={}",
                                 it->second.asset.previewEntity, entities.size(), it->second.displayName);
}

// [2026-12-05 退役] `RefreshActiveSceneTag`：原先把预览实体的 `SceneTagComponent.sceneId`
//   对齐到活跃场景 id（构建器按 sceneId 过滤，旧 tab-id 会让实体整条被滤掉）。
//   每会话一个 World 之后，实体天然属于本会话 —— 标签与对齐逻辑一并删除。

// ========================================================================
// 预览实体卸载
// ========================================================================

void SessionRegistry::DespawnPreview(EditorSession &doc) {
    if (doc.asset.previewEntities.empty() && doc.asset.previewEntity == 0)
        return;
    if (m_context) {
        // W1：优先用**会话自己的** Registry —— 全局 `SceneMgr` 可能指向其它会话，
        //   用错 Registry 会去别的世界里找这个 handle（entity 跨 Registry 会重复）。
        auto *registry = doc.sceneMgr
                             ? doc.sceneMgr->GetRegistry()
                             : (m_context->SceneMgr ? m_context->SceneMgr->GetRegistry() : nullptr);
        if (registry) {
            // P3：按文档归属批量卸载（构建器可产多个实体；旧单实体字段兼容保留）
            if (!doc.asset.previewEntities.empty()) {
                for (uint64_t handle : doc.asset.previewEntities)
                    registry->DestroyEntity(static_cast<ECS::Entity>(handle));
            } else {
                registry->DestroyEntity(static_cast<ECS::Entity>(doc.asset.previewEntity));
            }
        }
        if (m_context->RenderSlotCache)
            m_context->RenderSlotCache->MarkDirty();
    }
    if (m_context && m_context->Logging) {
        const size_t count = doc.asset.previewEntities.empty() ? 1u : doc.asset.previewEntities.size();
        m_context->Logging->Info("[Session] preview entities removed: doc={} count={}", doc.displayName, count);
    }
    doc.asset.previewEntities.clear();
    doc.asset.previewEntity = 0;
}

} // namespace EditorDocs
