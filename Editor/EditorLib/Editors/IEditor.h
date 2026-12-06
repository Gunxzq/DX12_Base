#pragma once

#include "Asset/Definitions/SceneDescription.h" // 仅传递引用，不引入额外依赖
#include <typeindex>

namespace DX12Engine::ECS {
class Registry;
class World;
}
namespace DX12Engine::Boot {
class GameContext;
}
namespace EditorDocs {
struct EditorSession;
}

// ========================================================================
// IEditor — 编辑器公共接口（2026-12-04，EditorAbstraction.md §六）
//
// 动机：容器（大纲 / 属性卡）此前自己 switch `SessionKind` 决定画什么，
//   新增一种文件类型就要改 N 个容器。这里把"画什么"上交给编辑器：
//     - 容器负责：位置、滚动、选中/展开状态、默认兜底内容
//     - 编辑器负责：向左右两区**注入内容**（FillOutline / FillProperties）
//
// 内容模型（OutlineModel / PropertiesModel）只携带容器上下文 + 会话 + `handled` 标志：
//   编辑器画完把 `handled = true`，容器就不再画默认内容。
//   （不引入更重的模型，是因为当前内容都与 ImGui 即时模式绑定；真要数据化时再抽。）
// ========================================================================

/// 大纲（左区）内容模型
struct OutlineModel {
    const EditorDocs::EditorSession *session = nullptr; ///< 当前活跃会话（可为空）
    DX12Engine::Boot::GameContext *context = nullptr;
    DX12Engine::ECS::Registry *registry = nullptr; ///< 当前 World 的 Registry（可为空）
    bool handled = false;                          ///< true = 编辑器已接管，容器不再画默认实体树
};

/// 属性卡（右区）内容模型
struct PropertiesModel {
    const EditorDocs::EditorSession *session = nullptr;
    DX12Engine::Boot::GameContext *context = nullptr;
    DX12Engine::ECS::Registry *registry = nullptr;
    bool handled = false; ///< true = 编辑器已接管，容器不再画 ECS 组件卡
};

/// 中区（视口位置）的内容介质：由编辑器声明，容器据此选择具体视口实现
enum class ViewportKind { Scene3D, Text, None };

class IEditor {
public:
    virtual ~IEditor() = default;

    /// 本编辑器要求中区使用哪种视口（3D 视口是单例，文本走 TextViewport）
    virtual ViewportKind Viewport() const { return ViewportKind::Scene3D; }

    /// 本编辑器当前渲染的 ECS 世界（无世界的编辑器返回 nullptr，如文本编辑器）
    virtual DX12Engine::ECS::World *World() = 0;

    /// 该组件类型在本编辑器里是否可编辑（对应最终形态的"场景编辑器不能编辑动画组件"）。
    ///   容器用它过滤 ECS 组件卡；默认全部允许。
    virtual bool CanEdit(const std::type_index &) const { return true; }

    /// 向大纲（左区）注入内容；接管时把 model.handled 置 true
    virtual void FillOutline(OutlineModel &model) { (void)model; }

    /// 向属性卡（右区）注入内容；接管时把 model.handled 置 true
    virtual void FillProperties(PropertiesModel &model) { (void)model; }
};
