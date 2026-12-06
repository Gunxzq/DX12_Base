#include "AssetBrowser.h"
#include "Boot/GameContext.h"
#include "DebugUI/DebugUIManager.h"
#include "Config/EditorStrings.h"
#include "FileIconProvider.h"
#include "Preview/ThumbnailArray.h"
#include "Renderer/FrameResources/FrameScratchAllocator.h"
#include "Resource/Material/MaterialManager.h"
#include "Renderer/RHI/Command/CommandManager.h"
#include "Renderer/RHI/D3D12DeviceContext.h"
#include "Renderer/RHI/DepthConvention.h" // Reversed-Z 投影封装（禁止直接调 XMMatrix*LH）
#include "Resource/AssetManager/AssetManager.h"
#include "Resource/GpuResourceManager.h"
#include "Resource/Manager/GeometryResourceManager.h"
#include "Resource/Pool/RenderTargetPool.h"
#include "Resource/Texture/TextureManager.h"
#include "Resource/Utils/PathUtils.h"
#include "Scheduler/FrameDriver.h"
#include "ThirdParty/imgui/imgui.h"
#include <DirectXMath.h>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <shellapi.h>
#include <shlobj.h>
#include <vector>

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::World; // 环境/场景管理器已迁入 World
using namespace DX12Engine::Resource;
using namespace DX12Engine::Scheduler;
using namespace DX12Engine::System::Resource::Utils;

EditorAssetManager::EditorAssetManager() = default;
EditorAssetManager::~EditorAssetManager() {}

void EditorAssetManager::SetContentRoot(const std::string &root) {
    m_contentRoot = PathUtils::Normalize(root);
    m_currentPath = m_contentRoot;
    ScanDirectory(m_currentPath);
}

void EditorAssetManager::ScanDirectory(const std::filesystem::path &dirPath) {
    m_entries.clear();
    if (!std::filesystem::exists(dirPath))
        return;
    for (const auto &entry : std::filesystem::directory_iterator(dirPath)) {
        DirEntry de;
        de.path = entry.path();
        de.name = de.path.filename().string();
        de.isDirectory = entry.is_directory();
        de.extension = de.path.extension().string();
        for (auto &c : de.extension)
            c = (char)tolower(c);
        m_entries.push_back(de);
    }
    std::sort(m_entries.begin(), m_entries.end(), [](const DirEntry &a, const DirEntry &b) {
        if (a.isDirectory != b.isDirectory)
            return a.isDirectory > b.isDirectory;
        return a.name < b.name;
    });
}

ImTextureID EditorAssetManager::GetIconTexture(const std::string &extension, bool isDirectory) {
    // 回退到文本图块模式，图标资源管理器后续实现
    (void)extension;
    (void)isDirectory;
    return (ImTextureID)0;
}

void EditorAssetManager::RegisterThumbnail(const std::string &filePath, D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle,
                                           uint32_t slice) {
    if (gpuHandle.ptr == 0)
        return;
    ThumbnailEntry entry;
    entry.gpuHandle = gpuHandle;
    entry.slice = slice;
    m_thumbnailMap[filePath] = entry;
}

void EditorAssetManager::RemoveThumbnailsBySlice(uint32_t slice) {
    if (slice == UINT32_MAX)
        return;
    for (auto it = m_thumbnailMap.begin(); it != m_thumbnailMap.end();) {
        if (it->second.slice == slice)
            it = m_thumbnailMap.erase(it);
        else
            ++it;
    }
}

// ========================================================================
// 加载磁盘缓存的缩略图
// ========================================================================

void EditorAssetManager::LoadThumbnailPack(DX12Engine::Renderer::D3D12DeviceContext *deviceCtx) {
    if (!m_thumbnailArray || !deviceCtx || m_contentRoot.empty())
        return;

    std::string packPath = (std::filesystem::path(m_contentRoot) / "Cache/Thumbnails/thumbnails.thumb").string();
    if (!std::filesystem::exists(packPath))
        return;

    std::ifstream file(packPath, std::ios::binary);
    if (!file.is_open())
        return;

    uint32_t count = 0;
    file.read(reinterpret_cast<char *>(&count), sizeof(count));

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t pathLen = 0;
        file.read(reinterpret_cast<char *>(&pathLen), sizeof(pathLen));
        std::string filePath(static_cast<size_t>(pathLen), '\0');
        file.read(filePath.data(), pathLen);

        uint32_t ddsLen = 0;
        file.read(reinterpret_cast<char *>(&ddsLen), sizeof(ddsLen));
        std::vector<uint8_t> ddsData(static_cast<size_t>(ddsLen));
        file.read(reinterpret_cast<char *>(ddsData.data()), ddsLen);

        constexpr uint32_t DDS_HEADER_SIZE = 128;
        if (ddsLen <= DDS_HEADER_SIZE)
            continue;
        const uint8_t *pixels = ddsData.data() + DDS_HEADER_SIZE;
        constexpr uint32_t THUMB_SIZE = 256;

        uint32_t slice = m_thumbnailArray->AllocSlice();
        if (slice == UINT32_MAX)
            continue;

        m_thumbnailArray->UploadToSlice(slice, THUMB_SIZE, THUMB_SIZE, pixels, deviceCtx);

        D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle = {};
        D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle = {};
        DebugUI::DebugUIManager::Get().AllocateSrvDescriptor(&cpuHandle, &gpuHandle);
        if (cpuHandle.ptr != 0) {
            m_thumbnailArray->CreateSliceSRV(slice, cpuHandle);
            // 建立文件路径 → 缩略图映射，供 DrawContentIcons 显示
            RegisterThumbnail(filePath, gpuHandle, slice);
        }
    }

    file.close();
}

void EditorAssetManager::DrawBreadcrumb() {
    std::string relPath = m_currentPath.string();
    if (relPath.find(m_contentRoot) == 0)
        relPath = relPath.substr(m_contentRoot.size());
    std::vector<std::string> segs;
    std::string s;
    for (char c : relPath) {
        if (c == '/' || c == '\\') {
            if (!s.empty()) {
                segs.push_back(s);
                s.clear();
            }
        } else
            s += c;
    }
    if (!s.empty())
        segs.push_back(s);
    ImGui::BeginChild("##Breadcrumb", ImVec2(0, 24), false);
    if (ImGui::SmallButton("Content")) {
        m_currentPath = m_contentRoot;
        ScanDirectory(m_currentPath);
    }
    for (size_t i = 0; i < segs.size(); i++) {
        ImGui::SameLine();
        ImGui::TextDisabled(">");
        ImGui::SameLine();
        auto cp = m_contentRoot;
        for (size_t j = 0; j <= i; j++)
            cp = cp.append(segs[j]);
        if (i == segs.size() - 1) {
            ImGui::Text("%s", segs[i].c_str());
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.4f, 0.6f, 1.0f, 1.0f));
            if (ImGui::SmallButton(segs[i].c_str())) {
                m_currentPath = cp;
                ScanDirectory(m_currentPath);
            }
            ImGui::PopStyleColor();
        }
    }
    ImGui::EndChild();
    ImGui::Separator();
}

void EditorAssetManager::DrawDirectoryTree(const std::filesystem::path &dirPath) {
    if (!std::filesystem::exists(dirPath))
        return;
    for (const auto &entry : std::filesystem::directory_iterator(dirPath)) {
        if (!entry.is_directory())
            continue;
        std::string name = entry.path().filename().string();
        bool hasSub = false;
        for (const auto &sub : std::filesystem::directory_iterator(entry.path())) {
            hasSub = true;
            break;
        }
        ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_None;
        if (!hasSub)
            flags |= ImGuiTreeNodeFlags_Leaf;
        if (entry.path() == m_currentPath)
            flags |= ImGuiTreeNodeFlags_Selected;
        bool open = ImGui::TreeNodeEx(name.c_str(), flags);
        if (ImGui::IsItemClicked() && entry.path() != m_currentPath) {
            m_currentPath = entry.path();
            ScanDirectory(m_currentPath);
        }
        if (open) {
            DrawDirectoryTree(entry.path());
            ImGui::TreePop();
        }
    }
}

void EditorAssetManager::DrawContentIcons() {
    float availWidth = ImGui::GetContentRegionAvail().x;
    float totalItemWidth = m_iconSize + m_iconSpacing * 2;
    int cols = std::max(1, (int)(availWidth / totalItemWidth));
    float labelHeight = 48.0f;           // 增大标签区域避免字符串重叠
    float cellWidth = availWidth / cols; // 均匀分摊，实现横向铺满
    float cellHeight = m_iconSize + 4 + labelHeight + m_iconSpacing;

    ImVec2 windowPos = ImGui::GetCursorScreenPos();

    for (size_t i = 0; i < m_entries.size(); i++) {
        const auto &entry = m_entries[i];
        int col = (int)(i % cols);
        int row = (int)(i / cols);

        // 在当前单元格内居中绘制图标
        float cellCenterX = windowPos.x + col * cellWidth;
        float iconOffsetX = (cellWidth - m_iconSize) * 0.5f;
        ImVec2 pos = ImVec2(cellCenterX + iconOffsetX, windowPos.y + row * cellHeight);

        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImVec2 iconMin = pos;
        ImVec2 iconMax = ImVec2(pos.x + m_iconSize, pos.y + m_iconSize);

        // 检查是否当前预览中的资产
        bool isPreviewing = !entry.isDirectory && !m_previewHighlightPath.empty() &&
                            entry.path == std::filesystem::path(m_previewHighlightPath);

        // 如果该资产正在预览，绘制高亮背景
        if (isPreviewing) {
            ImVec2 bgMin = ImVec2(cellCenterX, pos.y);
            ImVec2 bgMax = ImVec2(cellCenterX + cellWidth, pos.y + m_iconSize + 4 + labelHeight);
            dl->AddRectFilled(bgMin, bgMax, IM_COL32(60, 90, 140, 60), 4.0f);
            dl->AddRect(bgMin, bgMax, IM_COL32(80, 140, 220, 200), 4.0f, 0, 2.0f);
        }

        // 尝试缩略图（仅非目录文件）
        bool drewThumbnail = false;
        if (!entry.isDirectory && m_thumbnailArray && entry.extension != ".json" && entry.extension != ".material") {
            auto it = m_thumbnailMap.find(entry.path.string());
            if (it != m_thumbnailMap.end() && it->second.gpuHandle.ptr != 0) {
                ImGui::SetCursorScreenPos(pos);
                ImGui::Image((ImTextureID)it->second.gpuHandle.ptr, ImVec2(m_iconSize, m_iconSize));
                drewThumbnail = true;
            }
        }

        if (!drewThumbnail) {
            // 尝试 Windows 系统图标，回退到彩色方块+图标字体
            ImTextureID texId = GetIconTexture(entry.extension, entry.isDirectory);
            if (texId) {
                ImGui::SetCursorScreenPos(pos);
                ImGui::Image(texId, ImVec2(m_iconSize, m_iconSize));
            } else {
                FileIconInfo info = GetFileIconInfo(entry.extension, entry.isDirectory);
                dl->AddRectFilled(iconMin, iconMax, info.color, 6.0f);
                dl->AddRect(iconMin, iconMax, IM_COL32(140, 140, 160, 255), 6.0f);
                // 使用与色块一致的字号渲染图标/标签，居中显示
                const char *displayText = info.iconChar ? info.iconChar : info.label;
                float iconFontSize = m_iconSize * 0.5f;
                ImFont *font = ImGui::GetFont();
                ImVec2 txtSize = font->CalcTextSizeA(iconFontSize, FLT_MAX, 0.0f, displayText);
                ImVec2 txtPos =
                    ImVec2(pos.x + (m_iconSize - txtSize.x) * 0.5f, pos.y + (m_iconSize - txtSize.y) * 0.5f);
                dl->AddText(font, iconFontSize, txtPos, IM_COL32(220, 220, 240, 200), displayText);

                // 占位按钮（保持 ImGui 交互一致性）
                ImGui::SetCursorScreenPos(pos);
                ImGui::InvisibleButton(entry.name.c_str(), ImVec2(m_iconSize, m_iconSize));
            }
        }

        // 文件名标签
        ImGui::SetCursorScreenPos(ImVec2(cellCenterX, pos.y + m_iconSize + 4));
        ImGui::PushTextWrapPos(cellCenterX + cellWidth);
        ImGui::Text("%s", entry.name.c_str());
        ImGui::PopTextWrapPos();

        // 悬停提示
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::Text("%s", entry.name.c_str());
            ImGui::TextDisabled("%s", entry.path.string().c_str());
            ImGui::EndTooltip();
        }

        // 双击进入目录 或 打开资产文件
        if (ImGui::IsMouseDoubleClicked(0) &&
            ImGui::IsMouseHoveringRect(ImVec2(cellCenterX, pos.y),
                                       ImVec2(cellCenterX + cellWidth, pos.y + m_iconSize + labelHeight))) {
            if (entry.isDirectory) {
                m_currentPath = entry.path;
                ScanDirectory(m_currentPath);
            } else if (m_onFileDoubleClick) {
                m_onFileDoubleClick(entry.path.string());
            }
        }
    }
    if (m_entries.empty())
        ImGui::TextDisabled("(empty)");
}

void EditorAssetManager::Draw(float /*deltaTime*/) {
    if (!m_visible)
        return;
    ImGui::Begin((std::string(EditorStrings::Get("asset_manager", "Asset Manager")) +
                  EditorUI::DockWindowIdToStr(EditorUI::DockWindowId::AssetManager))
                     .c_str(),
                 &m_visible);
    if (m_contentRoot.empty()) {
        ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.8f, 1.0f), "Content root not set");
        ImGui::End();
        return;
    }
    DrawBreadcrumb();
    float leftWidth = 200.0f;
    ImGui::BeginChild("##TreePanel", ImVec2(leftWidth, 0), true);
    ImGui::TextDisabled("Folders");
    ImGui::Separator();
    DrawDirectoryTree(m_contentRoot);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##ContentPanel", ImVec2(0, 0), false);
    ImGui::TextDisabled("%d items", (int)m_entries.size());
    ImGui::Separator();
    DrawContentIcons();
    ImGui::EndChild();
    ImGui::End();
}

// ========================================================================
// 设置预览渲染上下文（由 Editor 注入），注册渲染回调
// ========================================================================

void EditorAssetManager::SetRuntimeContext(ThumbnailArray *thumbnailArray, FrameScratchAllocator *scratchAlloc,
                                           DX12Engine::Boot::GameContext *gameContext) {
    m_thumbnailArrayForRender = thumbnailArray;
    m_scratchAlloc = scratchAlloc;
    m_gameCtx = gameContext;

    if (!m_gameCtx)
        return;

    // 注册资产双击回调（由 AssetBrowser 自管理，不从 Editor 注入）
    SetOnFileDoubleClick([this](const std::string &filePath) { OnFileDoubleClick(filePath); });
}

void EditorAssetManager::OnFileDoubleClick(const std::string &filePath) {

    if (m_onOpenDocument) {
        m_onOpenDocument(filePath);
        return;
    }
    if (m_gameCtx && m_gameCtx->Logging)
        m_gameCtx->Logging->Warn("[AssetBrowser] 未注入文档打开回调，忽略双击: {}", filePath);
}