#pragma once

#include "Editors/IEditor.h"

// ========================================================================
// TextEditor — 文本 / 脚本 / 配置文件的编辑器（IEditor 的第一个实现）
//
// 职责（EditorAbstraction.md §六）：
//   - 左区（大纲）：文件结构信息（行数 / 字符数 / 路径 / 截断提示）
//   - 右区（属性卡）：元信息，并指向"内容在中区 TextViewport 呈现"（V2 定案）
//   - 无 ECS 世界、无组件可编辑 → `World()` 返回 nullptr、`CanEdit()` 恒 false
//
// 为什么先做它：文本是最"无争议"的一类（不产实体、不改场景），
//   用它把 `IEditor` 的注入协议跑通，再把角色预览那两块内容迁过去。
// ========================================================================
class TextEditor : public IEditor {
public:
    ViewportKind Viewport() const override { return ViewportKind::Text; }
    DX12Engine::ECS::World *World() override { return nullptr; }
    bool CanEdit(const std::type_index &) const override { return false; }

    void FillOutline(OutlineModel &model) override;
    void FillProperties(PropertiesModel &model) override;
};
