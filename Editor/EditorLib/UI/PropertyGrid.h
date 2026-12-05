#pragma once

#include "ECS/Core/Entity.h"
#include <functional>
#include <typeindex>

namespace DX12Engine::ECS {
class Registry;
}

namespace EditorUI {

// ========================================================================
// PropertyGrid — 通用组件属性网格（O2 抽取）
//
// 抽取动机（Docs/architecture/editor/EditorAbstraction.md §六·6.1）：
//   "遍历 ComponentEditorRegistry 画组件卡 + 添加组件弹窗"这段原本写死在
//   `EditorLayout::DrawEntityComponents` 里，且**没有任何可编辑性过滤** ——
//   于是场景编辑器选中角色实体时照样弹出 Skinned 卡（可改动画时间轴），这是越界。
//
// 职责边界：
//   - 本组件只管"怎么画"（遍历注册表、卡片的 ID/样式、移除按钮、"添加组件"弹窗）
//   - **"能不能编辑"由编辑器声明**：调用方传 `CanEditFn`，返回 false 的组件不出现
//     （对应最终形态的 `IEditor::CanEdit`；当前过渡期由调用方按会话类型实现）
// ========================================================================

/// 组件可编辑性谓词：key 是 `ComponentEditorRegistry` 的 type_index
using CanEditFn = std::function<bool(const std::type_index &)>;

class PropertyGrid {
public:
    /// 绘制实体上**已存在**的组件卡（不可编辑的组件整卡跳过）
    /// @param canEdit 可为空（空 = 全部允许）
    static void DrawComponents(DX12Engine::ECS::Registry *registry, DX12Engine::ECS::Entity entity,
                               const CanEditFn &canEdit);

    /// 绘制"+ Add Component"按钮与其弹窗（弹窗里同样过滤不可编辑 / 已存在的组件）
    static void DrawAddComponent(DX12Engine::ECS::Registry *registry, DX12Engine::ECS::Entity entity,
                                 const CanEditFn &canEdit);
};

} // namespace EditorUI
