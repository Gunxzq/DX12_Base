#include "AnimationViewportPanel.h"

#include "Boot/GameContext.h"
#include "Common/d3dUtil.h"
#include "DebugUI/DebugUIManager.h"
#include "EditorStrings.h"
#include "Preview/PreviewPBRRenderer.h"
#include "Renderer/FrameResources/FrameScratchAllocator.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/RHI/DepthConvention.h" // Reversed-Z 投影封装（禁止直接调 XMMatrix*LH）
#include "Resource/AssetManager/AssetManager.h"
#include "Resource/Geometry/TriangleMesh.h"
#include "Resource/GpuResourceManager.h"
#include "Resource/Manager/AnimationManager.h"
#include "Resource/Manager/GeometryResourceManager.h"
#include "Resource/Manager/SkeletonManager.h"
#include "Resource/Pool/RenderTargetPool.h"
#include "Scheduler/FrameDriver.h"
#include "Scheduler/RenderPhase.h"
#include "ThirdParty/imgui/imgui.h"
#include "ThirdParty/imgui/imgui_internal.h"

#include <algorithm>
#include <cstdio>
#include <d3d12.h>
#include <filesystem>
#include <functional>

// ========================================================================
// AnimationViewportPanel — 动画视口面板（骨架 + 资产加载）
//
// 设计定案（Docs/architecture/animation/AnimationViewport.md §〇）：
//   大型引擎模式——独立于主场景的资产级动画查看器，不经主场景 ECS。
//   #1 骨架（窗口 + 轨道相机 + 空 RT）✅
//   #2 资产加载（选择 .dxmesh/.bone/.anim + 静态帧）← 当前
//
// 静态帧渲染：fbxs2dxmesh 顶点已烘焙到绑定世界坐标，rest pose 直接渲染
// 顶点即可（无需骨骼矩阵），复用 PreviewPBRRenderer 的 PSO。
// ========================================================================

using namespace DirectX;

void AnimationViewportPanel::InitializeContext(DX12Engine::Boot::GameContext *context) { m_context = context; }

void AnimationViewportPanel::SetPreviewRenderer(PreviewPBRRenderer *renderer) { m_previewRenderer = renderer; }

void AnimationViewportPanel::SetScratchAllocator(DX12Engine::Renderer::FrameScratchAllocator *alloc) {
    m_scratchAlloc = alloc;
}

bool AnimationViewportPanel::Initialize() {
    if (!m_context || !m_context->DeviceContext || !m_context->DescriptorHeaps || !m_context->RenderTargetPool) {
        if (m_context && m_context->Logging)
            m_context->Logging->Error("[AnimationViewport] Initialize: null context/device/heaps/rtPool");
        return false;
    }

    if (!CreatePreviewRenderTarget(640, 480)) {
        if (m_context && m_context->Logging)
            m_context->Logging->Error("[AnimationViewport] Initialize: CreatePreviewRenderTarget failed");
        return false;
    }

    if (!CreateBoneLinePSO()) {
        if (m_context && m_context->Logging)
            m_context->Logging->Warn("[AnimationViewport] Initialize: CreateBoneLinePSO failed (bones disabled)");
    }

    if (!CreateSkinnedPreviewPSO()) {
        if (m_context && m_context->Logging)
            m_context->Logging->Warn(
                "[AnimationViewport] Initialize: CreateSkinnedPreviewPSO failed (skinning disabled)");
    }

    m_initialized = true;
    if (m_context && m_context->Logging)
        m_context->Logging->Info("[AnimationViewport] Initialized (skeleton)");
    return true;
}

void AnimationViewportPanel::Shutdown() {
    if (!m_initialized)
        return;
    DestroyPreviewRenderTarget();
    DestroyBoneLinePSO();
    DestroySkinnedPreviewPSO();
    DestroyBoneBuffer();
    m_initialized = false;
}

// ========================================================================
// 骨骼线框 PSO（bone_lines.hlsl：POSITION 输入 + 固定色输出，LINELIST 拓扑）
// ========================================================================

bool AnimationViewportPanel::CreateBoneLinePSO() {
    auto *device = m_context->DeviceContext->GetDevice();
    if (!device)
        return false;

    auto vs = d3dUtil::CompileShader(L"Shaders/bone_lines.hlsl", nullptr, "VS", "vs_5_1");
    auto ps = d3dUtil::CompileShader(L"Shaders/bone_lines.hlsl", nullptr, "PS", "ps_5_1");
    if (!vs || !ps)
        return false;

    // 根签名：b0 = LineCB（viewProj）
    CD3DX12_ROOT_PARAMETER rootParam = {};
    rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rootParam.Descriptor.ShaderRegister = 0;
    rootParam.Descriptor.RegisterSpace = 0;
    rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc = {};
    rootSigDesc.Init(1, &rootParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);

    Microsoft::WRL::ComPtr<ID3DBlob> sigBlob, errBlob;
    HRESULT hr = D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
    if (FAILED(hr))
        return false;
    hr = device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                                     IID_PPV_ARGS(&m_boneLineRootSig));
    if (FAILED(hr))
        return false;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.pRootSignature = m_boneLineRootSig.Get();
    psoDesc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    psoDesc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    psoDesc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
    psoDesc.DepthStencilState.DepthEnable = FALSE; // 线框叠加，不写深度
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    psoDesc.NumRenderTargets = 1;
    psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    psoDesc.SampleDesc.Count = 1;
    D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    psoDesc.InputLayout.NumElements = 1;
    psoDesc.InputLayout.pInputElementDescs = inputLayout;

    hr = device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_boneLinePSO));
    return SUCCEEDED(hr);
}

void AnimationViewportPanel::DestroyBoneLinePSO() {
    m_boneLinePSO.Reset();
    m_boneLineRootSig.Reset();
}

// ========================================================================
// 蒙皮预览 PSO（preview_skinned.hlsl：蒙皮 VS + 单 RTV PS）
//
// 根签名：b0 = PreviewCB（viewProj + 光照）
//         t0,space1 = gBoneTransforms（StructuredBuffer<float4x4>，Root SRV）
// 输入布局与 DxMeshSkinnedVertex 完全匹配（POSITION/TANGENT/NORMAL/TEXCOORD/
// BLENDWEIGHTS/BLENDINDICES），顶点按骨骼矩阵加权变换 → 播放时网格随动画变形。
// ========================================================================

bool AnimationViewportPanel::CreateSkinnedPreviewPSO() {
    auto *device = m_context->DeviceContext->GetDevice();
    if (!device)
        return false;

    auto vs = d3dUtil::CompileShader(L"Shaders/preview_skinned.hlsl", nullptr, "VS", "vs_5_1");
    auto ps = d3dUtil::CompileShader(L"Shaders/preview_skinned.hlsl", nullptr, "PS", "ps_5_1");
    if (!vs || !ps)
        return false;

    // 根参数：b0 = CBV（PreviewCB），t0,space1 = SRV（骨骼缓冲 Root SRV）
    CD3DX12_ROOT_PARAMETER params[2];
    params[0].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_ALL);
    params[1].InitAsShaderResourceView(0, 1, D3D12_SHADER_VISIBILITY_VERTEX);

    CD3DX12_ROOT_SIGNATURE_DESC rootSigDesc(2, params, 0, nullptr,
                                            D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);

    Microsoft::WRL::ComPtr<ID3DBlob> sigBlob, errBlob;
    HRESULT hr = D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
    if (FAILED(hr))
        return false;
    hr = device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                                     IID_PPV_ARGS(&m_skinnedPreviewRootSig));
    if (FAILED(hr))
        return false;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.pRootSignature = m_skinnedPreviewRootSig.Get();
    psoDesc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    psoDesc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    psoDesc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    psoDesc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 1;
    psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    psoDesc.SampleDesc.Count = 1;
    // 输入布局与 DxMeshSkinnedVertex（64B）完全匹配
    D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 36, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"BLENDWEIGHTS", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 44, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"BLENDINDICES", 0, DXGI_FORMAT_R8G8B8A8_UINT, 0, 60, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    psoDesc.InputLayout.NumElements = 6;
    psoDesc.InputLayout.pInputElementDescs = inputLayout;

    hr = device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_skinnedPreviewPSO));
    return SUCCEEDED(hr);
}

void AnimationViewportPanel::DestroySkinnedPreviewPSO() {
    m_skinnedPreviewPSO.Reset();
    m_skinnedPreviewRootSig.Reset();
}

// ========================================================================
// 骨骼缓冲（StructuredBuffer<float4x4>，UPLOAD 堆，每帧上传 m_boneTransforms）
// ========================================================================

bool AnimationViewportPanel::EnsureBoneBuffer(uint32_t boneCount) {
    if (boneCount == 0)
        return false;
    if (m_boneBuffer.IsValid() && m_boneBufferCapacity >= boneCount)
        return true;

    DestroyBoneBuffer();

    auto *device = m_context->DeviceContext->GetDevice();
    auto &gpuMgr = DX12Engine::Resource::GpuResourceManager::GetInstance();

    // 缓冲大小 = boneCount × float4x4（64B）；按 256 对齐向上取整（SRV 需 4 对齐即可，256 更稳）
    size_t byteSize = static_cast<size_t>(boneCount) * 64;
    m_boneBuffer = gpuMgr.CreateBuffer(device, byteSize, L"AnimationViewportBoneBuffer", D3D12_HEAP_TYPE_UPLOAD,
                                       D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!m_boneBuffer.IsValid())
        return false;

    ID3D12Resource *res = gpuMgr.GetResource(m_boneBuffer);
    if (!res) {
        DestroyBoneBuffer();
        return false;
    }
    m_boneBufferAddr = res->GetGPUVirtualAddress();
    m_boneBufferCapacity = boneCount;
    return true;
}

void AnimationViewportPanel::UploadBoneTransforms() {
    if (!m_boneBuffer.IsValid() || m_boneBufferAddr == 0)
        return;
    if (m_boneTransforms.empty())
        return;
    if (m_boneTransforms.size() > m_boneBufferCapacity)
        return;

    auto &gpuMgr = DX12Engine::Resource::GpuResourceManager::GetInstance();
    ID3D12Resource *res = gpuMgr.GetResource(m_boneBuffer);
    if (!res)
        return;

    void *mapped = nullptr;
    if (FAILED(res->Map(0, nullptr, &mapped)))
        return;
    memcpy(mapped, m_boneTransforms.data(), m_boneTransforms.size() * sizeof(DirectX::XMFLOAT4X4));
    res->Unmap(0, nullptr);
}

void AnimationViewportPanel::DestroyBoneBuffer() {
    if (m_boneBuffer.IsValid()) {
        DX12Engine::Resource::GpuResourceManager::GetInstance().Release(m_boneBuffer, UINT64_MAX);
    }
    m_boneBuffer = {};
    m_boneBufferAddr = 0;
    m_boneBufferCapacity = 0;
}

// ========================================================================
// 骨骼线框绘制：父→子连线（骨骼位置取自 m_boneTransforms 的平移分量）
// 顶点上传：FrameScratchAllocator（临时，每帧）
// ========================================================================

void AnimationViewportPanel::DrawBoneLines(ID3D12GraphicsCommandList *d, const DirectX::XMMATRIX &viewProj) {
    if (!m_showBones || !m_boneLinePSO || !m_boneLineRootSig)
        return;
    if (!m_skeleton.IsValid() || !m_context || !m_context->SkeletonMgr)
        return;

    const auto *skeleton = m_context->SkeletonMgr->GetSkeleton(m_skeleton);
    if (!skeleton || skeleton->BoneCount() == 0)
        return;
    if (m_boneTransforms.size() != skeleton->BoneCount())
        return;

    // 收集所有骨骼世界位置（最终矩阵的平移分量）
    std::vector<DirectX::XMFLOAT3> positions(skeleton->BoneCount());
    for (uint32_t i = 0; i < skeleton->BoneCount(); ++i) {
        const auto &m = m_boneTransforms[i];
        positions[i] = DirectX::XMFLOAT3(m.m[3][0], m.m[3][1], m.m[3][2]);
    }

    // 父→子连线顶点对
    std::vector<DirectX::XMFLOAT3> lineVerts;
    for (uint32_t i = 0; i < skeleton->BoneCount(); ++i) {
        int parent = skeleton->BoneHierarchy[i];
        if (parent < 0 || parent >= static_cast<int>(skeleton->BoneCount()))
            continue;
        lineVerts.push_back(positions[parent]);
        lineVerts.push_back(positions[i]);
    }
    if (lineVerts.empty())
        return;

    auto *scratch = m_scratchAlloc;
    if (!scratch)
        return;
    uint32_t byteSize = static_cast<uint32_t>(lineVerts.size() * sizeof(DirectX::XMFLOAT3));
    auto sa = scratch->Allocate(byteSize, 16);
    if (!sa.cpuPtr)
        return;
    memcpy(sa.cpuPtr, lineVerts.data(), byteSize);

    // CB：viewProj（与 RenderFrame 相同的相机）
    auto cb = scratch->Allocate(sizeof(DirectX::XMMATRIX), 256);
    if (!cb.cpuPtr)
        return;
    DirectX::XMMATRIX vp = DirectX::XMMatrixTranspose(viewProj); // CB 行主序
    memcpy(cb.cpuPtr, &vp, sizeof(DirectX::XMMATRIX));

    d->SetPipelineState(m_boneLinePSO.Get());
    d->SetGraphicsRootSignature(m_boneLineRootSig.Get());
    d->SetGraphicsRootConstantBufferView(0, cb.gpuAddr);

    D3D12_VERTEX_BUFFER_VIEW vbView = {};
    vbView.BufferLocation = sa.gpuAddr;
    vbView.SizeInBytes = byteSize;
    vbView.StrideInBytes = sizeof(DirectX::XMFLOAT3);
    d->IASetVertexBuffers(0, 1, &vbView);
    d->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST);
    d->DrawInstanced(static_cast<UINT>(lineVerts.size()), 1, 0, 0);
}

// ========================================================================
// 离屏 RT（空 RT 显示）
// ========================================================================

bool AnimationViewportPanel::CreatePreviewRenderTarget(uint32_t width, uint32_t height) {
    DestroyPreviewRenderTarget();

    auto *device = m_context->DeviceContext->GetDevice();
    auto *rtPool = m_context->RenderTargetPool;

    DX12Engine::Resource::RenderTargetDesc rtDesc = {};
    rtDesc.width = width;
    rtDesc.height = height;
    rtDesc.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtDesc.mipLevels = 1;
    rtDesc.arraySize = 1;
    rtDesc.sampleDesc = {1, 0};
    rtDesc.flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    rtDesc.clearValue = {DXGI_FORMAT_R8G8B8A8_UNORM, {0.12f, 0.12f, 0.14f, 1.0f}};
    rtDesc.name = L"AnimationViewportRT";

    // EditorViewport 堆隔离（项目约束：多堆模式必须显式传 HeapTag）
    m_renderTarget = rtPool->Allocate(rtDesc, DX12Engine::Resource::HeapTag::EditorViewport);
    if (!m_renderTarget.IsValid())
        return false;

    // 在 ImGui 描述符堆中分配输出 SRV
    auto &debugUI = DX12Engine::DebugUI::DebugUIManager::Get();
    debugUI.AllocateSrvDescriptor(&m_srvCpu, &m_srvGpu);
    if (m_srvCpu.ptr == 0 || m_srvGpu.ptr == 0) {
        rtPool->Free(m_renderTarget, 0);
        m_renderTarget = {};
        return false;
    }

    ID3D12Resource *rtRes = rtPool->GetResource(m_renderTarget);
    if (!rtRes) {
        debugUI.FreeSrvDescriptor(m_srvCpu, m_srvGpu);
        m_srvCpu = {};
        m_srvGpu = {};
        rtPool->Free(m_renderTarget, 0);
        m_renderTarget = {};
        return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(rtRes, &srvDesc, m_srvCpu);
    m_outputSRV = m_srvGpu;

    m_rtWidth = width;
    m_rtHeight = height;
    return true;
}

void AnimationViewportPanel::DestroyPreviewRenderTarget() {
    if (m_renderTarget.IsValid() && m_context && m_context->RenderTargetPool) {
        m_context->RenderTargetPool->Free(m_renderTarget, 0);
    }
    m_renderTarget = {};
    if (m_srvCpu.ptr != 0) {
        DX12Engine::DebugUI::DebugUIManager::Get().FreeSrvDescriptor(m_srvCpu, m_srvGpu);
    }
    m_srvCpu = {};
    m_srvGpu = {};
    m_outputSRV = {};
    m_rtWidth = m_rtHeight = 0;
}

// ========================================================================
// 骨骼树大纲（资产级，按 BoneHierarchy 层级展开）
// ========================================================================

void AnimationViewportPanel::DrawBoneTree() {
    if (!m_skeleton.IsValid() || !m_context || !m_context->SkeletonMgr) {
        ImGui::TextDisabled("%s", EditorStrings::Get("animation_viewport.no_skeleton", "No skeleton"));
        return;
    }

    const auto *skeleton = m_context->SkeletonMgr->GetSkeleton(m_skeleton);
    if (!skeleton || skeleton->BoneCount() == 0) {
        ImGui::TextDisabled("%s", EditorStrings::Get("animation_viewport.no_skeleton", "No skeleton"));
        return;
    }

    const auto &bones = skeleton->BoneNames;
    const auto &parents = skeleton->BoneHierarchy;

    ImGui::TextUnformatted(EditorStrings::Get("animation_viewport.bones", "Bones"));
    ImGui::Separator();

    // 子骨骼索引表（父 → 子列表），用于层级展开
    std::vector<std::vector<int>> children(bones.size());
    std::vector<int> roots;
    for (int i = 0; i < static_cast<int>(bones.size()); ++i) {
        int p = parents[i];
        if (p >= 0 && p < static_cast<int>(bones.size()))
            children[p].push_back(i);
        else
            roots.push_back(i);
    }

    ImGui::BeginChild("##BoneTreeList");
    // 递归绘制（深度优先）
    std::function<void(int, int)> drawNode = [&](int index, int depth) {
        std::string label = bones[index].empty() ? ("Bone " + std::to_string(index)) : bones[index];
        ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow;
        bool isLeaf = children[index].empty();
        if (isLeaf)
            flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
        if (index == m_selectedBoneIndex)
            flags |= ImGuiTreeNodeFlags_Selected;

        bool open = ImGui::TreeNodeEx((label + "##" + std::to_string(index)).c_str(), flags, "%s", label.c_str());
        if (ImGui::IsItemClicked()) {
            m_selectedBoneIndex = index;
        }
        if (!isLeaf && open) {
            for (int child : children[index])
                drawNode(child, depth + 1);
            ImGui::TreePop();
        }
    };
    for (int root : roots)
        drawNode(root, 0);
    ImGui::EndChild();
}

// ========================================================================
// 选中骨骼属性（TRS 调试 + 层级信息）
// ========================================================================

void AnimationViewportPanel::DrawBoneProperties() {
    if (m_selectedBoneIndex < 0 || !m_skeleton.IsValid() || !m_context || !m_context->SkeletonMgr) {
        ImGui::TextDisabled("%s", EditorStrings::Get("animation_viewport.select_bone", "Select a bone"));
        return;
    }

    const auto *skeleton = m_context->SkeletonMgr->GetSkeleton(m_skeleton);
    if (!skeleton || m_selectedBoneIndex >= static_cast<int>(skeleton->BoneCount()))
        return;

    const auto &bones = skeleton->BoneNames;
    int idx = m_selectedBoneIndex;
    std::string name =
        (idx < static_cast<int>(bones.size()) && !bones[idx].empty()) ? bones[idx] : ("Bone " + std::to_string(idx));

    ImGui::TextUnformatted(EditorStrings::Get("animation_viewport.bone_props", "Bone Properties"));
    ImGui::Separator();

    ImGui::TextUnformatted(name.c_str());

    // 层级信息
    int parent = skeleton->BoneHierarchy[idx];
    ImGui::Text("%s: %d", EditorStrings::Get("animation_viewport.parent", "Parent"), parent);
    if (parent >= 0 && parent < static_cast<int>(bones.size()))
        ImGui::SameLine();
    if (parent >= 0 && parent < static_cast<int>(bones.size())) {
        ImGui::TextDisabled("(%s)", bones[parent].c_str());
    }

    // 当前帧骨骼最终矩阵（转置后，行主序）——调试用只读显示
    if (idx < static_cast<int>(m_boneTransforms.size())) {
        const auto &m = m_boneTransforms[idx];
        ImGui::Separator();
        ImGui::TextUnformatted(EditorStrings::Get("animation_viewport.final_matrix", "Final Matrix (T)"));
        char buf[256];
        for (int row = 0; row < 4; ++row) {
            snprintf(buf, sizeof(buf), "%.3f %.3f %.3f %.3f", m.m[row][0], m.m[row][1], m.m[row][2], m.m[row][3]);
            ImGui::TextDisabled("%s", buf);
        }
    } else {
        ImGui::TextDisabled("%s", EditorStrings::Get("animation_viewport.no_matrix", "No matrix (clip not sampled)"));
    }
}

// ========================================================================
// 轨道相机
// ========================================================================

void AnimationViewportPanel::SetCameraTarget(float x, float y, float z) {
    m_target[0] = x;
    m_target[1] = y;
    m_target[2] = z;
}

void AnimationViewportPanel::ResetCamera() {
    m_yaw = 0.6f;
    m_pitch = 0.35f;
    m_distance = 8.0f;
    m_target[0] = 0.0f;
    m_target[1] = 1.0f;
    m_target[2] = 0.0f;
}

// ========================================================================
// 资产扫描（Content/Models/*.dxmesh, *.bone, Content/Animations/*.anim）
// ========================================================================

void AnimationViewportPanel::ScanAssets() {
    m_meshPaths.clear();
    m_bonePaths.clear();
    m_clipPaths.clear();

    if (!m_context || !m_context->ProjectConfig)
        return;

    std::filesystem::path contentRoot(m_context->ProjectConfig->ContentRoot);
    if (contentRoot.empty())
        return;

    // .dxmesh / .bone：递归扫描 Content/Models
    std::filesystem::path modelsDir = contentRoot / "Models";
    if (std::filesystem::exists(modelsDir)) {
        for (auto &entry : std::filesystem::recursive_directory_iterator(modelsDir)) {
            if (!entry.is_regular_file())
                continue;
            std::string ext = entry.path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
            if (ext == ".dxmesh")
                m_meshPaths.push_back(entry.path().string());
            else if (ext == ".bone")
                m_bonePaths.push_back(entry.path().string());
        }
    }

    // .anim：递归扫描 Content/Animations
    std::filesystem::path animDir = contentRoot / "Animations";
    if (std::filesystem::exists(animDir)) {
        for (auto &entry : std::filesystem::recursive_directory_iterator(animDir)) {
            if (!entry.is_regular_file())
                continue;
            std::string ext = entry.path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
            if (ext == ".anim")
                m_clipPaths.push_back(entry.path().string());
        }
    }

    std::sort(m_meshPaths.begin(), m_meshPaths.end());
    std::sort(m_bonePaths.begin(), m_bonePaths.end());
    std::sort(m_clipPaths.begin(), m_clipPaths.end());
    m_assetsScanned = true;

    if (m_context && m_context->Logging)
        m_context->Logging->Info("[AnimationViewport] Asset scan: {} meshes, {} skeletons, {} clips (root={})",
                                 m_meshPaths.size(), m_bonePaths.size(), m_clipPaths.size(), contentRoot.string());
}

// ========================================================================
// 资产加载
// ========================================================================

void AnimationViewportPanel::LoadMesh(int index) {
    if (index < 0 || index >= static_cast<int>(m_meshPaths.size())) {
        if (m_context && m_context->Logging)
            m_context->Logging->Warn("[AnimationViewport] LoadMesh: invalid index {}", index);
        return;
    }

    std::string path = m_meshPaths[index];
    if (m_context && m_context->Logging)
        m_context->Logging->Info("[AnimationViewport] LoadMesh requested: {}", path);

    // 释放旧几何体
    if (m_mesh.IsValid() && m_context->GeometryResourceManager)
        m_context->GeometryResourceManager->Release(m_mesh, UINT64_MAX);
    m_mesh = DX12Engine::Resource::GeometryHandle::Invalid();

    DX12Engine::Resource::AssetManager::GetInstance().Load(path, [this](
                                                                     const DX12Engine::Resource::AssetResult &result) {
        if (!result.success) {
            if (m_context && m_context->Logging)
                m_context->Logging->Warn("[AnimationViewport] Mesh load failed: {}", result.path);
            return;
        }
        m_mesh = result.geometryHandle;
        const auto *mesh =
            m_context->GeometryResourceManager->GetGeometry<DX12Engine::Resource::TriangleMesh>(result.geometryHandle);
        if (mesh && m_context->Logging)
            m_context->Logging->Info("[AnimationViewport] Mesh loaded: {} (verts={}, indices={})", result.path,
                                     mesh->vertexCount, mesh->indexCount);
    });
}

void AnimationViewportPanel::LoadSkeleton(int index) {
    if (index < 0 || index >= static_cast<int>(m_bonePaths.size())) {
        if (m_context && m_context->Logging)
            m_context->Logging->Warn("[AnimationViewport] LoadSkeleton: invalid index {}", index);
        return;
    }

    if (!m_context->SkeletonMgr) {
        if (m_context && m_context->Logging)
            m_context->Logging->Warn("[AnimationViewport] LoadSkeleton: SkeletonMgr is null");
        return;
    }
    if (m_context && m_context->Logging)
        m_context->Logging->Info("[AnimationViewport] LoadSkeleton requested: {}", m_bonePaths[index]);

    m_skeleton = DX12Engine::Resource::SkeletonHandle::Invalid();
    m_skeleton = m_context->SkeletonMgr->LoadFromJSON(m_bonePaths[index]);
    if (m_skeleton.IsValid() && m_context->Logging)
        m_context->Logging->Info("[AnimationViewport] Skeleton loaded: {}", m_bonePaths[index]);
    else if (m_context && m_context->Logging)
        m_context->Logging->Warn("[AnimationViewport] Skeleton load FAILED: {}", m_bonePaths[index]);
}

void AnimationViewportPanel::LoadClip(int index) {
    if (index < 0 || index >= static_cast<int>(m_clipPaths.size())) {
        if (m_context && m_context->Logging)
            m_context->Logging->Warn("[AnimationViewport] LoadClip: invalid index {}", index);
        return;
    }

    if (!m_context->AnimationMgr || !m_skeleton.IsValid()) {
        if (m_context && m_context->Logging)
            m_context->Logging->Warn("[AnimationViewport] LoadClip: AnimationMgr null or skeleton not loaded");
        return;
    }
    if (m_context && m_context->Logging)
        m_context->Logging->Info("[AnimationViewport] LoadClip requested: {}", m_clipPaths[index]);

    // 从骨架获取骨骼名列表（.anim 通道按骨骼名匹配）
    const auto *skeleton = m_context->SkeletonMgr->GetSkeleton(m_skeleton);
    if (!skeleton)
        return;
    const auto &boneNames = skeleton->BoneNames;

    m_clip = DX12Engine::Resource::ClipHandle::Invalid();
    m_clip = m_context->AnimationMgr->LoadFromJSON(m_clipPaths[index], boneNames);
    if (m_clip.IsValid() && m_context->Logging)
        m_context->Logging->Info("[AnimationViewport] Clip loaded: {}", m_clipPaths[index]);
    else if (m_context && m_context->Logging)
        m_context->Logging->Warn("[AnimationViewport] Clip load FAILED: {}", m_clipPaths[index]);
}

// ========================================================================
// Draw — 窗口 + 轨道相机 + 资产选择 + 静态帧
// ========================================================================

void AnimationViewportPanel::Draw(float deltaTime) {
    if (!m_visible || !m_initialized)
        return;

    if (!m_assetsScanned)
        ScanAssets();

    // 播放推进（在 UI 之前更新，保证 Seek 滑条显示最新值）
    AdvancePlayback(deltaTime);

    ImGui::Begin(GetWindowName(), &m_visible);

    // ── 工具栏：资产选择 ──
    DrawToolbar();
    ImGui::Separator();

    // ── 播放控制条 ──
    DrawPlaybackBar();
    ImGui::Separator();

    // ── 主体：左侧骨骼树大纲 + 中央视口 + 右侧骨骼属性 ──
    ImGui::BeginChild("##AnimViewportBody");
    {
        // 左侧大纲（~200px）
        ImGui::BeginChild("##AnimBoneTree", ImVec2(200.0f, 0.0f), true);
        DrawBoneTree();
        ImGui::EndChild();
        ImGui::SameLine();

        // 中央视口（占满剩余宽度）
        ImGui::BeginChild("##AnimViewportCenter");
        DrawViewport();
        ImGui::EndChild();

        // 右侧属性（~220px）
        ImGui::SameLine();
        ImGui::BeginChild("##AnimBoneProps", ImVec2(220.0f, 0.0f), true);
        DrawBoneProperties();
        ImGui::EndChild();
    }
    ImGui::EndChild();

    ImGui::Separator();

    // ── 信息栏 ──
    DrawStatusBar();

    ImGui::End();
}

// ========================================================================
// 播放推进：timePosition += dt × speed，loop 回绕到 duration
// ========================================================================

void AnimationViewportPanel::AdvancePlayback(float dt) {
    if (!m_isPlaying || !m_clip.IsValid() || !m_context || !m_context->AnimationMgr)
        return;

    const auto *clip = m_context->AnimationMgr->GetClip(m_clip);
    if (!clip)
        return;

    float duration = clip->GetClipEndTime();
    if (duration <= 0.0f)
        return;

    m_timePosition += dt * m_playSpeed;
    if (m_loop) {
        // 循环回绕
        while (m_timePosition > duration)
            m_timePosition -= duration;
    } else {
        // 非循环：钳制到末尾并暂停
        if (m_timePosition > duration) {
            m_timePosition = duration;
            m_isPlaying = false;
        }
    }

    // 采样骨骼矩阵（供状态栏与后续蒙皮渲染/骨骼线框）
    SampleBoneTransforms();
}

// ========================================================================
// CPU 采样骨骼最终矩阵（复用 SkeletonData::GetFinalTransforms 合成逻辑：
//   toParent（clip 插值）→ toRoot（层级累乘）→ final = BoneOffsets × toRoot）
// ========================================================================

void AnimationViewportPanel::SampleBoneTransforms() {
    m_boneTransforms.clear();
    if (!m_skeleton.IsValid() || !m_clip.IsValid())
        return;
    if (!m_context || !m_context->SkeletonMgr || !m_context->AnimationMgr)
        return;

    const auto *skeleton = m_context->SkeletonMgr->GetSkeleton(m_skeleton);
    const auto *clip = m_context->AnimationMgr->GetClip(m_clip);
    if (!skeleton || !clip)
        return;

    uint32_t numBones = skeleton->BoneCount();
    if (numBones == 0)
        return;

    // 每骨骼局部变换（clip 插值；缺通道回退恒等）
    std::vector<DirectX::XMFLOAT4X4> toParent(numBones);
    clip->Interpolate(m_timePosition, toParent);

    // 到根空间的变换（toRoot = toParent × parentToRoot）
    std::vector<DirectX::XMFLOAT4X4> toRoot(numBones);
    toRoot[0] = toParent[0];
    for (uint32_t i = 1; i < numBones; ++i) {
        DirectX::XMMATRIX local = DirectX::XMLoadFloat4x4(&toParent[i]);
        int parent = skeleton->BoneHierarchy[i];
        DirectX::XMMATRIX parentToRoot = DirectX::XMLoadFloat4x4(&toRoot[parent]);
        DirectX::XMMATRIX toRootM = DirectX::XMMatrixMultiply(local, parentToRoot);
        DirectX::XMStoreFloat4x4(&toRoot[i], toRootM);
    }

    // 最终变换 = BoneOffsets × toRoot（转置后供 GPU）
    m_boneTransforms.resize(numBones);
    for (uint32_t i = 0; i < numBones; ++i) {
        DirectX::XMMATRIX offset = DirectX::XMLoadFloat4x4(&skeleton->BoneOffsets[i]);
        DirectX::XMMATRIX root = DirectX::XMLoadFloat4x4(&toRoot[i]);
        DirectX::XMMATRIX final = DirectX::XMMatrixMultiply(offset, root);
        DirectX::XMStoreFloat4x4(&m_boneTransforms[i], DirectX::XMMatrixTranspose(final));
    }
}

// ========================================================================
// 播放控制条：Play/Pause/Stop + Seek 滑条 + Speed 滑块 + Loop 勾选
// ========================================================================

void AnimationViewportPanel::DrawPlaybackBar() {
    bool hasClip = m_clip.IsValid() && m_context && m_context->AnimationMgr;
    float duration = 0.0f;
    if (hasClip) {
        const auto *clip = m_context->AnimationMgr->GetClip(m_clip);
        if (clip)
            duration = clip->GetClipEndTime();
    }

    // ── 播放/暂停按钮 ──
    if (hasClip) {
        if (m_isPlaying) {
            if (ImGui::Button(EditorStrings::Get("animation_viewport.pause", "Pause"))) {
                m_isPlaying = false;
            }
        } else {
            if (ImGui::Button(EditorStrings::Get("animation_viewport.play", "Play"))) {
                m_isPlaying = true;
            }
        }
        ImGui::SameLine();

        // ── Stop：回零并暂停 ──
        if (ImGui::Button(EditorStrings::Get("animation_viewport.stop", "Stop"))) {
            m_timePosition = 0.0f;
            m_isPlaying = false;
            SampleBoneTransforms();
        }
        ImGui::SameLine();

        // ── Seek 滑条（暂停推进时调帧） ──
        ImGui::SetNextItemWidth(220.0f);
        float t = m_timePosition;
        if (ImGui::SliderFloat("##Seek", &t, 0.0f, duration > 0.0f ? duration : 1.0f, "%.2fs")) {
            m_timePosition = t;
            SampleBoneTransforms();
        }
        ImGui::SameLine();

        // ── Speed 滑块 ──
        ImGui::SetNextItemWidth(90.0f);
        ImGui::SliderFloat("##PlaybackSpeed", &m_playSpeed, 0.1f, 4.0f, "x%.1f");

        // ── Loop 勾选 ──
        ImGui::SameLine();
        ImGui::Checkbox(EditorStrings::Get("animation_viewport.loop", "Loop"), &m_loop);
    } else {
        ImGui::TextDisabled("%s", EditorStrings::Get("animation_viewport.select_clip", "Select a clip to play"));
    }

    // 显示当前帧 / 总时长
    ImGui::SameLine(0.0f, 16.0f);
    char buf[64];
    snprintf(buf, sizeof(buf), "%s %.2fs / %.2fs", EditorStrings::Get("animation_viewport.time", "Time"),
             m_timePosition, hasClip ? duration : 0.0f);
    ImGui::TextDisabled("%s", buf);
}

void AnimationViewportPanel::DrawToolbar() {
    auto ComboWithLabel = [](const char *label, const char *id, int *selected, const std::vector<std::string> &items) {
        ImGui::TextUnformatted(label);
        ImGui::SameLine();
        // preview 必须用局部 std::string 持有，不能直接取临时 string 的 c_str()（悬垂指针）
        std::string previewName;
        if (items.empty())
            previewName = "-";
        else if (*selected >= 0 && *selected < static_cast<int>(items.size()))
            previewName = std::filesystem::path(items[*selected]).filename().string();
        else
            previewName = "-";
        if (ImGui::BeginCombo(id, previewName.c_str())) {
            for (int i = 0; i < static_cast<int>(items.size()); ++i) {
                bool isSelected = (i == *selected);
                std::string itemName = std::filesystem::path(items[i]).filename().string();
                if (ImGui::Selectable(itemName.c_str(), isSelected)) {
                    *selected = i;
                }
            }
            ImGui::EndCombo();
        }
    };

    // 资产选择（.dxmesh）
    ComboWithLabel(EditorStrings::Get("animation_viewport.mesh", "Mesh"), "##AnimMesh", &m_selectedMesh, m_meshPaths);
    if (m_selectedMesh >= 0 && !m_mesh.IsValid())
        LoadMesh(m_selectedMesh);

    ImGui::SameLine();
    // 骨架选择（.bone）
    ComboWithLabel(EditorStrings::Get("animation_viewport.skeleton", "Skeleton"), "##AnimBone", &m_selectedBone,
                   m_bonePaths);
    if (m_selectedBone >= 0 && !m_skeleton.IsValid())
        LoadSkeleton(m_selectedBone);

    ImGui::SameLine();
    // 剪辑选择（.anim）
    ComboWithLabel(EditorStrings::Get("animation_viewport.clip", "Clip"), "##AnimClip", &m_selectedClip, m_clipPaths);
    if (m_selectedClip >= 0 && !m_clip.IsValid())
        LoadClip(m_selectedClip);

    ImGui::SameLine();
    if (ImGui::Button(EditorStrings::Get("animation_viewport.reset_camera", "Reset Camera"))) {
        ResetCamera();
    }

    ImGui::SameLine();
    ImGui::Checkbox(EditorStrings::Get("animation_viewport.show_bones", "Show Bones"), &m_showBones);
}

void AnimationViewportPanel::DrawViewport() {
    if (m_outputSRV.ptr == 0)
        return;

    ImVec2 avail = ImGui::GetContentRegionAvail();
    // 保留底部信息栏高度
    avail.y -= 24.0f;
    if (avail.x < 32.0f || avail.y < 32.0f)
        return;

    // 轨道相机交互：左键拖拽旋转 / 滚轮缩放 / 中键平移
    bool hovered = ImGui::IsWindowHovered();
    ImGui::Image((ImTextureID)m_outputSRV.ptr, avail);

    if (hovered && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
        ImVec2 delta = ImGui::GetIO().MouseDelta;
        m_yaw += delta.x * 0.01f;
        m_pitch += delta.y * 0.01f;
        if (m_pitch > 1.55f)
            m_pitch = 1.55f;
        if (m_pitch < -1.55f)
            m_pitch = -1.55f;
    }
    if (hovered && ImGui::IsMouseDragging(ImGuiMouseButton_Middle)) {
        ImVec2 delta = ImGui::GetIO().MouseDelta;
        m_target[0] -= delta.x * 0.01f * m_distance;
        m_target[1] += delta.y * 0.01f * m_distance;
    }
    if (hovered) {
        float wheel = ImGui::GetIO().MouseWheel;
        if (wheel != 0.0f) {
            m_distance -= wheel * m_distance * 0.1f;
            if (m_distance < 0.5f)
                m_distance = 0.5f;
            if (m_distance > 100.0f)
                m_distance = 100.0f;
        }
    }

    // 无资产提示
    if (!m_mesh.IsValid()) {
        ImVec2 textSize =
            ImGui::CalcTextSize(EditorStrings::Get("animation_viewport.hint", "Load an asset to preview"));
        ImGui::SetCursorScreenPos(ImVec2(ImGui::GetItemRectMin().x + (avail.x - textSize.x) * 0.5f,
                                         ImGui::GetItemRectMin().y + (avail.y - textSize.y) * 0.5f));
        ImGui::TextDisabled("%s", EditorStrings::Get("animation_viewport.hint", "Load an asset to preview"));
    }
}

void AnimationViewportPanel::DrawStatusBar() {
    const char *boneName = "-";
    const char *clipName = "-";
    if (m_skeleton.IsValid() && m_context && m_context->SkeletonMgr) {
        const auto *skel = m_context->SkeletonMgr->GetSkeleton(m_skeleton);
        if (skel) {
            static char buf[64];
            snprintf(buf, sizeof(buf), "%u", skel->BoneCount());
            boneName = buf;
        }
    }
    if (m_clip.IsValid() && m_context && m_context->AnimationMgr) {
        const auto *clip = m_context->AnimationMgr->GetClip(m_clip);
        if (clip) {
            static char buf[64];
            snprintf(buf, sizeof(buf), "%.2fs", clip->GetClipEndTime());
            clipName = buf;
        }
    }

    ImGui::TextUnformatted(EditorStrings::Get("animation_viewport.status", "Status"));
    ImGui::SameLine();
    ImGui::TextDisabled("RT %ux%u | bones %s | clip %s", m_rtWidth, m_rtHeight, boneName, clipName);
}

// ========================================================================
// RenderFrame — 静态帧渲染（Editor 在 Render 阶段调用，仿 PreviewRenderSystem）
//
// 顶点已烘焙到绑定世界坐标（fbxs2dxmesh），rest pose 直接渲染顶点，
// 无需骨骼矩阵。复用 PreviewPBRRenderer 的 PSO（输入布局兼容前 44 字节）。
// ========================================================================

void AnimationViewportPanel::RenderFrame() {
    if (!m_initialized || !m_previewRenderer || !m_previewRenderer->IsInitialized())
        return;
    if (!m_mesh.IsValid() || !m_context || !m_context->GeometryResourceManager)
        return;

    const auto *mesh = m_context->GeometryResourceManager->GetGeometry<DX12Engine::Resource::TriangleMesh>(m_mesh);
    if (!mesh || !mesh->isGpuReady)
        return;

    auto &gpuMgr = DX12Engine::Resource::GpuResourceManager::GetInstance();
    ID3D12Resource *vbResource = gpuMgr.GetResource(mesh->vertexBufferHandle);
    ID3D12Resource *ibResource = gpuMgr.GetResource(mesh->indexBufferHandle);
    if (!vbResource || !ibResource)
        return;

    // 资源可用性检查必须全部在 Acquire 之前完成（API_Constraints.md 附录 §1 /
    // .atomcode.md 规则 26：early-return 不能发生在分配器获取之后，否则 cmdH/allocH 泄漏）
    auto *rtPool = m_context->RenderTargetPool;
    ID3D12Resource *rtRes = rtPool->GetResource(m_renderTarget);
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = rtPool->GetRtvHandle(m_renderTarget);
    if (!rtRes || rtvHandle.ptr == 0)
        return;

    auto *deviceCtx = m_context->DeviceContext;
    auto &cmdMgr = deviceCtx->GetCommandManager();
    uint64_t completedFence = m_context->GetFenceValue(D3D12_COMMAND_LIST_TYPE_DIRECT);
    auto allocHandle = cmdMgr.AcquireAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(completedFence);
    auto *alloc = cmdMgr.GetAllocator<D3D12_COMMAND_LIST_TYPE_DIRECT>(allocHandle);
    auto cmdHandle = cmdMgr.AcquireCommandListHandle<D3D12_COMMAND_LIST_TYPE_DIRECT>(alloc);
    auto cmdList = cmdMgr.GetCommandList<D3D12_COMMAND_LIST_TYPE_DIRECT>(cmdHandle);
    auto *d = cmdList.Get();

    // Barrier: COMMON → RENDER_TARGET
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = rtRes;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    d->ResourceBarrier(1, &b);

    // 清屏 + 视口/裁剪矩形（全屏 RT，非主渲染：必须显式设置）
    const float cc[] = {0.12f, 0.12f, 0.14f, 1.0f};
    d->ClearRenderTargetView(rtvHandle, cc, 0, nullptr);
    D3D12_VIEWPORT vp = {0, 0, (float)m_rtWidth, (float)m_rtHeight, 0.0f, 1.0f};
    D3D12_RECT sr = {0, 0, (LONG)m_rtWidth, (LONG)m_rtHeight};
    d->RSSetViewports(1, &vp);
    d->RSSetScissorRects(1, &sr);
    d->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);

    // 绑定 CBV_SRV_UAV 描述符堆（EditorViewport 堆）
    auto *descHeaps = m_context->DescriptorHeaps;
    if (descHeaps) {
        ID3D12DescriptorHeap *heaps[] = {
            descHeaps->GetHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, DX12Engine::Resource::HeapTag::EditorViewport)};
        d->SetDescriptorHeaps(1, heaps);
    }

    // 轨道相机 → view/proj（蒙皮与静态帧两分支共用）
    XMMATRIX world = XMMatrixIdentity();
    XMVECTOR eye =
        XMVectorSet(m_target[0] + m_distance * cosf(m_pitch) * sinf(m_yaw), m_target[1] + m_distance * sinf(m_pitch),
                    m_target[2] + m_distance * cosf(m_pitch) * cosf(m_yaw), 0.0f);
    XMVECTOR tgt = XMLoadFloat3(reinterpret_cast<const XMFLOAT3 *>(m_target));
    XMMATRIX view = XMMatrixLookAtLH(eye, tgt, XMVectorSet(0, 1, 0, 0));
    float aspect = (m_rtHeight > 0) ? (float)m_rtWidth / (float)m_rtHeight : 1.0f;
    XMMATRIX proj = DX12Engine::Renderer::Depth::PerspectiveFovLH(XMConvertToRadians(45.0f), aspect, 0.1f, 100.0f);

    // ── 骨骼缓冲：确保容量 + 上传当前帧骨骼矩阵（蒙皮渲染用，须在绘制前） ──
    bool boneBufferReady = false;
    if (m_skeleton.IsValid() && m_context && m_context->SkeletonMgr) {
        const auto *skeleton = m_context->SkeletonMgr->GetSkeleton(m_skeleton);
        if (skeleton && EnsureBoneBuffer(skeleton->BoneCount())) {
            UploadBoneTransforms();
            boneBufferReady = (m_boneBufferAddr != 0);
        }
    }

    if (boneBufferReady && m_skinnedPreviewPSO && m_skinnedPreviewRootSig) {
        // ── 蒙皮渲染（preview_skinned.hlsl：VS 按骨骼矩阵加权变形） ──
        d->SetPipelineState(m_skinnedPreviewPSO.Get());
        d->SetGraphicsRootSignature(m_skinnedPreviewRootSig.Get());

        // CB 布局（112B，与 preview_skinned.hlsl 的 PreviewCB 匹配）
        struct SkinnedPreviewCB {
            XMMATRIX viewProj;   // 64B
            XMFLOAT4 lightDir;   // 16B
            XMFLOAT4 lightColor; // 16B
            XMFLOAT4 baseColor;  // 16B
        };
        static_assert(sizeof(SkinnedPreviewCB) == 112, "SkinnedPreviewCB must be 112 bytes");

        SkinnedPreviewCB cb;
        cb.viewProj = view * proj;
        cb.lightDir = XMFLOAT4(0.0f, -1.0f, 0.0f, 0.0f);
        cb.lightColor = XMFLOAT4(1.2f, 1.2f, 1.2f, 0.0f);
        cb.baseColor = XMFLOAT4(0.6f, 0.6f, 0.65f, 1.0f);

        auto sa = DX12Engine::Renderer::ScratchAllocation{};
        if (m_scratchAlloc)
            sa = m_scratchAlloc->Allocate(sizeof(SkinnedPreviewCB));
        if (!sa.cpuPtr)
            return;
        memcpy(sa.cpuPtr, &cb, sizeof(SkinnedPreviewCB));

        // 根参数：0 = CB（b0），1 = 骨骼缓冲 SRV（t0,space1）
        d->SetGraphicsRootConstantBufferView(0, sa.gpuAddr);
        d->SetGraphicsRootShaderResourceView(1, m_boneBufferAddr);
    } else {
        // ── 静态帧（PreviewPBRRenderer PSO，顶点已烘焙到绑定世界坐标） ──
        d->SetPipelineState(m_previewRenderer->GetPSO());
        d->SetGraphicsRootSignature(m_previewRenderer->GetRootSignature());

        // CB 布局（256 bytes，与 PreviewPBRRenderer shader 匹配）
        struct PreviewCB {
            XMMATRIX worldViewProj;
            XMMATRIX world;
            XMFLOAT4 cameraPos;
            XMFLOAT4 lightDirection;
            XMFLOAT4 lightStrength;
            XMFLOAT4 baseColor;
            XMFLOAT4 emissive;
            XMFLOAT4 materialParams;
            uint32_t texIndices[4];
            XMFLOAT4 extra;
        };
        static_assert(sizeof(PreviewCB) == 256, "PreviewCB must be 256 bytes");

        PreviewCB cb;
        cb.worldViewProj = world * view * proj;
        cb.world = world;
        XMStoreFloat4(&cb.cameraPos, eye);
        cb.lightDirection = XMFLOAT4(0.0f, -1.0f, 0.0f, 0.0f);
        cb.lightStrength = XMFLOAT4(3.0f, 3.0f, 3.0f, 0.0f);
        cb.baseColor = XMFLOAT4(0.5f, 0.5f, 0.5f, 1.0f);
        cb.emissive = XMFLOAT4(0.0f, 0.0f, 0.0f, 0.0f);
        cb.materialParams = XMFLOAT4(0.5f, 0.5f, 1.0f, 1.0f);
        cb.texIndices[0] = 0xFFFFFFFFu;
        cb.texIndices[1] = 0xFFFFFFFFu;
        cb.texIndices[2] = 0xFFFFFFFFu;
        cb.texIndices[3] = 0xFFFFFFFFu;
        cb.extra = XMFLOAT4(0.0f, 1.0f, -1.0f, 0.0f);

        auto sa = DX12Engine::Renderer::ScratchAllocation{};
        if (m_scratchAlloc)
            sa = m_scratchAlloc->Allocate(sizeof(PreviewCB));
        if (!sa.cpuPtr)
            return;
        memcpy(sa.cpuPtr, &cb, sizeof(PreviewCB));

        // 根参数（与 PreviewPBRRenderer 根签名匹配：b0=CB, t0=texture）
        d->SetGraphicsRootConstantBufferView(0, sa.gpuAddr);
    }

    // 顶点/索引缓冲区
    D3D12_VERTEX_BUFFER_VIEW vbView;
    vbView.BufferLocation = vbResource->GetGPUVirtualAddress();
    vbView.StrideInBytes = mesh->vertexStride;
    vbView.SizeInBytes = static_cast<UINT>(mesh->vertexCount * mesh->vertexStride);
    d->IASetVertexBuffers(0, 1, &vbView);

    D3D12_INDEX_BUFFER_VIEW ibView;
    ibView.BufferLocation = ibResource->GetGPUVirtualAddress();
    ibView.Format = mesh->indexFormat;
    ibView.SizeInBytes = static_cast<UINT>(mesh->indexCount * (mesh->indexFormat == DXGI_FORMAT_R32_UINT ? 4 : 2));
    d->IASetIndexBuffer(&ibView);
    d->IASetPrimitiveTopology(mesh->topology);

    d->DrawIndexedInstanced(mesh->indexCount, 1, 0, 0, 0);

    // ── 骨骼线框叠加（调试，父→子连线） ──
    DrawBoneLines(d, view * proj);

    // 对称 Barrier: RENDER_TARGET → COMMON（项目约束 10：入口转换后必须出口还原）
    D3D12_RESOURCE_BARRIER b2 = {};
    b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b2.Transition.pResource = rtRes;
    b2.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b2.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    b2.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    d->ResourceBarrier(1, &b2);

    cmdList.Get()->Close();
    if (m_context && m_context->FrameDriver)
        m_context->FrameDriver->SubmitRenderCommand(DX12Engine::Scheduler::RenderPhase::PostProcess, cmdHandle);
}
