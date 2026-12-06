#pragma once

#include "Panels/IEditorPanel.h"
#include "ECS/Core/Entity.h"
#include <memory>
#include <string>
#include <vector>

// 前向声明
namespace DX12Engine::Scene {
class SceneManager;
}
namespace DX12Engine::Boot {
class GameContext;
}
class SceneEditor;
// 文档模型（容器化 P2）：大纲容器按"当前文档"切换内容 —— 仅取指针，前向声明足够
namespace EditorDocs {
class EditorDocumentManager;
}

// ========================================================================
// OutlinerPanel — 编辑器场景大纲面板
//
// 职责：
//   - 显示场景中所有实体列表（层次结构）
//   - 管理实体选中状态
//   - 通过 SceneEditor 访问场景数据
//   - 提供 Outliner 焦点状态供输入上下文切换
// ========================================================================

namespace DX12Engine::World {
class WorldController;
} // namespace DX12Engine::World

class OutlinerPanel : public EditorUI::IEditorPanel {
public:
    OutlinerPanel() = default;
    ~OutlinerPanel() override = default;

    OutlinerPanel(const OutlinerPanel &) = delete;
    OutlinerPanel &operator=(const OutlinerPanel &) = delete;

    // ── IEditorPanel ──
    const char *GetWindowName() const override { return "Outliner###Outliner"; }
    const char *GetWindowLabelKey() const override { return "outliner"; }
    EditorUI::DockWindowId GetDockWindowId() const override { return EditorUI::DockWindowId::Outliner; }
    EditorUI::DockZone GetDockZone() const override { return EditorUI::DockZone::Left; }
    void Draw(float deltaTime) override;

    bool IsVisible() const override { return m_visible; }
    void SetVisible(bool visible) override { m_visible = visible; }

    bool Initialize() override { return true; }
    void Shutdown() override {}

    // ── 初始化（Editor 调用） ──
    void InitializeContext(DX12Engine::Boot::GameContext *context);

    // ── 设置场景管理器引用（由 Editor 传入） ──
    void SetSceneEditor(SceneEditor *mgr) { m_sceneEditor = mgr; }

    // ── 数据模型（容器化 P2，2026-12-03）：大纲是容器，"打开什么就展示什么" ──
    //   Character 文档 → 展示**骨骼层级**；否则展示场景实体树。
    void SetDocumentManager(EditorDocs::EditorDocumentManager *dm) { m_docMgr = dm; }
    int GetSelectedBoneIndex() const { return m_selectedBoneIndex; }
    void SetSelectedBoneIndex(int idx) { m_selectedBoneIndex = idx; }

    // ── 场景切换后恢复选中状态（由 SceneEditor 在场景构造完成后调用） ──
    void RestoreSelection(uint64_t persistentId);

    // ── 实体选中（统一从 EditorLayout 读取，通过回调写入） ──
    /// 设置选中实体回调（由 Editor 注册，写入 EditorLayout 的统一选中入口）
    void SetSelectEntityCallback(std::function<void(DX12Engine::ECS::Entity)> cb) { m_selectEntity = std::move(cb); }

    /// 获取选中实体回调（由 Outliner 的 Draw 中读取 EditorLayout 的选中状态）
    void SetGetSelectedEntityCallback(std::function<DX12Engine::ECS::Entity()> cb) {
        m_getSelectedEntity = std::move(cb);
    }

    void ClearSelectedEntity() {
        if (m_selectEntity)
            m_selectEntity(DX12Engine::ECS::INVALID_ENTITY);
    }

    // ── 焦点状态（供 Editor 输入上下文切换） ──
    bool IsOutlinerFocused() const { return m_outlinerFocused; }

private:
    /// 从模板创建 ECS 实体
    void CreateEntityFromTemplate(int templateIndex, DX12Engine::World::WorldController *sceneMgr);

private:
    DX12Engine::Boot::GameContext *m_context = nullptr;

    // 编辑器场景管理器引用（由 Editor 持有，不拥有所有权）
    SceneEditor *m_sceneEditor = nullptr;

    // 文档管理器（容器化 P2：资产文档 → 骨骼层级；不拥有所有权）
    EditorDocs::EditorDocumentManager *m_docMgr = nullptr;
    int m_selectedBoneIndex = -1;                 ///< 选中的骨骼索引（资产文档模式）
    void DrawBoneTree();                          ///< 骨骼层级树（大纲容器 · 资产模式）

    // 选中实体回调（由 Editor 注册，统一写入 EditorLayout）
    std::function<void(DX12Engine::ECS::Entity)> m_selectEntity;
    std::function<DX12Engine::ECS::Entity()> m_getSelectedEntity;

    // 焦点状态
    bool m_outlinerFocused = false;

    // 显隐
    bool m_visible = true;

    // ── 创建实体弹窗状态 ──
    char m_createSearchBuf[128] = {};
    int m_createSelectedCategory = -1;

    // ── 虚拟列表（ImGuiListClipper）行缓存 ──
    // 实体列表 7624 行每帧全量重建 Selectable 是 ImGui 58ms 瓶颈（SystemDiag 定位）；
    // 改为变更驱动缓存 + 仅渲染可见行（虚拟列表，参考 UE SListView / ImGuiListClipper）
    struct OutlinerRow {
        DX12Engine::ECS::Entity entity = DX12Engine::ECS::INVALID_ENTITY;
        std::string idBuf; // "##ol_<persistentId>"（Selectable 唯一 ID）
        std::string icon;  // 实体图标（缓存，重建时计算一次）
        std::string name;  // 实体名
    };
    std::vector<OutlinerRow> m_rows;
    bool m_rowsDirty = true;              // 变更驱动重建（实体 CRUD / 场景切换时置 true）
    uint64_t m_cacheSceneId = UINT64_MAX; // 缓存对应的场景 ID（切换场景自动失效）
    size_t m_cacheAliveCount = 0;         // 缓存对应的实体总数（轮询检测任何路径的 CRUD）
};