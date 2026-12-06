#include "EditorDocumentManager.h"

// ============================================================================
// EditorDocumentManager 的实现 —— 门面 + **本轮暂留**的类型化 handler（2026-12-05 拆分后）
//
// 已迁出：
//   · 会话表 / 生命周期 / 每会话 World / 归属登记 / 场景标签对齐 / 预览实体卸载
//       → `SessionRegistry.h/.cpp`
//   · 打开排队 / 帧同步点消费 / 扩展名 → handler 两段式分派
//       → `DocumentOpenService.h/.cpp`
//
// 暂留（下一步按 Q1 方向"构建知识下沉给编辑器"迁到各编辑器注册的 handler）：
//   Parse/BuildTextSession、SelectClip（`.character` 与资产预览均已迁出/拆除）。
// ============================================================================

#include "Boot/GameContext.h"
#include "Core/ProjectConfig.h" // 项目配置结构体（路径解析已迁 Core/Vfs.h）
#include "ECS/Core/Components/Animation.h" // SkinnedComponent（剪辑切换写回预览实体）
#include "ECS/Core/Registry.h"
#include "Resource/Manager/AnimationManager.h"
#include "Resource/Manager/SkeletonManager.h"
#include "Asset/IO/Loader/AnimLoader.h" // LoadAnimationFile：路径 → 剪辑值
#include "Renderer/World/WorldController.h" // ctx->SceneMgr->GetRegistry()（剪辑写回预览实体）

#include <fstream> // 文本文档只读装载
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace EditorDocs {

using namespace DX12Engine;

void EditorDocumentManager::Initialize(Boot::GameContext *context) {
    m_registry.Initialize(context);
    m_openService.Initialize(&m_registry);

    // 内置 Handler 注册（VS Code 式：新格式只需加一条；C3 两段式：**解析** → **提交构建**）
    //   注：`.character` 已下沉到 `CharacterEditor::RegisterDocumentHandlers`（2026-12-05 用户定案
    //   "谁请求谁处理"），本类不再认识角色资产。

    // 非渲染文档（P4）：脚本 / 文本 / 配置 —— 只读查看，不产实体、不进场景编排器
    static const char *kTextExts[] = {".txt", ".hlsl", ".md", ".cs", ".ini", ".log"};
    for (const char *ext : kTextExts)
        RegisterHandler(
            ext, SessionKind::Text, [this](EditorSession &doc) { return ParseTextSession(doc); },
            [this](EditorSession &doc) { return BuildTextSession(doc); });

    // 资产预览（C4）：链路**已整体拆除**（2026-12-05）—— 编排器 / handler / sink / 装配入口一并删除，
    //   待预览的"原子资产描述 + 专用装配器"重新规划后再接入。此处不再注册任何预览扩展名。
}

void EditorDocumentManager::RegisterHandler(const std::string &ext, SessionKind kind,
                                            std::function<bool(EditorSession &)> parse,
                                            std::function<bool(EditorSession &)> build) {
    m_openService.RegisterHandler(ext, kind, std::move(parse), std::move(build));
}

uint64_t EditorDocumentManager::CreateSceneSession(const std::string &scenePath, uint64_t sceneId) {
    return m_registry.CreateSceneSession(ResolvePath(scenePath), sceneId);
}

std::string EditorDocumentManager::ResolvePath(const std::string &path) const {
    return ResolveDocumentPath(path);
}

// ========================================================================
// 文本 / 配置类（P4，2026-12-03）：只读装载
//   不产实体、不进场景编排器 —— 由 Outliner（结构）与属性卡（只读内容）承载。
// ========================================================================

/// 阶段 1 —— 可读性检查（C3：不读内容，避免"解析阶段就吃满内存"）
bool EditorDocumentManager::ParseTextSession(EditorSession &doc) {
    std::ifstream probe(doc.path, std::ios::binary);
    if (!probe.is_open()) {
        auto *ctx = Context();
        if (ctx && ctx->Logging)
            ctx->Logging->Warn("[Document] 文本打开失败: {}", doc.path);
        return false;
    }
    doc.kind = SessionKind::Text;
    return true;
}

/// 阶段 2 —— 读入文本内容（上限 512KB，超限置截断标记）
bool EditorDocumentManager::BuildTextSession(EditorSession &doc) {
    constexpr std::streamsize kMaxBytes = 512 * 1024; // 上限 512KB，避免整份大文件进内存
    std::ifstream file(doc.path, std::ios::binary);
    if (!file.is_open())
        return false;

    file.seekg(0, std::ios::end);
    const std::streamsize size = file.tellg();
    file.seekg(0, std::ios::beg);
    doc.text.textTruncated = (size > kMaxBytes);
    const std::streamsize toRead = (size > kMaxBytes) ? kMaxBytes : size;
    doc.text.textContent.assign(static_cast<size_t>(toRead > 0 ? toRead : 0), '\0');
    if (toRead > 0)
        file.read(doc.text.textContent.data(), toRead);
    file.close();

    auto *ctx = Context();
    if (ctx && ctx->Logging) {
        size_t lines = 1;
        for (char c : doc.text.textContent)
            if (c == '\n')
                ++lines;
        ctx->Logging->Info("[Document][Text] opened: {} (bytes={} lines={} truncated={})", doc.path,
                           static_cast<long long>(toRead), lines, doc.text.textTruncated ? 1 : 0);
    }
    return true;
}

// ========================================================================
// [2026-12-05 已拆除] 资产预览路径：`ParseAssetPreviewSession` / `BuildAssetPreviewSession`
//   连同 `AssetPreviewTaskOrchestrator`、预览 sink、`CharacterEditor::OnPreviewConstructReady`
//   一并删除。预览涉及原子资产（网格 / 材质 / 纹理）的描述与装配口径尚未定案，
//   重新规划后再按"每种文件类型自己的编排器 + 自己的装配器"接入。
// ========================================================================

// ========================================================================
// [2026-12-05 已迁出] 旧角色路径：`ParseCharacterSession` / `BuildCharacterSession`
//   现归 `CharacterEditor`（`RegisterDocumentHandlers` + `m_pendingBuilds` per-request 编排器 +
//   `EditorCharacterConstructSystem` + 编辑器内的 `Construct` 装配实现）。
//   本类不再认识 `.character`，也不再持有角色编排器。
// ========================================================================

// ========================================================================
// 角色专属操作：切换剪辑（下一步随 handler 一起下沉到 CharacterEditor）
// ========================================================================

bool EditorDocumentManager::SelectClip(uint64_t docId, size_t clipIndex) {
    auto *ctx = Context();
    EditorSession *docPtr = m_registry.FindMutable(docId);
    if (!docPtr || !ctx || !ctx->AnimationMgr || !ctx->SkeletonMgr)
        return false;
    EditorSession &doc = *docPtr;
    if (clipIndex >= doc.asset.clipPaths.size() || !doc.asset.skeleton.IsValid())
        return false;
    const auto *skel = ctx->SkeletonMgr->GetSkeleton(doc.asset.skeleton);
    if (!skel)
        return false;

    // 资产层解析成值 → Manager 只注册（2026-12-06 起 LoadFromJSON 退役）
    DX12Engine::Resource::AnimationClip clipData;
    std::string clipError;
    if (!DX12Engine::Resource::LoadAnimationFile(doc.asset.clipPaths[clipIndex], skel->BoneNames, clipData, clipError))
        return false;
    const auto clip = ctx->AnimationMgr->RegisterClip(clipData);
    if (!clip.IsValid())
        return false;
    doc.asset.defaultClip = clip;
    doc.asset.clipPath = doc.asset.clipPaths[clipIndex];
    doc.asset.defaultClipName =
        (clipIndex < doc.asset.clipNames.size()) ? doc.asset.clipNames[clipIndex] : doc.asset.defaultClipName;

    // 写回预览实体（立即生效，无需重建）
    bool clipWritten = false;
    if (ctx->SceneMgr) {
        if (auto *registry = ctx->SceneMgr->GetRegistry()) {
            auto writeTo = [&](uint64_t handle) {
                if (clipWritten || handle == 0)
                    return;
                auto *skinned = registry->TryGetComponent<ECS::SkinnedComponent>(static_cast<ECS::Entity>(handle));
                if (!skinned)
                    return;
                skinned->clip = clip;
                skinned->currentClip = doc.asset.defaultClipName; // 回显字段（此前未同步）
                skinned->timePos = 0.0f;
                skinned->playing = true;
                clipWritten = true;
            };
            writeTo(doc.asset.previewEntity);
            for (uint64_t handle : doc.asset.previewEntities)
                writeTo(handle);
        }
    }
    if (ctx->Logging) {
        if (clipWritten) {
            ctx->Logging->Info("[Document] clip switched: doc={} clip={}", doc.displayName, doc.asset.defaultClipName);
        } else {
            // 静默失败是最难查的一种：面板值变了、画面不动。这里必须留痕。
            ctx->Logging->Warn("[Document] clip 已切换但未找到含 SkinnedComponent 的预览实体"
                               "（doc={} clip={} previewEntity={} entities={}）→ 视口不会有变化",
                               doc.displayName, doc.asset.defaultClipName, doc.asset.previewEntity,
                               doc.asset.previewEntities.size());
        }
    }
    return true;
}

} // namespace EditorDocs
