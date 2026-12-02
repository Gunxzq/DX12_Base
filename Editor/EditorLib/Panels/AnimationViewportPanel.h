#pragma once

#include "Core/IEditorPanel.h"
#include "Resource/Core/GpuHandlePool.h"
#include "Resource/Struct/ClipHandle.h"
#include "Resource/Struct/DescriptorHandle.h"
#include "Resource/Struct/GeometryHandle.h"
#include "Resource/Struct/SkeletonHandle.h"
#include <DirectXMath.h>
#include <cstdint>
#include <d3d12.h>
#include <string>
#include <vector>
#include <wrl/client.h>

// 前向声明
namespace DX12Engine::Boot {
class GameContext;
}
namespace DX12Engine::Resource {
class RenderTargetPool;
}
namespace DX12Engine::Renderer {
class FrameScratchAllocator;
}
class PreviewPBRRenderer;

// ========================================================================
// AnimationViewportPanel — 动画视口面板（骨架 + 资产加载）
//
// 设计定案（Docs/architecture/animation/AnimationViewport.md §〇）：
//   大型引擎模式（Unreal Persona / Unity Animation）：
//   - 独立于主场景的资产级动画查看器，不经主场景 ECS
//   - 面板内"大纲"：骨骼树 + 剪辑列表（资产级）
//   - 面板内"属性"：选中骨骼/剪辑参数
//   - EditorViewport 堆隔离，不污染主场景 Default 堆
//
// 阶段：
//   #1 骨架：窗口 + 轨道相机 + 空 RT 显示          ✅
//   #2 资产加载：选择 .dxmesh/.bone/.anim + 静态帧  ← 当前
// ========================================================================

class AnimationViewportPanel : public IEditorPanel {
public:
    AnimationViewportPanel() = default;
    ~AnimationViewportPanel() override = default;

    AnimationViewportPanel(const AnimationViewportPanel &) = delete;
    AnimationViewportPanel &operator=(const AnimationViewportPanel &) = delete;

    // ── IEditorPanel ──
    const char *GetWindowName() const override { return "AnimationViewport###AnimationViewport"; }
    const char *GetWindowLabelKey() const override { return "animation_viewport"; }
    DockWindowId GetDockWindowId() const override { return DockWindowId::AnimationViewport; }
    DockZone GetDockZone() const override { return DockZone::Center; }
    void Draw(float deltaTime) override;

    bool IsVisible() const override { return m_visible; }
    void SetVisible(bool visible) override { m_visible = visible; }

    bool Initialize() override;
    void Shutdown() override;

    // ── 初始化（Editor 调用，注入上下文与渲染依赖） ──
    void InitializeContext(DX12Engine::Boot::GameContext *context);
    void SetPreviewRenderer(PreviewPBRRenderer *renderer);
    void SetScratchAllocator(DX12Engine::Renderer::FrameScratchAllocator *alloc);

    // ── 渲染帧（由 Editor 在 Render 阶段调用，仿 PreviewRenderSystem） ──
    void RenderFrame();

    // ── 轨道相机 ──
    void SetCameraTarget(float x, float y, float z);
    void ResetCamera();

private:
    bool CreatePreviewRenderTarget(uint32_t width, uint32_t height);
    void DestroyPreviewRenderTarget();

    // 骨骼缓冲（StructuredBuffer<float4x4>，UPLOAD 堆，每帧上传 m_boneTransforms）
    bool EnsureBoneBuffer(uint32_t boneCount);
    void UploadBoneTransforms();
    void DestroyBoneBuffer();

    // 骨骼线框 PSO（bone_lines.hlsl）
    bool CreateBoneLinePSO();
    void DestroyBoneLinePSO();
    void DrawBoneLines(ID3D12GraphicsCommandList *d, const DirectX::XMMATRIX &viewProj);

    // 蒙皮预览 PSO（preview_skinned.hlsl：蒙皮 VS + 单 RTV PS）
    bool CreateSkinnedPreviewPSO();
    void DestroySkinnedPreviewPSO();

    void ScanAssets();
    void DrawToolbar();
    void DrawPlaybackBar();
    void DrawBoneTree();
    void DrawBoneProperties();
    void DrawViewport();
    void DrawStatusBar();

    void LoadMesh(int index);
    void LoadSkeleton(int index);
    void LoadClip(int index);

    // 播放推进（Draw 每帧调用）：timePosition += dt × speed，loop 回绕
    void AdvancePlayback(float dt);
    // CPU 采样骨骼最终矩阵（复用 SkeletonData::GetFinalTransforms 合成逻辑）
    void SampleBoneTransforms();

    // ── 上下文与渲染依赖 ──
    DX12Engine::Boot::GameContext *m_context = nullptr;
    PreviewPBRRenderer *m_previewRenderer = nullptr;
    DX12Engine::Renderer::FrameScratchAllocator *m_scratchAlloc = nullptr;

    // ── 预览 RT ──
    uint32_t m_rtWidth = 0;
    uint32_t m_rtHeight = 0;
    DX12Engine::Resource::RenderTargetHandle m_renderTarget;
    D3D12_CPU_DESCRIPTOR_HANDLE m_srvCpu = {};
    D3D12_GPU_DESCRIPTOR_HANDLE m_srvGpu = {};
    D3D12_GPU_DESCRIPTOR_HANDLE m_outputSRV = {};

    // ── 骨骼线框（BoneDebugRenderer，bone_lines.hlsl） ──
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_boneLinePSO;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_boneLineRootSig;
    bool m_showBones = true; // 调试开关

    // ── 蒙皮预览（preview_skinned.hlsl：蒙皮 VS + 单 RTV PS） ──
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_skinnedPreviewPSO;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_skinnedPreviewRootSig;

    // ── 骨骼缓冲（蒙皮渲染：StructuredBuffer<float4x4>，register(t13, space1)） ──
    DX12Engine::Resource::GpuResourceHandle m_boneBuffer;
    D3D12_GPU_VIRTUAL_ADDRESS m_boneBufferAddr = 0;
    uint32_t m_boneBufferCapacity = 0; // 当前缓冲可容纳的骨骼数

    // ── 轨道相机（OrbitCamera：拖拽旋转 / 滚轮缩放 / 中键平移） ──
    float m_yaw = 0.6f;      // 水平角
    float m_pitch = 0.35f;   // 俯仰角
    float m_distance = 8.0f; // 半径
    float m_target[3] = {0.0f, 1.0f, 0.0f};

    // ── 资产列表（Content 扫描缓存） ──
    std::vector<std::string> m_meshPaths; // .dxmesh 候选
    std::vector<std::string> m_bonePaths; // .bone 候选
    std::vector<std::string> m_clipPaths; // .anim 候选
    int m_selectedMesh = -1;
    int m_selectedBone = -1;
    int m_selectedClip = -1;

    // ── 预览目标（资产句柄；必须显式 Invalid 初始化，位域结构默认构造是垃圾值） ──
    DX12Engine::Resource::GeometryHandle m_mesh = DX12Engine::Resource::GeometryHandle::Invalid();
    DX12Engine::Resource::SkeletonHandle m_skeleton = DX12Engine::Resource::SkeletonHandle::Invalid();
    DX12Engine::Resource::ClipHandle m_clip = DX12Engine::Resource::ClipHandle::Invalid();
    bool m_assetsScanned = false;

    // ── 播放状态（Play/Pause/Seek/Speed/Loop） ──
    float m_timePosition = 0.0f;
    float m_playSpeed = 1.0f;
    bool m_isPlaying = false;
    bool m_loop = true;

    // ── 骨骼最终矩阵（CPU 采样，供状态栏/后续蒙皮渲染与骨骼线框） ──
    std::vector<DirectX::XMFLOAT4X4> m_boneTransforms;

    // ── 大纲选中（资产级骨骼，非实体） ──
    int m_selectedBoneIndex = -1;

    bool m_initialized = false;
    bool m_visible = true;
};
