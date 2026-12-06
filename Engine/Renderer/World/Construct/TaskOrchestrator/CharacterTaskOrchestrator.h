#pragma once

#include "Asset/Definitions/CharacterDescription.h"
#include "Resource/AssetManager/AssetManager.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include "World/Construct/ConstructData.h"
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Boot {
class GameContext;
}

namespace DX12Engine::Construct {

// ========================================================================
// CharacterTaskOrchestrator — 角色编排器（genType = 1）
//
// 职责（只做编排，不做解析、不写 ECS）：
//   ① 吃 **已展开内联** 的 `CharacterDescription`（材质 / 骨架 / 剪辑都已是值）
//   ② CPU 侧立即注册：骨架 → SkeletonManager，选中剪辑 → AnimationManager
//   ③ 依赖批：网格 + 材质纹理（这两类必须异步上传成 GPU 资源）→ AssetManager::LoadBatch
//   ④ 批完成（主线程）：纹理 SRV 表 → 材质注册 → 几何句柄 → 组装 CharacterConstructData
//   ⑤ 材质常量缓冲上传完成 → StoreConstructProduct + DispatchConstructComplete
//
// 不做的事：不解析文件、不创建 ECS 实体、不写全局渲染状态（环境归 World）。
// 编排器之间互不调用（每种文件类型一个专用编排器）。
// ========================================================================
class CharacterTaskOrchestrator {
public:
    CharacterTaskOrchestrator() = default;
    ~CharacterTaskOrchestrator() = default;

    CharacterTaskOrchestrator(const CharacterTaskOrchestrator &) = delete;
    CharacterTaskOrchestrator &operator=(const CharacterTaskOrchestrator &) = delete;

    using Callback = std::function<void(bool success)>;

    /// 编排入口。只吃「描述（已展开内联）+ 归属会话」：
    ///   首选剪辑 = `description.defaultClip`（loader 已保证命中，否则回退首项）；
    ///   位置 / 当前剪辑切换都是**运行时/装配期**的事，不作为编排参数。
    /// 返回 false 表示参数不合法（已回调 false）；true 表示已提交，结果走回调。
    bool Load(const Resource::CharacterDescription &desc, Boot::GameContext *context, Resource::HeapTag heapTag,
              uint64_t ownerSessionId, Callback onComplete = nullptr);

    bool IsLoading() const { return m_loading; }

    /// 产物 → 资产描述（**双向管线的反向端**，与 `Load` 对称；无状态，可任意调用）
    ///   `sourceMeta` 保留资产键（meshes / skeletons / materials / clips 及其展开值）；
    ///   产物覆盖结构字段：名称 / 阴影标志 / 父子 / 挂点 / group / variant / 初始剪辑名。
    ///   注意：产物里的 `mesh` / `materialSlots` / `skeleton` / `initialClip` 都是句柄，
    ///     无法反推资产键 → 这些字段沿用 `sourceMeta`（`parts` 数量不一致时整体沿用结构）。
    static Resource::CharacterDescription ToDescription(const CharacterConstructData &data,
                                                        const Resource::CharacterDescription &sourceMeta);

private:
    /// 依赖批完成（主线程）：SRV 表 → 材质注册 → 几何句柄 → 产物组装 → 材质 buffer 上传
    void OnDependenciesLoaded();

    /// 材质 GPU 就绪 → 产物入库 + 发事件（安全的事件回调点）
    void OnReady();

    /// 统一失败路径（复位状态 + 回调 false）
    void Fail(const char *reason);

    // ── 编排上下文 ──
    Boot::GameContext *m_context = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;
    Resource::AssetBatchPtr m_batch; // 材质 buffer 上传要挂子任务
    Callback m_onComplete;
    bool m_loading = false;

    // ── 构建原料（描述副本：值语义，含已内联的骨架与剪辑）──
    Resource::CharacterDescription m_desc;

    // 键表：工具函数（SRV 表 / 几何映射 / 材质注册）按"键"工作，v4 描述给的是下标
    std::unordered_map<std::string, std::string> m_meshKeyToPath;            // "g{i}" → 网格路径
    std::unordered_map<std::string, std::string> m_texKeyToPath;             // "m{i}_{slot}" → 纹理路径
    std::unordered_map<std::string, Resource::MaterialDesc> m_materialDescs; // "m{i}" → 纹理槽已键化的材质
    std::vector<std::string> m_materialKeyOrder;                             // 材质下标 → 键

    // 立即就绪的句柄（CPU 注册，无需等依赖批）
    Resource::SkeletonHandle m_skeletonHandle = Resource::SkeletonHandle::Invalid();
    Resource::ClipHandle m_clipHandle = Resource::ClipHandle::Invalid();
    std::string m_clipName; // 实际选用的剪辑名

    uint32_t m_taskId = 0;
    uint32_t m_genType = GENERATOR_TYPE_CHARACTER_CONSTRUCTOR;
    uint64_t m_ownerSessionId = 0;
};

} // namespace DX12Engine::Construct
