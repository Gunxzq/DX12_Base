#pragma once

// ============================================================================
// ConstructTaskUtils — 各 `xxxTaskOrchestrator` 共用的**无状态**工具函数（2026-12-05）
//
// 背景（用户定案）：**每种文件类型有自己的专用编排器，不允许套用别的**——
//   `SceneTaskOrchestrator`(场景) / `CharacterTaskOrchestrator`(角色)，
//   以及将来新增的同类编排器（资产预览编排器已于 2026-12-05 整体拆除，待重新规划）。
//   编排器之间不互相 include、不互相调用成员；但它们做的事**同形**：
//     依赖句柄映射 → 内联材质注册 → 材质常量缓冲上传 → 产物入库 → 发事件
//   这段"同形"逻辑此前被逐份复制（材质常量缓冲上传 187 行复制了 3 份，改一处要改三处），
//   现在提成本文件的**自由函数**。
//
// 形态要求（无状态）：
//   · namespace 级自由函数，不持有任何上下文、不建单例、不做初始化；
//   · 调用方把 `Boot::GameContext*` 与**日志前缀**显式传进来，函数用完即走；
//   · 不引入"基类 / 共享上下文对象"——编排器仍各写自己的成员与生命周期，
//     Compose（合成）、会话归属、集成语义、天空盒 / 水系 / 雾 / 天气 / HDR /
//     块划分 / worldConfig 等**文件类型专属语义一律不在这里**。
//
// 两套重载（2026-12-05 角色线拆分时加）：
//   · **按原料**（`unordered_map` 键表 + 实体表）—— 供自有描述类型的编排器使用，
//     例如角色的 `CharacterDescription`（**不允许**把它转成 `SceneDescription` 再进工具）；
//   · **按 `SceneDescription`** —— 场景线与资产预览线的现成写法，内部直接转发到"按原料"版本，
//     逻辑只有一份。
// ============================================================================

#include "Scene/SceneConstructData.h" // SceneConstructData / MakeConstructKey / MakeConstructPayload
#include "Resource/AssetManager/AssetManager.h"     // AssetBatchPtr（材质上传挂子任务用）
#include "Resource/Core/DescriptorHeapCollection.h" // Resource::HeapTag（多堆模式的 SRV 落点）
#include <dxgiformat.h>                             // DXGI_FORMAT
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Boot {
class GameContext;
}

namespace DX12Engine::Scene {
// 角色产物（前向声明即可：仅用于 `StoreConstructProduct` 重载的参数类型）
struct CharacterConstructData;
} // namespace DX12Engine::Scene

namespace DX12Engine::Scene::Construct {

// ========================================================================
// 依赖句柄映射
// ========================================================================

/// 纹理依赖表：`dependencies.textures` 的键 → SRV 索引 / DXGI 格式
///   格式表只用于色彩空间诊断（颜色槽必须是 _SRGB 格式），不参与采样。
struct TextureSrvTable {
    std::unordered_map<std::string, uint32_t> srvIndex;
    std::unordered_map<std::string, DXGI_FORMAT> format;

    /// 纹理键 → SRV 索引（空键或未命中返回 UINT32_MAX，调用方据此走"无贴图"分支）
    uint32_t Lookup(const std::string &texKey) const {
        if (texKey.empty())
            return UINT32_MAX;
        auto it = srvIndex.find(texKey);
        return it != srvIndex.end() ? it->second : UINT32_MAX;
    }
};

/// 颜色纹理（baseColor / emissive）应当是 sRGB 格式：DDS 头带格式，硬件采样自动线性化。
///   拿到线性 UNORM 会采样偏亮、暗部被抬平 —— 只做诊断，不改任何资源状态。
bool IsSrgbTexFormat(DXGI_FORMAT format);

/// 实体内联的程序化几何 URI（`procedural://…`，不存于 `dependencies.meshes` 但同样要加载）
bool IsProceduralUri(const std::string &geometry);

/// Step 1（按原料）：纹理键表 → SRV 索引表（+ 格式表）。
///   依赖批已由 AssetManager 加载完成，这里只从缓存里取句柄，不发任何加载任务。
TextureSrvTable BuildTextureSrvTable(const std::unordered_map<std::string, std::string> &textures,
                                     Boot::GameContext *context, const char *logPrefix);

/// Step 1（按 `SceneDescription`）：场景 / 资产预览线用；内部转发到"按原料"版本。
TextureSrvTable BuildTextureSrvTable(const Resource::SceneDescription &desc, Boot::GameContext *context,
                                     const char *logPrefix);

/// Step 2（按原料）：网格键表 → `GeometryHandle`；`entities` 只用于程序化 URI 与"空几何"自检。
///   @param collectProceduralUris 是否把实体内联的 `procedural://` 几何体也映射进来
///          （场景 / 资产预览需要，角色的几何体只来自 `.character` 的网格依赖）
std::unordered_map<std::string, Resource::GeometryHandle>
BuildGeometryMap(const std::unordered_map<std::string, std::string> &meshes,
                 const std::vector<Resource::EntityDesc> &entities, Boot::GameContext *context,
                 const char *logPrefix, bool collectProceduralUris);

/// Step 2（按 `SceneDescription`）：场景 / 资产预览线用；内部转发到"按原料"版本。
std::unordered_map<std::string, Resource::GeometryHandle>
BuildGeometryMap(const Resource::SceneDescription &desc, Boot::GameContext *context, const char *logPrefix,
                 bool collectProceduralUris);

// ========================================================================
// 内联材质注册
// ========================================================================

/// Step 3（按原料）：材质键表（内联定义）→ `MaterialManager::RegisterMaterial`。
///   纹理槽按 `texTable` 把"纹理键"翻成 SRV 索引；颜色槽格式非 sRGB 时打一次告警。
std::unordered_map<std::string, Resource::MaterialHandle>
RegisterInlineMaterials(const std::unordered_map<std::string, Resource::MaterialDesc> &materials,
                        Boot::GameContext *context, const TextureSrvTable &texTable, const char *logPrefix);

/// Step 3（按 `SceneDescription`）：场景 / 资产预览线用；内部转发到"按原料"版本。
std::unordered_map<std::string, Resource::MaterialHandle>
RegisterInlineMaterials(const Resource::SceneDescription &desc, Boot::GameContext *context,
                        const TextureSrvTable &texTable, const char *logPrefix);

// ========================================================================
// 材质常量缓冲上传
// ========================================================================

/// 材质常量缓冲上传 + Buffer SRV 绑定（COPY 队列上传 → DIRECT barrier → Buffer SRV → SetMaterialBufferSRV）。
///   GPU 工作交给 `BackgroundExecutor` 的 LoadTask；`onDone` 在**主线程**、buffer 与 SRV 就绪后回调
///   （安全的事件回调点，之后才发 GeneratorTaskCompleteEvent）。
///   @param batch   可为空：空资产 / 同步完成路径没有批可挂 → 跳过子任务计数并告警
///   @param logPrefix 日志前缀（编排器名，不含方括号）
///   @param buildTag  本次构建名（场景名 / 角色名 / 预览名），仅用于日志定位
void UploadMaterialBuffer(Boot::GameContext *context, Resource::HeapTag heapTag, const Resource::AssetBatchPtr &batch,
                          const char *logPrefix, const std::string &buildTag,
                          const std::function<void(bool)> &onDone);

// ========================================================================
// 产物入库 + 完成通知
// ========================================================================

/// 分配构建票号（进程级 RuntimeIdGenerator，各编排器共享同一发号空间，绝不撞号）、
///   写 `data->taskId`、按 `MakeConstructKey(genType, taskId)` 存入 SharedDataStore。
///   调用前请自行填好 `data->genType` 与业务字段。
///   @return 本次构建票号（0 表示入参为空）
///   —— 场景产物重载
uint32_t StoreConstructProduct(const std::shared_ptr<SceneConstructData> &data, const char *logPrefix);

/// —— 角色产物重载（与场景同形：同一发号空间、同一 key 规则，只是产物类型不同）
uint32_t StoreConstructProduct(const std::shared_ptr<CharacterConstructData> &data, const char *logPrefix);

/// 投递 `GeneratorTaskCompleteEvent`：payload 高位 = 生成器类型，低位 = 票号。
///   消费端按同一对值从 SharedDataStore 取产物。
void DispatchConstructComplete(uint32_t genType, uint32_t taskId);

} // namespace DX12Engine::Scene::Construct
