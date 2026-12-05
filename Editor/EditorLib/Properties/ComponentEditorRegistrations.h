#pragma once

// ========================================================================
// 组件编辑器注册入口
//
// 各组件编辑器的注册函数在此声明，由 Editor::Initialize() 在启动时调用。
// 每个注册函数通过 ComponentEditorRegistry::Register<T>() 将组件的编辑方法
// 注册到全局注册表中，供 EditorLayout::DrawProperties() 遍历使用。
// ========================================================================

namespace DX12Engine::Boot {
class GameContext;
}

class SceneEditor;

namespace DX12Engine::ECS {

/// 注册 TransformComponent 编辑方法
void RegisterTransformEditor();

/// 注册 LightComponent 编辑方法
void RegisterLightEditor();

/// 注册 CameraComponent 编辑方法
void RegisterCameraEditor();

/// 注册 NameComponent 编辑方法
void RegisterNameEditor();

/// 注册 MeshComponent 编辑方法（注入 SceneEditor 双写缓存 + GameContext 供 LODSystem）
void RegisterMeshEditor(SceneEditor *sceneMgr, DX12Engine::Boot::GameContext *context);

/// 注册 SkinnedComponent 编辑方法（2026-12-04：剪辑/时间/速度/播放 + 骨骼矩阵段地址诊断）
void RegisterSkinnedEditor();

/// 注册 RenderSlotComponent 编辑方法（2026-12-04：逐槽位材质/shaderType/子网格区间，只读）
void RegisterRenderSlotEditor();

/// 注册 ColliderComponent 编辑方法（2026-12-03：碰撞体形状/尺寸/偏移可调，改动置 dirty 触发重建）
void RegisterColliderEditor();

/// 注册 RigidBodyComponent 编辑方法（2026-12-03：运动类型/质量/摩擦等可调，改动置 dirty）
void RegisterRigidBodyEditor();

} // namespace DX12Engine::ECS