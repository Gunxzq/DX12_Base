#pragma once

#include "ECS/Core/Entity.h"
#include "Editors/IEditor.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Construct {
struct CharacterConstructData;
class CharacterTaskOrchestrator;
} // namespace DX12Engine::Construct
namespace DX12Engine::Scene {
class SceneManager;
} // namespace DX12Engine::Scene
namespace DX12Engine::World {
class WorldController;
} // namespace DX12Engine::World
namespace DX12Engine::Boot {
class GameContext;
}
namespace EditorDocs {
class EditorDocumentManager;
class DocumentOpenService;
struct EditorSession;
} // namespace EditorDocs

// ========================================================================
// CharacterEditor — 角色 / 资产预览的会话编辑器（S2c 构建落地 + #5 内容注入）
//
// 为什么独立（用户定案，见 Docs/architecture/editor/EditorAbstraction.md §一）：
//   打开一个 `.character` 文件时，看到的是**角色编辑器**，不是场景编辑器。
//
// 2026-12-05（用户定案「谁请求谁处理」）三项归位：
//   1. **文档 handler**：`.character` 的 parse/build **注册在本类**（原先在会话门面里），
//      parse 用 `ParseCharacterFile`，build 交给自己持有的**per-request** 角色编排器
//      （`CharacterTaskOrchestrator` 实例 + `m_pendingBuilds` 登记表，FStreamableHandle 模式）。
//   2. **构造完成事件**：本类自己注册 system（`interestedMessages = GeneratorTaskCompleteEvent`），
//      按负载 `genType == GENERATOR_TYPE_CHARACTER_CONSTRUCTOR` 判断是否由自己处理 ——
//      不再经 `SceneEditor` 的 sink 兜转。
//   3. **装配**：实现直接写在 `CharacterEditor::Construct`（装配是消费者行为）；
//      不借用场景装配及其 `SceneEnvironment` 口径。
//
// 与场景编辑器的区别：**不要求匹配场景 Tab**、不碰场景环境与 Tab 快照、不写全局渲染状态。
// ========================================================================
class CharacterEditor : public IEditor {
public:
    void Initialize(DX12Engine::Boot::GameContext *context);

    // ── 文档 handler（谁请求谁处理）──────────────────────────────────

    /// 注册 `.character` 的两段式 handler（parse：纯 CPU 解析 → 会话；build：提交角色编排器）
    void RegisterDocumentHandlers(EditorDocs::DocumentOpenService &service);

    // ── 构造完成事件（自己的 system 订阅）────────────────────────────

    /// 注册 `EditorCharacterConstructSystem`：只关心 `GeneratorTaskCompleteEvent`，
    ///   负载里 `genType == GENERATOR_TYPE_CHARACTER_CONSTRUCTOR` 才处理。
    void RegisterConstructSystem();

    // ── 依赖注入 ─────────────────────────────────────────────────────

    /// 构建回报：会话归属 + 本会话产出的全部实体（Editor 转给 `SessionRegistry::OnEntitiesBuilt`）
    void SetOnEntitiesBuilt(std::function<void(uint64_t, const std::vector<DX12Engine::ECS::Entity> &)> cb) {
        m_onEntitiesBuilt = std::move(cb);
    }

    /// 会话 → 场景管理器解析器（W1）：按 ownerSessionId 找回**该会话自己的** SceneManager。
    ///   构建是异步的，事件到达时用户可能已切到别的会话，全局指针此时指向别人 →
    ///   实体会落进错误的 World。**解析失败即丢弃**（不回退全局）。
    void SetSceneManagerResolver(std::function<DX12Engine::World::WorldController *(uint64_t)> resolver) {
        m_resolveSceneMgr = std::move(resolver);
    }

    /// 会话宿主（资产卡的"切换剪辑"、事件里找回会话都要经它）
    void SetDocumentManager(EditorDocs::EditorDocumentManager *dm) { m_docMgr = dm; }

    // ── 装配落地 ─────────────────────────────────────────────────────

    /// 角色产物（genType=1）→ 装配实体 + 默认方向光 + MarkDirty + 回报归属
    ///   @return 是否建出实体
    bool OnConstructReady(const DX12Engine::Construct::CharacterConstructData &data);

    // [2026-12-05 清理] `OnPreviewConstructReady` 已移除：资产预览链路整体拆除
    //   （`AssetPreviewTaskOrchestrator` / 预览 handler / 预览 sink 一并删除），待重新规划后再接入。

    // ── IEditor：内容注入 ─────────────────────────────────────────────
    /// 3D 视口当前通过全局 `SceneMgr`（W1 换引用）绑定世界，本类暂不需要单独提供 World
    DX12Engine::ECS::World *World() override { return nullptr; }
    /// 角色编辑器承担角色的全部组件（含动画/蒙皮）→ 恒可编辑
    bool CanEdit(const std::type_index &) const override { return true; }

    void FillOutline(OutlineModel &model) override;
    void FillProperties(PropertiesModel &model) override;

    /// 大纲选中的骨骼索引（-1 = 未选中）；属性卡用它显示父骨骼信息
    int GetSelectedBoneIndex() const { return m_selectedBoneIndex; }

private:
    /// 事件负载处理：取产物 → 自校验 → epoch/登记表校验 → 装配 → 清账
    bool OnConstructComplete(uint64_t payload);

    /// 阶段 1：解析 `.character` → 会话（依赖清单 / 剪辑表 / 骨架剪辑句柄；不建 GPU 资源）
    bool ParseCharacterSession(EditorDocs::EditorSession &session);
    /// 阶段 2：提交角色构建（per-request 编排器 + 登记表）
    bool BuildCharacterSession(EditorDocs::EditorSession &session);

    /// 该 World 缺方向光时补一盏（角色/预览共用同一条采集口径）
    void EnsureDefaultDirectionalLight(DX12Engine::ECS::Registry *registry, uint64_t ownerSessionId,
                                       std::vector<DX12Engine::ECS::Entity> &built);

    /// 角色产物 → 实体（装配是**消费者**行为，实现直接定义在本编辑器内；
    ///   原 `Scene/CharacterAssembler.cpp` 于 2026-12-05 并入 —— 不再有独立的 xxxxAssembler）。
    ///   只装配角色需要的组件（与场景实体同构）：Name / Transform / Mesh / RenderSlot / Skinned；
    ///   不碰场景环境、雾、天气、HDR，也不做静态烘焙。
    std::vector<DX12Engine::ECS::Entity> Construct(const DX12Engine::Construct::CharacterConstructData &data,
                                                   DX12Engine::ECS::Registry *registry,
                                                   DX12Engine::Boot::GameContext *context);

    /// 一次在飞的构建（FStreamableHandle 模式：按请求创建、登记可查、完成后摘除）
    struct PendingBuild {
        std::shared_ptr<DX12Engine::Construct::CharacterTaskOrchestrator> task;
        uint32_t epoch = 0; ///< 会话 buildEpoch 快照：同一会话重开时，旧 epoch 的产物一律丢弃
    };

    DX12Engine::Boot::GameContext *m_context = nullptr;
    std::function<void(uint64_t, const std::vector<DX12Engine::ECS::Entity> &)> m_onEntitiesBuilt;

    std::function<DX12Engine::World::WorldController *(uint64_t)> m_resolveSceneMgr; ///< W1：会话 → 自己的 SceneManager
    EditorDocs::EditorDocumentManager *m_docMgr = nullptr;                        ///< 会话宿主（剪辑 / 会话查询）

    std::unordered_map<uint64_t, PendingBuild> m_pendingBuilds; ///< key = ownerSessionId

    /// 骨骼选择状态（#5 从大纲容器下移）：骨骼树与资产卡都读它
    int m_selectedBoneIndex = -1;
};
