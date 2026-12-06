#pragma once

#include "Document/SceneSessionData.h" // 场景会话状态（分层：产物数据 + 资产上下文 + 视图状态）

#include "ECS/World.h" // 每场景独立 World（2026-12-03）：unique_ptr 成员需要完整类型
#include "Renderer/World/Construct/TaskOrchestrator/SceneTaskOrchestrator.h" // 场景专用编排器（本编辑器持有：消费方拥有自己的编排器）
#include "Renderer/World/WorldController.h"
#include "Resource/Core/GpuHandlePool.h"
#include "Resource/Struct/GeometryHandle.h"
#include "Resource/Struct/MaterialHandle.h"
#include "ThirdParty/imgui/imgui.h"
#include <DirectXMath.h>
#include <filesystem>
#include <memory>
#include <optional> // SceneSnapshot::blockConfig（阶段 0d）
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Scene {
struct SceneConstructData;
}
namespace DX12Engine::Scheduler {
struct MessageContext;
}

// 文档模型（容器化）：Viewport 是容器 —— 有资产文档时即便没有场景 Tab 也要出画面
namespace EditorDocs {
class EditorDocumentManager;
class DocumentOpenService; // 统一打开入口（本编辑器在此注册 .scene/.json handler）
struct EditorSession;      // T2：场景 Tab = 会话（Tab 列表从会话表派生）
} // namespace EditorDocs

// ========================================================================
// SceneEditor — 编辑器场景管理器
//
// 组合包装 SceneManager，提供编辑器特有的场景管理能力：
//   - 实体描述缓存（EntityDesc 用于导出）
//   - 注册 EditorSceneConstructSystem（响应 GeneratorTaskCompleteEvent）
//   - 场景文件保存/导出（JSON 序列化）
//
// 注意：场景加载是 AssetManager 的编排职责，SceneEditor 不负责加载。
//       它只提供实体管理的接口（CreateEntity），
//       由 SceneConstructSystem 在异步加载完成后调用。
// ========================================================================

class SceneEditor {
public:
    SceneEditor() = default;
    ~SceneEditor() = default;

    SceneEditor(const SceneEditor &) = delete;
    SceneEditor &operator=(const SceneEditor &) = delete;

    // ====================================================================
    // 初始化/销毁
    // ====================================================================

    /// 初始化（绑定被包装的 SceneManager，注册 GPU 资源释放回调）
    /// @param sceneMgr 由 Bootstrap 创建的 SceneManager 实例
    /// @param context  GameContext 指针
    void Initialize(DX12Engine::World::WorldController *sceneMgr, DX12Engine::Boot::GameContext *context);

    /// 销毁，清理所有实体和子场景
    void Shutdown();

    // ====================================================================
    // 包装方法（委托给 SceneManager）
    // ====================================================================

    /// 获取被包装的 SceneManager 指针（供 OutlinerPanel/EditorViewportInput 等使用）
    DX12Engine::World::WorldController *GetSceneManager() const { return m_sceneMgr; }

    /// 创建空实体（2026-12-05 Step 4a：实体 CRUD 直接走 World，SceneManager 只提供缓存失效通知）
    uint64_t CreateEntity() {
        auto *world = m_sceneMgr ? m_sceneMgr->GetWorld() : nullptr;
        if (!world)
            return UINT64_MAX;
        const uint64_t handle = static_cast<uint64_t>(world->CreateEntity());
        m_sceneMgr->NotifyWorldChanged();
        return handle;
    }

    /// 获取内部 Registry 指针（供 Builder 系统获取 ECS 上下文）
    DX12Engine::ECS::Registry *GetRegistry() const { return m_sceneMgr ? m_sceneMgr->GetRegistry() : nullptr; }

    // ====================================================================
    // 场景构造系统注册
    // ====================================================================

    /// 注册 EditorSceneConstructSystem（响应 GeneratorTaskCompleteEvent）
    void RegisterSceneConstructSystem();

    // ====================================================================
    // 场景生命周期管理
    // ====================================================================

    /// 获取当前活跃场景文件路径（T2b：直接读活跃场景会话，不再有本地副本）
    std::filesystem::path GetActiveScenePath() const;

    /// 检查当前是否有活跃场景
    bool HasActiveScene() const { return !GetActiveScenePath().empty(); }

    /// 保存当前活跃场景的快照到磁盘
    void CaptureCurrentViewState();

    // ====================================================================
    // 场景文件管理（编辑器特有）
    // ====================================================================

    /// 新建空白场景
    void NewScene(const std::string &name);

    /// 保存场景（序列化为 SceneDescription → JSON）
    void SaveScene();
    void SaveSceneAs(const std::filesystem::path &filePath);

    /// 获取当前场景文件路径（T2b：与会话 `path` 同一来源，不再单独维护）
    std::filesystem::path GetSceneFilePath() const;

    /// 检查场景是否有未保存的修改（读活跃场景会话的 dirty）
    bool IsDirty() const;
    void MarkDirty();
    void ClearDirty();

    /// 计算当前场景状态的内容 hash（关闭/退出时与加载时的 hash 对比判断是否有未保存修改）
    uint64_t ComputeSceneHash() const;

    /// 获取加载时存储的场景内容 hash
    uint64_t GetSceneHash() const { return m_sceneHash; }

    // ====================================================================
    // 多 Tab 管理
    // ====================================================================

    // [T2c 2026-12-04] `struct SceneTab` 已删除：Tab 就是会话（`EditorDocs::EditorSession`），
    //   不再维护第二套轻量结构体副本。

    /// 单场景快照（聚合场景环境数据 + 实体缓存 + 编辑器 UX 状态）
    ///
    /// 设计原则：
    ///   - 可序列化字段可写入磁盘缓存，跨会话恢复
    /// 2026-12-06：`SceneSnapshot` = `EditorDocs::SceneSessionData`（Core/SceneSessionData.h，分层会话状态）。
    ///   场景本身也是会话，会话内容需要持有它；这里保留别名 → 本类内所有调用点零改动。
    ///   旧 `.snapshot.json` 磁盘缓存已退役（序列化只走资产层 SceneLoader）。
    using SceneSnapshot = EditorDocs::SceneSessionData;

    /// [T2c 2026-12-04] `GetOpenTabs()` 已删除 —— Tab 就是会话，不再投影第二套结构。
    ///   容器侧只需要两个查询：有没有场景 Tab / 活跃场景名（路径走 `GetActiveScenePath()`）。
    bool HasSceneTabs() const { return !SceneSessions().empty(); }
    std::string GetActiveSceneName() const;

    // ── Tab 数据源 = 会话表（T2，2026-12-04）──
    //   原"Tab 列表 + 每 Tab 快照"两个 vector 成员已删除：场景 Tab 就是会话，
    //   Tab 内容就是 `EditorSession::scene`。
    //   顺序约定：sceneId 升序（`m_nextSceneId++` 递增分配 → 等价于原 `push_back` 顺序）。

    /// 按 sceneId 升序返回所有"场景类"会话（kind == SessionKind::Scene）；m_docMgr 为空时返回空
    /// T2b：活跃场景会话（按活跃会话 id 取场景会话；无则 nullptr）
    EditorDocs::EditorSession *ActiveSceneSession() const;

    std::vector<EditorDocs::EditorSession *> SceneSessions() const;

    /// 第 index 个场景会话的快照；越界时返回一个静态空快照（保持现有"越界不崩"的容错语义）
    EditorDocs::SceneSessionData &SceneSnapshotAt(size_t index);
    const EditorDocs::SceneSessionData &SceneSnapshotAt(size_t index) const;

    /// 获取当前活跃 Tab 索引（T3：由活跃会话 id 派生；签名保留，供 `Editor.cpp` 只读使用）
    size_t GetActiveTabIndex() const { return ActiveSceneIndex(); }

    /// 获取当前活跃 Tab 的实体 Handle 列表（供 Outliner/Builder 使用）
    const std::vector<uint64_t> &GetActiveEntities() const;

    /// 获取当前活跃场景的 Tab 标记 ID（仅供 Tab 记账/快照标识；实体级标签过滤已退役 2026-12-05）
    uint64_t GetActiveSceneId() const;

    /// P2c（2026-12-04）：当前活跃 Tab 对应的会话 id（0 = 无 Tab / 未建会话）。
    ///   场景构建带上它，`OnSceneConstructReady` 就能把实体落进**该 Tab 自己的** World。
    uint64_t GetActiveTabSessionId() const;

    /// P2c：按**场景文件路径**查会话 id（0 = 无）。
    ///   为什么不用"活跃 Tab"：打开文件时只建会话、不自动激活（`DocumentOpenService` 现行口径），
    ///   按活跃取会把新场景的实体建进上一个 Tab 的 World。
    uint64_t GetTabSessionIdByPath(const std::string &scenePath) const;

    /// 成员实体 → 所属块实体（2026-12-03 "成员出入"感知用；0 / 未命中 = 无块）
    ///   映射在 Phase C 划块时重建；成员跨出块空间盒时才需要处理（事件驱动，非每帧扫描）。
    uint64_t GetBlockOfMember(uint64_t memberHandle) const;

    /// 获取当前活跃场景的空间索引世界范围配置（OctreeSystem 初始化消费；
    /// 未加载/未配置返回 nullopt → Octree 回退默认 + Build 按实体推导兜底，见 S1_SpatialCulling.md §7.5）
    std::optional<DX12Engine::Resource::WorldConfigDesc> GetWorldConfig() const;

    /// 绘制场景 Tab 栏（由 Editor 每帧调用，传入视口 SRV 用于在 Tab 内容区内渲染）
    /// @param viewportSRV 视口图像的 ImTextureID，在 BeginTabItem/EndTabItem 之间渲染
    /// @param outImageMin [out] 渲染图像的屏幕坐标左上角（供工具栏叠加定位）
    /// @param outImageMax [out] 渲染图像的屏幕坐标右下角
    /// [T4 2026-12-04] 供**视口层 Tab 栏**询问/委托的宿主接口（视口不持有场景语义）
    ///   请求关闭会话：脏 → 置待关闭并弹保存确认（返回 false）；否则直接关（返回 true）
    bool RequestTabClose(uint64_t sessionId);
    /// 该场景会话是否"正在加载且尚无内容"（只有场景会话有这个概念）
    bool IsSceneLoadingEmpty(uint64_t sessionId) const;
    /// 是否有"关闭确认"待决定（未决定前视口不切 Tab）
    bool IsClosePending() const { return m_pendingCloseSession != 0; }

    // [T4 2026-12-04] `DrawTabBar` 已搬到视口层（`Viewports/ViewportTabBar`），本类不再声明。

    /// 绘制保存确认弹窗（独立于 Tab 栏上下文调用，避免 TabBar 上下文问题）
    void DrawSaveConfirmPopup();

    /// 处理待处理的 Tab 切换请求（在每帧 ImGui 渲染完成后调用）
    /// T3（2026-12-04）：**激活指定场景会话** —— 切换的落地实现。
    ///   由视口层经 `EditorUI::ActivateSession(sessionId)` 按 `kind` 分发进来。
    ///   内部：解析会话 → 宿主 `Activate`（换全局 SceneMgr + 编辑器绑定）→ 存旧快照 →
    ///   记活跃 id → 载入/建快照 → ApplyTabState → 恢复相机与选中 → 广播 TabSwitchedEvent。
    void ActivateSceneSession(uint64_t sessionId);

    /// 宿主激活了某会话（`SessionRegistry::Activate` 回调）→ 同步场景侧记账（2026-12-06）。
    ///   为什么需要：`ActiveSceneIndex()` 的唯一来源是 `m_activeSessionId`；宿主直接 `Activate`
    ///   （如"当前无活跃会话 → 自动激活"）不经过 `ActivateSceneSession`，不同步就会让
    ///   `ApplyTabState(ActiveSceneIndex())` 直接早退 → 会话环境/天空盒不下发。
    ///   只同步**场景会话**：角色 / 文本会话激活时场景侧记账保持不变。
    ///   传 0 = 宿主解绑（活跃会话被销毁）→ 场景侧记账清零。
    void SyncActiveSessionFromHost(uint64_t sessionId);

    // [2026-12-05 统一入口] `SetOnLoadSceneCallback` 已删除：场景装载由本类自己的
    //   `.scene`/`.json` handler（`ParseSceneDocument` / `BuildSceneDocument`）承担，
    //   不再需要外部注入"Tab 切换时重载场景"的回调（原接线从未被调用）。

    /// 文档管理器（容器化，2026-12-03）：DrawTabBar 用它判断"有没有内容可展示"，
    ///   避免"没有场景 Tab 就永远显示 Open a scene"（Viewport 是容器，有资产文档即出画面）。
    void SetDocumentManager(EditorDocs::EditorDocumentManager *dm) { m_docMgr = dm; }

    /// W1（2026-12-04）：切换本编辑器绑定的场景管理器引用。
    ///   用户方案："切换场景 = 换 `SceneManager` 引用"，会话激活/关闭时调用本方法即可。
    ///   内部同步：重置所有"以 entity 为键"的全局派生缓存（entity handle 跨 Registry 会重复）
    ///   + 置脏渲染槽位缓存，避免切换后取到上一个世界的陈旧数据。
    void SetSceneManager(DX12Engine::World::WorldController *sceneMgr);

    /// W1：默认场景管理器（Bootstrap 实例）。切回场景 Tab 时恢复到它 ——
    ///   "活跃会话"与"活跃场景 Tab"互斥，会话期间全局指针被换到会话的 World。
    /// 2026-12-06：控制器为 CORE 单例，不再有"默认实例"回退

    // [S2c/W1 清理] SetOnDocumentEntitiesBuilt 已移除：
    //   会话级构建回报改由 `CharacterEditor::SetOnEntitiesBuilt` 承接（场景编辑器不再管会话实体）。
    // [2026-12-05 清理] `SetNonSceneConstructSink` 亦已移除：角色由 CharacterEditor 自己的 system 处理，
    //   资产预览链路已整体拆除 —— 场景编辑器只消费 genType=0（场景构建）的负载。

    /// 关闭指定**会话 id** 的 Tab（保存提示 + 资源释放）；T3：不再按下标关闭
    void CloseTab(uint64_t sessionId);

    // ====================================================================
    // EntityDesc 编辑（编辑器特有）
    // ====================================================================

    /// 获取可编辑的 EntityDesc 列表（供 Outliner 编辑）
    DX12Engine::Resource::EntityDesc *GetMutableEntityDesc(uint64_t entity);

    /// 更新实体描述（Outliner 编辑后调用）
    void UpdateEntityDesc(uint64_t entity, const DX12Engine::Resource::EntityDesc &newDesc);

    /// 设置获取当前选中实体 persistentId 的回调（Tab 切换时写入快照用）
    /// @param callback 返回当前选中实体的 NameComponent::persistentId，0 表示无选中
    void SetGetSelectionCallback(std::function<uint64_t()> callback);

    /// 设置恢复选中实体的回调（Tab 切换时同步调用，不走事件驱动）
    /// @param callback 参数为 persistentId，由调用方（如 OutlinerPanel）恢复选中
    void SetRestoreSelectionCallback(std::function<void(uint64_t)> callback);

    /// 获取指定 Tab 快照中保存的选中实体 persistentId（供 OutlinerPanel 恢复用）
    uint64_t GetSnapshotSelectedEntity(size_t tabIndex) const;

    /// 编辑器侧保存"发起构建时的原始 desc"：导出用的 dependencies/materials/baseURL 从这里取。
    ///   （2026-12-04：CORE `SceneTaskOrchestrator` 不再替编辑器转存这三个字段；
    ///    2026-12-05 起由本类自己的 `.scene`/`.json` handler 在 parse 阶段写入，集成阶段消费一次。）
    void SetPendingSceneDescription(const DX12Engine::Resource::SceneDescription &desc);

    /// 统一入口 handler 注册（2026-12-05，R9）：`.scene` / `.json` 一律经 `DocumentOpenService` 打开。
    ///   parse = `SceneLoader` 解析并把 desc 暂存在本编辑器；build = 提交给本编辑器持有的
    ///   `SceneTaskOrchestrator`（ownerSessionId = 会话 id，实体落到该会话自己的 World）。
    void RegisterDocumentHandlers(EditorDocs::DocumentOpenService &service);

    /// 导出当前场景为 SceneDescription（用于序列化）
    DX12Engine::Resource::SceneDescription ExportToDescription() const;

    /// 初始化相机配置（裁剪面、远平面等），不设相机位置
    /// 场景无缓存相机状态时，配合 ResetCameraToDefault 使用
    static void InitCameraConfig(DX12Engine::Boot::GameContext *context);

    /// 重置相机到默认位置（仅无缓存场景使用）
    void ResetCameraToDefault();

private:
    // ====================================================================
    // 内部方法
    // ====================================================================

    /// 活跃会话 id → 在 `SceneSessions()` 里的下标；**找不到返回 `kInvalidSceneIndex`（语义 = -1）**。
    ///   注意：不再把"无活跃会话"伪装成 0 —— 0 是合法的第一个 Tab。
    static constexpr size_t kInvalidSceneIndex = static_cast<size_t>(-1);
    size_t ActiveSceneIndex() const;
    /// 是否有合法的活跃场景下标
    bool HasActiveSceneIndex() const { return ActiveSceneIndex() != kInvalidSceneIndex; }

    /// 构造完成事件处理器（S2b：原先整段内联在注册处，现下沉为成员方法）
    ///   职责：解 payload → 按 genType 校验 → 取产物 → 自校验 → 交给 OnSceneConstructReady
    void OnConstructEvent(const DX12Engine::Scheduler::MessageContext &ctx);

    /// 场景构造完成后的处理（从 SceneConstructData 创建实体）
    void OnSceneConstructReady(const DX12Engine::Construct::SceneConstructData &sceneData);

    /// 阶段 1：解析场景文件（`.scene` 二进制 / `.json`）→ 暂存 desc（纯 CPU，不建 GPU 资源、不提交构建）
    bool ParseSceneDocument(EditorDocs::EditorSession &session);
    /// 阶段 2：提交场景构建（`SceneTaskOrchestrator::LoadScene`，ownerSessionId = 会话 id）
    bool BuildSceneDocument(EditorDocs::EditorSession &session);

    /// 装配**编辑器特化部分**（2026-12-06：资产派生组件已下沉 CORE）
    ///   资产派生（名称/变换/网格+渲染槽/关系）由 `Construct::CreateEntityWithName` /
    ///   `WriteTransform` / `WriteEntityAsset` / `WriteRelationships` 写入；
    ///   本函数只补编辑器/引擎策略侧组件：静态烘焙+剔除、蒙皮路径解析、灯/相机/探针/物理/水/公告牌、标签，
    ///   以及 children 递归（递归同样先走 CORE 资产写入）。
    static void
    ConstructEntityExtras(DX12Engine::ECS::Entity entity, const DX12Engine::Resource::EntityDesc &eDesc,
                          const std::unordered_map<std::string, DX12Engine::Resource::GeometryHandle> &geoMap,
                          const std::unordered_map<std::string, DX12Engine::Resource::MaterialHandle> &matMap,
                          const DX12Engine::Construct::SceneConstructData &sceneData,
                          DX12Engine::ECS::Registry *registry, DX12Engine::Boot::GameContext *context);

    /// 应用指定 Tab 的完整状态到全局管理器（Clear + Rebuild）
    void ApplyTabState(size_t index);

    /// 每场景独立 World（2026-12-03）：取（必要时创建）/释放指定 sceneId 的 ECS 容器
    DX12Engine::ECS::World *EnsureWorldForScene(uint64_t sceneId);
    void DestroySceneWorld(uint64_t sceneId);

    /// 清空所有"以 entity 为键"的全局派生缓存（2026-12-03 跨 World 防护）：
    ///   entity ID 在不同 Registry 间会重复，任何跨场景沿用的 entity 键表都会串味/失效。
    ///   调用时机：新建场景开始加载、切换场景、场景销毁。
    void ResetEcsDerivedCaches();

    /// 从快照恢复相机状态（无缓存时使用默认位置）
    void RestoreSnapshotCamera(size_t index);

    /// 发起构建时的原始 desc（导出记账用；集成阶段消费一次后 reset）
    std::optional<DX12Engine::Resource::SceneDescription> m_pendingSceneDesc;

private:
    DX12Engine::World::WorldController *m_sceneMgr = nullptr;
    DX12Engine::Boot::GameContext *m_context = nullptr;

    // 缓存根目录（Content/Cache/Editor/）
    std::string m_cacheRoot;

    // [T2b] 原 `m_activeScenePath` / `m_sceneFilePath` / `m_dirty` 三个 per-Tab 副本已删除：
    //   路径与脏标记统一读活跃场景会话（`EditorSession::path` / `dirty`），
    //   避免"会话改了、编辑器副本没跟上"这类双源不一致。

    // 场景内容 hash（加载时计算，关闭/退出时对比判断未保存修改）
    uint64_t m_sceneHash = 0;

    // 可编辑的 EntityDesc 列表（与 ECS 实体双向映射）
    std::unordered_map<uint64_t, DX12Engine::Resource::EntityDesc> m_entityDescs;

    // 场景切换序列号（每次新场景构建递增，用于检测过期异步回调）
    uint64_t m_sceneSwitchId = 0;

    // 获取当前选中实体 persistentId 的回调（由 Editor 注册，连接 OutlinerPanel）
    std::function<uint64_t()> m_getSelectionCallback;

    // 恢复选中实体的回调（Tab 切换时同步调用，不走事件驱动）
    std::function<void(uint64_t)> m_restoreSelectionCallback;

    // 多 Tab 追踪（T2/T2c，2026-12-04）：Tab 即会话 —— 打开列表、每 Tab 快照、派生缓存全部删除，
    //   唯一状态源是 `EditorDocumentManager` 的会话表（`SceneSessions()` 按 sceneId 升序投影）。
    // 文档管理器（不拥有所有权）：DrawTabBar 判定"是否有可展示内容"
    EditorDocs::EditorDocumentManager *m_docMgr = nullptr;
    // [S2c/W1 清理] m_onDocEntitiesBuilt 已移除（会话回报由 CharacterEditor 承接）
    // [2026-12-05 清理] m_nonSceneConstructSink 已移除（角色归自己的 system，预览链路拆除）
    /// W1：默认场景管理器（切回场景 Tab 时恢复；会话激活期间全局指针指向会话的实例）
    // 2026-12-06：不再有默认控制器实例（CORE 单例 + 会话 World/Environment 数据驱动）
    /// T3（2026-12-04）：活跃场景 Tab 按**会话 id** 记账（0 = 无活跃会话）。
    ///   原先记的是"会话表派生序"里的下标 —— 会话增删后下标会漂移
    ///   （关闭前面的 Tab 就得手动前移修正）；id 由 `EditorDocumentManager` 单调分配、永不重用，天然稳定。
    uint64_t m_activeSessionId = 0;
    // [T4] 选中同步记账（`m_lastSyncedTabId`）已随 Tab 栏搬到 `Viewports/ViewportTabBar`：
    //   它是 Tab 栏自身的 UI 状态，不属于场景编辑器。

    /// 每场景独立的 ECS 容器（2026-12-03，见 Docs/architecture/scene/SceneWorldIsolation.md）：
    ///   键 = sceneId；开 Tab 时创建、关 Tab 时释放。切换场景时由 ApplyTabState 把
    ///   `m_sceneMgr` 重绑到对应 World，并清空/重建所有 ECS 派生缓存。
    std::unordered_map<uint64_t, std::unique_ptr<DX12Engine::ECS::World>> m_sceneWorlds;

    /// 成员实体 Handle → 所属块实体 Handle（2026-12-03）：Phase C 划块时重建。
    ///   用途：物理/外部移动某个成员后，O(1) 拿到它的块，判断是否还在块的空间盒内。
    std::unordered_map<uint64_t, uint64_t> m_memberToBlock;

    // 待处理的 Tab 切换（延迟执行，避免在 ImGui 渲染中切换场景）：目标**会话 id**，0 = 无待切换
    // [T3 清理] `m_pendingSwitchSession` 已删除：切换由视口层直接调 `EditorUI::ActivateSession`，
    //   不再有"排队等待"这一层（此前它已无任何写入者，函数恒空转）。

    // 待处理的 Tab 关闭确认（延迟执行，先弹保存对话框）：待关闭**会话 id**，0 = 无待关闭
    uint64_t m_pendingCloseSession = 0;

    // 场景标记 ID 生成器（每新建一个 Tab 递增）
    uint64_t m_nextSceneId = 1;

    /// 场景专用编排器（2026-12-05：**由本编辑器持有**，原 `EditorAssetManager::m_sceneCtor` 迁入；
    ///   与角色编辑器持有 `CharacterTaskOrchestrator` 同构 —— 编排器归消费者）。
    DX12Engine::Construct::SceneTaskOrchestrator m_sceneOrchestrator;

    /// 打开流程暂存的 desc（parse 写入、build 消费一次）
    std::optional<DX12Engine::Resource::SceneDescription> m_pendingOpenSceneDesc;

    // [2026-12-05 统一入口] `m_onLoadScene` 已删除（原 Tab 切换重载回调，从未被调用）。

    // 异步加载标志（用于显示加载指示器）
    bool m_isLoading = false;

    bool m_initialized = false;
};