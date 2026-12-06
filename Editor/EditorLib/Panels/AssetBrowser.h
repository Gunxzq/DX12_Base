#pragma once

#include "Panels/IEditorPanel.h"
#include "ThirdParty/imgui/imgui.h"
#include <d3d12.h>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include <windows.h>
#include <wrl/client.h>

namespace DX12Engine::Renderer {
class CommandManager;
class D3D12DeviceContext;
class FrameScratchAllocator;
} // namespace DX12Engine::Renderer
class ThumbnailArray;
namespace DX12Engine::Boot {
class GameContext;
}

// ========================================================================
// EditorAssetManager — 资产管理器面板
//
// 功能：
//   - 面包屑路径导航（可点击切换目录）
//   - 左侧：目录树
//   - 右侧：大图标视图（使用 Windows 系统图标）
//   - 双击 .dxmesh 等资产文件时触发回调
// ========================================================================

class EditorAssetManager : public EditorUI::IEditorPanel {
public:
    /// 资产文件双击回调：void(const std::string& filePath)
    using AssetDoubleClickCallback = std::function<void(const std::string &)>;

    EditorAssetManager();
    ~EditorAssetManager();

    EditorAssetManager(const EditorAssetManager &) = delete;
    EditorAssetManager &operator=(const EditorAssetManager &) = delete;

    void SetContentRoot(const std::string &root);
    void SetDevice(ID3D12Device *device) { m_device = device; }
    void SetCommandManager(DX12Engine::Renderer::CommandManager *cmdMgr) { m_cmdMgr = cmdMgr; }

    // ── IEditorPanel ──
    const char *GetWindowName() const override { return "Asset Manager###AssetManager"; }
    const char *GetWindowLabelKey() const override { return "asset_manager"; }
    EditorUI::DockWindowId GetDockWindowId() const override { return EditorUI::DockWindowId::AssetManager; }
    EditorUI::DockZone GetDockZone() const override { return EditorUI::DockZone::CenterBottom; }
    void Draw(float deltaTime) override; // deltaTime 当前未使用，保留接口签名一致性

    bool IsVisible() const { return m_visible; }
    void SetVisible(bool visible) { m_visible = visible; }

    /// 设置资产文件双击回调
    void SetOnFileDoubleClick(AssetDoubleClickCallback callback) { m_onFileDoubleClick = std::move(callback); }
    /// 文档打开回调（2026-12-03 容器化 P1）：`.character` 等资产双击 → 交给 DocumentManager.Open
    void SetOnOpenDocument(AssetDoubleClickCallback callback) { m_onOpenDocument = std::move(callback); }

    /// 设置当前预览中的资产路径（用于图标高亮标识）
    void SetPreviewHighlightPath(const std::string &path) { m_previewHighlightPath = path; }

    /// 设置缩略图数组引用（供 DrawContentIcons 显示缩略图）
    void SetThumbnailArray(ThumbnailArray *array) { m_thumbnailArray = array; }

    /// 设置运行时上下文（由 Editor 注入；C5 后不再含预览管理器，仅注册双击回调）
    void SetRuntimeContext(ThumbnailArray *thumbnailArray, DX12Engine::Renderer::FrameScratchAllocator *scratchAlloc,
                           DX12Engine::Boot::GameContext *gameContext);

    /// 注册一个缩略图：将文件路径映射到 GPU 句柄
    void RegisterThumbnail(const std::string &filePath, D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle, uint32_t slice);

    /// 缩略图映射条目
    struct ThumbnailEntry {
        D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle = {};
        uint32_t slice = UINT32_MAX;
    };

    /// 移除所有指向指定 slice 的缩略图映射（当 slice 被复用时应调用）
    void RemoveThumbnailsBySlice(uint32_t slice);

    /// 获取缩略图映射表（供 Editor 在关闭时遍历写入磁盘缓存）
    const std::unordered_map<std::string, ThumbnailEntry> &GetThumbnailMap() const { return m_thumbnailMap; }

    /// 启动时从磁盘加载缓存的缩略图到 ThumbnailArray
    void LoadThumbnailPack(DX12Engine::Renderer::D3D12DeviceContext *deviceCtx);

private:
    void ScanDirectory(const std::filesystem::path &dirPath);
    void DrawBreadcrumb();
    void DrawDirectoryTree(const std::filesystem::path &dirPath);
    void DrawContentIcons();
    void OnFileDoubleClick(const std::string &filePath);

    /// 获取文件/文件夹的 Windows 系统图标（返回 ImTextureID 用于 ImGui::Image）
    ImTextureID GetIconTexture(const std::string &extension, bool isDirectory);

    std::string m_contentRoot;
    bool m_visible = true;
    ID3D12Device *m_device = nullptr;
    DX12Engine::Renderer::CommandManager *m_cmdMgr = nullptr;

    std::filesystem::path m_currentPath;

    struct DirEntry {
        std::filesystem::path path;
        std::string name;
        bool isDirectory = false;
        std::string extension;
    };
    std::vector<DirEntry> m_entries;

    // 图标缓存
    struct IconCacheEntry {
        Microsoft::WRL::ComPtr<ID3D12Resource> texture;
        D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle = {};
        D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle = {};
    };
    std::unordered_map<std::string, IconCacheEntry> m_iconCache;

    /// 资产文件双击回调
    AssetDoubleClickCallback m_onFileDoubleClick;
    AssetDoubleClickCallback m_onOpenDocument; // 文档打开（.character → DocumentManager、2026-12-03）

    float m_iconSize = 72.0f;
    float m_iconSpacing = 10.0f;

    /// 当前预览中的资产路径（用于图标高亮标识）
    std::string m_previewHighlightPath;

    /// 缩略图数组（来自 Editor，用于显示缩略图）
    ThumbnailArray *m_thumbnailArray = nullptr;

    /// 文件路径 → 缩略图 GPU SRV 句柄
    std::unordered_map<std::string, ThumbnailEntry> m_thumbnailMap;

    ThumbnailArray *m_thumbnailArrayForRender = nullptr;
    DX12Engine::Renderer::FrameScratchAllocator *m_scratchAlloc = nullptr;
    DX12Engine::Boot::GameContext *m_gameCtx = nullptr;
};