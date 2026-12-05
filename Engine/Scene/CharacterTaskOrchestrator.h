#pragma once

// ============================================================================
// CharacterTaskOrchestrator — **角色专用**编排器（genType = GENERATOR_TYPE_CHARACTER_CONSTRUCTOR）
//
// 用户定案（硬要求）：**每种文件类型有自己的专用编排器，不允许套用别的**。
//   本类**不 include、不调用** `SceneTaskOrchestrator` 的代码
//   （资产预览编排器已于 2026-12-05 整体拆除，待重新规划后再接入）。
//
// 数据流（2026-12-05 角色线拆分后）：
//   `.character`（JSON） --ParseCharacterFile--> `Resource::CharacterParseResult`
//     → **本类 Compose**  → `CharacterDescription`（**角色自己的描述**，见 `Scene/CharacterDescription.h`）
//     → 依赖批加载（网格 / 纹理）
//     → 句柄映射 + 内联材质注册（`Scene/ConstructTaskUtils.h` 的**按原料**重载）
//     → 材质常量缓冲上传 → 产物 `CharacterConstructData` 入库 + 发事件
//
// **不允许内部转换**：整条链路不再出现 `Resource::SceneDescription`（那是场景的描述，
//   含天空盒 / 水系 / 雾 / 天气 / HDR / 块划分 / worldConfig / terrains 等场景专属段）。
//   角色与场景唯一复用的是**资产模型**（`EntityDesc` / `MaterialDesc`，`.character` 的结构与
//   通用实体一一对应）与**机制层**（`ConstructIdentity` 的 payload/key、事件、工具函数）。
//
// 刻意**省略**的场景专属逻辑（角色不需要，写进来就是把场景语义塞给角色）：
//   块划分 / 空间索引世界范围 / 天空盒 / 水系 / 地形依赖 / 雾·天气·HDR·环境光的全局写入 /
//   实体内联 procedural:// 收集 / sceneFilePath 与导出记账。
// ============================================================================

#include "Asset/IO/Loader/CharacterLoader.h"        // Resource::CharacterParseResult（.character 解析结果）
#include "Resource/AssetManager/AssetManager.h"     // AssetBatchPtr / LoadBatch
#include "Resource/Core/DescriptorHeapCollection.h" // Resource::HeapTag
#include "Scene/CharacterConstructData.h"           // 产物结构（角色自己的）
#include "Scene/CharacterDescription.h"             // 角色自己的描述（Compose 产物 / 编排输入）
#include <DirectXMath.h>
#include <cstdint>
#include <functional>
#include <string>

namespace DX12Engine::Boot {
class GameContext;
}

namespace DX12Engine::Scene {

/// 角色构建器的生成器类型 ID（payload 高位 32 bits）
constexpr uint32_t GENERATOR_TYPE_CHARACTER_CONSTRUCTOR = 1;

/// 合成参数（解析结果本身另行传入）
struct CharacterComposeOptions {
    std::string name;                             ///< 实体显示名（空则用 "CharacterPreview"）
    std::string startClip;                        ///< 起始剪辑名（空 → defaultClip → 第一个）
    DirectX::XMFLOAT3 position{0.0f, 0.0f, 0.0f}; ///< 世界位置

    /// 构建环境（只有环境光）：角色与预览共用同一份兜底口径。
    ///   空则 `Compose` 内用 `EnsureDefaultAmbient` 填采样默认值 —— 不允许"角色没有环境"。
    CharacterEnvironment environment;
};

/// 角色专用编排器（genType=1）：自行实现"合成 → 依赖批 → 材质注册 → 材质 buffer 上传 → 发事件"，
///   **不依赖其它编排器**（用户定案：每类文件有自己的专用编排器）。
class CharacterTaskOrchestrator {
public:
    CharacterTaskOrchestrator() = default;
    ~CharacterTaskOrchestrator() = default;

    CharacterTaskOrchestrator(const CharacterTaskOrchestrator &) = delete;
    CharacterTaskOrchestrator &operator=(const CharacterTaskOrchestrator &) = delete;

    using Callback = std::function<void(bool success)>;

    // --------------------------------------------------------------------
    // 合成（纯 CPU、无状态；不建 GPU 资源、不碰 ECS）
    //   产物是**角色自己的描述**，不是场景描述 —— 不允许内部转换。
    // --------------------------------------------------------------------

    /// `.character` 解析结果 → `CharacterDescription`
    ///   - 依赖：网格 / 纹理 / 骨架 / 剪辑 → `description.dependencies`
    ///   - 材质：内联定义直接搬（纹理**路径**键化进 `dependencies.textures`）；
    ///           旧写法（`.mat` 路径）走 `Async::ParseMaterialFile`
    ///   - 实体：单个 `EntityDesc`（mesh + 材质槽 + skinned 段，与场景实体同构，装配复用同一路径）
    static CharacterDescription Compose(const Resource::CharacterParseResult &parsed,
                                        const CharacterComposeOptions &opt);

    // --------------------------------------------------------------------
    // 编排
    // --------------------------------------------------------------------

    /// 提交角色构建：合成描述 → 依赖批加载 → 材质注册 + buffer 上传 → 产物入库 + 发 GeneratorTaskCompleteEvent
    ///   @param parsed         `.character` 解析结果（`ParseCharacterFile` 只解析一次，由调用方持有）
    ///   @param opt            合成参数（名字 / 位置 / 起始剪辑 / 内容根 / 环境）
    ///   @param context        引擎上下文（AssetManager / MaterialMgr / Textures / DescriptorHeaps / 后台执行器）
    ///   @param heapTag        描述符堆域（编辑器多堆模式必须传 `EditorViewport`，否则纹理 SRV 绑不上）
    ///   @param ownerSessionId 归属会话（非 0 → 实体落在该会话自己的 World；产物 `target = InjectIntoSession`）
    ///   @return false 表示参数不合法（会回调 onComplete(false)）
    bool Build(const Resource::CharacterParseResult &parsed, const CharacterComposeOptions &opt,
               Boot::GameContext *context, Resource::HeapTag heapTag, uint64_t ownerSessionId,
               Callback onComplete = nullptr);

    bool IsLoading() const { return m_loading; }

private:
    /// 依赖批完成（主线程）：句柄映射 → 材质注册 → 产物组装（角色结构）→ 材质 buffer 上传
    void OnDependenciesLoaded();

    /// 材质 GPU 就绪后发事件（安全的事件回调点）
    void OnReady();

    /// 统一失败路径：复位 loading 并回调 false
    void Fail(const char *reason);

    // 角色自己的一套成员（不与其它编排器共享实例）：
    CharacterDescription m_desc; ///< 角色描述（Compose 产物，编排输入）
    Boot::GameContext *m_context = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;
    Resource::AssetBatchPtr m_batch;
    Callback m_onComplete;
    bool m_loading = false;
    uint64_t m_ownerSessionId = 0;
    uint32_t m_taskId = 0;
};

} // namespace DX12Engine::Scene
