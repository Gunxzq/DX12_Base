// EditorSession.h — 编辑器会话（Tab 的载体）
#pragma once

#include "Asset/IO/Loader/CharacterLoader.h" // CharacterParseResult（C3：parse → build 之间传递）
#include "Document/SceneSessionData.h"             // 场景会话内容（分层：产物数据 + 资产上下文 + 视图状态）
#include "Resource/Struct/ClipHandle.h"
#include "Resource/Struct/GeometryHandle.h"
#include "Resource/Struct/SkeletonHandle.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace DX12Engine::ECS {
class World;
}
namespace DX12Engine::Scene {
class SceneManager;
}

namespace EditorDocs {

// ============================================================================
// EditorSession — 编辑器会话（Tab 的载体，2026-12-04 定案）
//
// 动机：Tab 的载体本应是"一个被打开的文件（会话）"，而不是"文档/场景"两种东西。
//   目前有两套平行状态源（场景 Tab：`SceneEditor::m_openTabs` + `m_snapshots`；
//   资产文档：`EditorDocumentManager::m_sessions`），本类型是"资产文档 / 文本文档"这一侧的
//   统一载体，也是后续把场景 Tab 折进来时的目标容器。
//
// 本轮范围约束（用户 2026-12-04 定案，见
//   Docs/architecture/editor/EditorDocumentModel.md §七 与
//   Docs/architecture/core/GeneratorDispatchAndDataPool.md §八）：
//   1. `id` **不绑定**生成器构建票号：两者同源（`Core::RuntimeIdGenerator`）但不同义；
//   2. **不持有场景状态**：`SceneSnapshot` 是为场景切换设计的 per-Tab 状态载体，当前不做场景切换
//      → 不提取、不合并、不在此引用。等场景切换重新立项时再扩这一层；
//   3. **不统一实体归属**：`previewEntity` / `previewEntities` 原地保留，
//      与 `SceneSnapshot::entities` 仍是两套，不要顺手合并；
//   4. 不扩大事件枚举：会话的激活/关闭仍走直接调用，不改成事件驱动。
//
// A1 阶段说明：本头**只定义、不接线**（无任何 .cpp 引用它），因此不改变任何现有行为。
//   下一阶段（A2）才把 `EditorDocumentManager::Document` 迁移为本类型。
// ============================================================================

/// 会话类型（替代原 `DocumentKind`）
/// 注：`Scene` 目前**未被 session 使用**——场景仍由既有 SceneTab 流程承载；
///     保留该枚举值是为了场景 Tab 折进来时不必再改类型。
enum class SessionKind : uint8_t {
    Unknown = 0,
    Scene,            ///< 场景（当前由 `SceneEditor` 的 SceneTab 流程承载）
    CharacterPreview, ///< `.character` 复合资产预览（含骨骼/剪辑/材质槽）
    AssetPreview,     ///< 网格 / 材质 / 纹理预览（预览链路 2026-12-05 整体拆除，待重新规划；枚举值保留）
    Text,             ///< 文本 / 脚本 / 配置：只读查看，不产实体
    Media,            ///< 音频 / 视频（未实现，占位）
};

/// 资产预览类会话的内容（原 `Document` 的角色字段，字段与语义一字不改）
struct AssetDocState {
    /// 解析阶段的中间表示（C3 两段式：parse 产出、build 复用）。
    ///   **不重复解析**是硬要求 —— 之前 DocumentManager 与 loader 各解析一次就是这里的教训。
    std::shared_ptr<DX12Engine::Resource::CharacterDescription> parsed;

    DX12Engine::Resource::GeometryHandle mesh = DX12Engine::Resource::GeometryHandle::Invalid();
    DX12Engine::Resource::SkeletonHandle skeleton = DX12Engine::Resource::SkeletonHandle::Invalid();
    DX12Engine::Resource::ClipHandle defaultClip = DX12Engine::Resource::ClipHandle::Invalid();

    std::vector<DX12Engine::Resource::MaterialHandle> materialHandles; ///< 与 materialPaths 同序
    std::vector<std::string> materialPaths;
    std::vector<std::string> clipNames; ///< 剪辑名（`.character` 的 clips{} 键顺序）
    std::vector<std::string> clipPaths; ///< 与 clipNames 同序
    std::string skeletonPath;
    std::string clipPath;
    std::string defaultClipName;

    /// 预览实体（ECS handle 的数值形式；-1 = 未生成）
    /// 约束 3：与 `previewEntities` 一并原地保留，不与 `SceneSnapshot::entities` 合并。
    uint64_t previewEntity = static_cast<uint64_t>(-1);
    /// 该会话构建出的**全部**实体（关会话时按此批量卸载）
    std::vector<uint64_t> previewEntities;
};

/// 文本类会话的内容（非 ECS 载体：这是会话层唯一不可被 ECS 替代的部分）
struct TextDocState {
    std::string textContent;
    bool textTruncated = false; ///< 超过装载上限时截断（避免整份大文件进内存）
};

struct EditorSession {
    // ── 身份 ──
    /// 会话 id：来自 `DX12Engine::Core::RuntimeIdGenerator::Next()`
    /// **不要求**等于任何生成器构建票号（见头注释约束 1）。
    uint64_t id = 0;
    /// 场景 Tab id（**独立取号**，与 `id` 不等价）：仅用于 Tab 记账 / 场景会话标识。
    ///   注：实体级场景标签已退役（2026-12-05）—— 每会话一个 World，本字段不再参与任何渲染/大纲过滤。
    uint64_t sceneId = 0;

    SessionKind kind = SessionKind::Unknown;
    std::string path;        ///< 绝对路径
    std::string displayName; ///< Tab 标题（通常是文件名）

    bool dirty = false;   ///< 合并原 `SceneTab::dirty` / `Document::dirty` 的语义（本侧只用这一份）
    bool loading = false; ///< 异步构建中（供 Tab 显示加载指示）

    /// 打开流程状态（2026-12-05，S2）：在途去重与 Tab 态显示的唯一依据。
    ///   Queued  → 已入队，等帧同步点消费
    ///   Opening → 已提交构建，等异步产物/完成事件
    ///   Ready   → 构建完成（实体已装配 / 文本已读入）
    ///   Failed  → 解析或构建失败（会话可保留；再次打开同一文件视为重试）
    enum class OpenState : uint8_t { Queued = 0, Opening, Ready, Failed };
    OpenState openState = OpenState::Queued;

    /// 是否有"正在打开"的在途请求（重复打开据此被忽略/复用，而不是再建一个会话）
    bool IsOpening() const { return openState == OpenState::Opening || openState == OpenState::Queued; }

    /// 构建世代号（2026-12-05）：每次提交构建 +1。同一会话重开/重建时，旧世代到达的产物一律丢弃
    ///   （配合 `CharacterEditor::m_pendingBuilds` 的 per-request task 登记表 —— FStreamableHandle 模式）。
    uint32_t buildEpoch = 0;

    // ── 内容（按 kind 择一填充，其余保持空）──
    AssetDocState asset; ///< kind == CharacterPreview / AssetPreview
    TextDocState text;   ///< kind == Text / Media

    /// 场景类会话的内容：分层 `SceneSessionData`（产物数据 + 资产上下文 + 视图状态）。
    ///   场景本身也是会话（用户定案），所以内容载体先就位；P2 起由会话宿主创建/销毁场景会话。
    ///   2026-12-06：旧 `.snapshot.json` 磁盘缓存已退役（序列化只走资产层）。
    SceneSessionData scene;

    // ── 会话自己的 ECS 世界 + 环境数据（2026-12-06 会话结构定案）──
    //   会话**只持有数据**：自己的 `World` + 自己的环境快照（`WorldEnvironmentData`）。
    //   控制器不再属于会话（CORE 单例 `WorldController::GetInstance()`），切 Tab = 把本会话的
    //   World + environment 压给单例（`WorldController::SetWorld(world, environment)`）。
    //   shared_ptr 而非 unique_ptr：`EditorSession` 要保持可拷贝。
    std::shared_ptr<DX12Engine::ECS::World> world;
    DX12Engine::World::WorldEnvironmentData environment;

    bool IsValid() const { return kind != SessionKind::Unknown; }
};

} // namespace EditorDocs
