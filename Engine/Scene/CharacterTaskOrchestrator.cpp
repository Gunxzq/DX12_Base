#include "CharacterTaskOrchestrator.h"

// ============================================================================
// 角色专用编排器的实现（**自成一套**，不调用其它编排器）
//
// 2026-12-05 角色线拆分（用户定案）：
//   ① `.character` → `CharacterParseResult` → **`CharacterDescription`**（角色自己的描述）。
//      **不允许内部转换** —— 全链路不再出现 `Resource::SceneDescription`。
//   ② 句柄映射 / 内联材质注册改调 `ConstructTaskUtils` 的**按原料**重载
//      （吃键表 + 实体表），因此不需要把角色塞进场景描述才能复用工具。
//   ③ 产物是 `CharacterConstructData`（角色自己的结构），入库与发事件仍是共用机制
//      （同一发号空间、同一 key 规则、同一事件名，消费方按 payload 的 genType/ticket 判断）。
//
// 刻意省略的场景专属逻辑（对照 `SceneTaskOrchestrator.cpp`）：
//   · 纹理原始 GPU 资源映射（天空盒用）/ 天空盒程序化几何 + SkyboxManager / 水系 waterBlocks
//   · 全局环境写入：雾 / 天气 / HDR・曝光・泛光 / 环境光（角色是"往既有世界追加一个实体"，
//     不该改场景级全局状态 —— 此前角色走场景编排器会把这些重置成默认值）
//   · 块划分 blockConfig / 空间索引 worldConfig / 地形依赖 / 实体内联 procedural:// 收集
//   · sceneFilePath 与原始导出记账
// ============================================================================

#include "Background/MaterialLoadTask.h" // Async::ParseMaterialFile（旧写法 .mat → 内联材质）
#include "Boot/GameContext.h"
#include "Core/Vfs.h" // 路径统一解析（相对 .character 自身目录 / 虚拟根 = 项目根）
#include "Logger/Logger.h"
#include "Scene/ConstructTaskUtils.h" // 共用无状态工具（句柄映射 / 材质注册 / 材质上传 / 产物入库）
#include <cstring>                    // memcpy
#include <filesystem>                 // 容器目录（.character 自身目录）
#include <memory>                     // std::make_shared（产物构造）
#include <string>
#include <utility> // std::move
#include <vector>

namespace DX12Engine::Scene {

namespace {

/// 日志前缀（不带方括号；共用工具函数内部拼成 "[前缀] …"）
constexpr const char *kLogTag = "CharacterTaskOrchestrator";

} // namespace

// ========================================================================
// Compose — 合成（纯 CPU）：`.character` 解析结果 → **角色自己的描述**
// ========================================================================

CharacterDescription CharacterTaskOrchestrator::Compose(const Resource::CharacterParseResult &parsed,
                                                        const CharacterComposeOptions &opt) {
    auto *logger = Logger::Logger::GetInstance();
    const std::string entName = opt.name.empty() ? std::string("CharacterPreview") : opt.name;

    // 依赖路径（2026-12-05 解析下沉）：`ParseCharacterFile` 已在解析阶段把 `.character` 内部引用
    //   归一化成**虚拟绝对路径**（/Content/...），编排器不做任何目录处理；
    //   同步 loader（Skeleton / Animation / ParseMaterialFile）在各自入口统一转物理。
    CharacterDescription desc;
    desc.name = entName;

    // 1) 依赖清单归类：mesh / skeleton / materials（内联 or .mat）/ clips
    std::string meshPath;
    std::vector<std::string> matKeys;

    // 材质纹理槽搬运：`MaterialDesc::textures` 存的是**路径**，而描述里的纹理依赖表存的是**键**
    //   → 搬进 `dependencies.textures` 并把槽字段改成键。
    auto addTextureDep = [&desc](const std::string &matKey, const std::string &texPath, std::string &outKey) {
        if (texPath.empty())
            return;
        const std::string texKey = matKey + "_t" + std::to_string(desc.dependencies.textures.size());
        desc.dependencies.textures[texKey] = texPath; // 解析器已归一化为虚拟绝对
        outKey = texKey;
    };

    for (const auto &dep : parsed.dependencies) {
        switch (dep.type) {
        case Resource::AssetType::Mesh:
            meshPath = dep.path;
            break;
        case Resource::AssetType::Skeleton:
            desc.dependencies.skeletonPath = dep.path;
            break;
        case Resource::AssetType::Animation:
            desc.dependencies.clipPaths.push_back(dep.path); // 与 parsed.clipNames 同序
            break;
        case Resource::AssetType::Material: {
            const std::string key = "char_mat_" + std::to_string(matKeys.size());
            Resource::MaterialDesc md{};

            if (dep.inlineMaterial) {
                // City 口径：材质**内联在 .character 里**，无 .mat 文件 IO（解析器已填好参数）。
                const auto &inl = *dep.inlineMaterial;
                memcpy(md.params.baseColor, inl.params.baseColor, sizeof(float) * 4);
                md.params.metallic = inl.params.metallic;
                md.params.roughness = inl.params.roughness;
                md.params.ao = inl.params.ao;
                memcpy(md.params.emissive, inl.params.emissive, sizeof(float) * 4);
                md.params.alphaCutoff = inl.params.alphaCutoff;

                addTextureDep(key, inl.textures.baseColor, md.textures.baseColor);
                addTextureDep(key, inl.textures.normal, md.textures.normal);
                addTextureDep(key, inl.textures.metallicRoughness, md.textures.metallicRoughness);
                addTextureDep(key, inl.textures.ao, md.textures.ao);
                addTextureDep(key, inl.textures.emissive, md.textures.emissive);
            } else if (!dep.path.empty()) {
                // 旧写法：materials 值是路径（.mat 文件）→ 解析成内联 MaterialDesc + 纹理依赖。
                //   注：`.mat` 属原子级描述文件，解析成本极小，仍留在编排层（与场景路径的口径一致）。
                Async::ParsedMaterial pm;
                if (!Async::ParseMaterialFile(dep.path, pm)) {
                    if (logger)
                        logger->Warn("[{}] 材质解析失败: {}", kLogTag, dep.path);
                    continue;
                }
                memcpy(md.params.baseColor, &pm.data.baseColor, sizeof(float) * 4);
                md.params.metallic = pm.data.metallic;
                md.params.roughness = pm.data.roughness;
                md.params.ao = pm.data.ambient;
                memcpy(md.params.emissive, &pm.data.emissive, sizeof(float) * 4);
                md.params.alphaCutoff = pm.data.alphaCutoff;

                addTextureDep(key, pm.baseColorPath, md.textures.baseColor);
                addTextureDep(key, pm.normalPath, md.textures.normal);
                addTextureDep(key, pm.metallicRoughnessPath, md.textures.metallicRoughness);
                addTextureDep(key, pm.aoPath, md.textures.ao);
                addTextureDep(key, pm.emissivePath, md.textures.emissive);
            } else {
                if (logger)
                    logger->Warn("[{}] 材质依赖既无内联定义也无路径（slot={}），跳过", kLogTag, dep.materialSlot);
                continue;
            }

            desc.materials[key] = std::move(md);
            matKeys.push_back(key);
            break;
        }
        default:
            break;
        }
    }

    // 剪辑名（与 clipPaths 同序；解析器按 clips 的插入顺序产出）
    desc.dependencies.clipNames = parsed.clipNames;

    // 2) 网格依赖
    const std::string meshKey = "char_mesh";
    if (!meshPath.empty())
        desc.dependencies.meshes[meshKey] = meshPath;

    // 3) 单个实体（与普通场景实体完全同构；skinned 段由装配侧展开）
    {
        Resource::EntityDesc e;
        e.name = entName;
        Resource::TransformDesc td;
        td.position = {opt.position.x, opt.position.y, opt.position.z};
        td.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
        td.scale = {1.0f, 1.0f, 1.0f};
        e.transform = td;

        Resource::MeshDesc mesh;
        mesh.geometry = meshKey;
        mesh.materials = matKeys;
        mesh.castsShadow = parsed.castsShadow;
        mesh.receivesShadow = parsed.receivesShadow;
        e.mesh = mesh;

        // 初始剪辑：startClip > defaultClip > 第一个（与文档侧口径一致）
        std::string clipPath;
        const auto &clipPaths = desc.dependencies.clipPaths;
        if (!clipPaths.empty()) {
            size_t idx = 0;
            const std::string want = !opt.startClip.empty() ? opt.startClip : parsed.defaultClip;
            if (!want.empty()) {
                for (size_t i = 0; i < desc.dependencies.clipNames.size() && i < clipPaths.size(); ++i) {
                    if (desc.dependencies.clipNames[i] == want) {
                        idx = i;
                        break;
                    }
                }
            }
            clipPath = clipPaths[idx];
        }

        if (!desc.dependencies.skeletonPath.empty()) {
            Resource::SkinnedDesc sk;
            sk.skeleton = desc.dependencies.skeletonPath;
            sk.animationClip = clipPath;
            e.skinned = sk;
        }
        desc.entities.push_back(std::move(e));
    }

    if (logger)
        logger->Info("[{}] 合成完成: entity='{}' mesh='{}' materials={} textures={} clips={} hasSkeleton={}", kLogTag,
                     entName, meshPath, matKeys.size(), desc.dependencies.textures.size(),
                     desc.dependencies.clipPaths.size(), !desc.dependencies.skeletonPath.empty());

    // 环境（只有环境光）：缺省用采样默认值兜底 —— 不允许"角色没有环境"。
    desc.environment = opt.environment;
    EnsureDefaultAmbient(desc.environment);

    return desc;
}

// ========================================================================
// Build — 角色构建入口（合成 + 依赖批）
// ========================================================================

bool CharacterTaskOrchestrator::Build(const Resource::CharacterParseResult &parsed, const CharacterComposeOptions &opt,
                                      Boot::GameContext *context, Resource::HeapTag heapTag, uint64_t ownerSessionId,
                                      Callback onComplete) {
    // 参数校验：非法即回调 false 并返回（不留在 loading 状态）
    if (!context || !context->GeometryResourceManager || !parsed.valid) {
        auto *log = context ? context->Logging : nullptr;
        if (log)
            log->Error("[{}] 参数不合法（context={} geoMgr={} parsed.valid={}），拒绝构建", kLogTag, context != nullptr,
                       context && context->GeometryResourceManager != nullptr, parsed.valid);
        if (onComplete)
            onComplete(false);
        return false;
    }

    m_context = context;
    m_heapTag = heapTag;
    m_ownerSessionId = ownerSessionId;
    m_onComplete = std::move(onComplete);
    m_taskId = 0;
    m_batch.reset();
    m_loading = true;

    auto *log = context->Logging;

    // 合成（纯 CPU）：解析结果 → 角色自己的描述（**不**产出场景描述）
    m_desc = Compose(parsed, opt);

    // 依赖路径：`Compose` 已把它们解析成绝对路径（`Core::Vfs`，相对 `.character` 自身目录），这里直接取用。
    //   骨架 / 剪辑不进依赖批（它们由蒙皮/动画系统按绝对路径自行加载，且动画管线当前搁置）。
    std::vector<std::string> assets;
    assets.reserve(m_desc.dependencies.meshes.size() + m_desc.dependencies.textures.size());
    for (const auto &[key, path] : m_desc.dependencies.meshes) {
        if (!path.empty())
            assets.push_back(path);
    }
    for (const auto &[key, path] : m_desc.dependencies.textures) {
        if (!path.empty())
            assets.push_back(path);
    }

    if (assets.empty()) {
        if (log)
            log->Info("[{}] 无依赖资产，直接组装（角色='{}'）", kLogTag, m_desc.name);
        OnDependenciesLoaded();
        return true;
    }

    if (log)
        log->Info("[{}] 提交依赖批: {} 项（{} meshes / {} textures）角色='{}'", kLogTag, assets.size(),
                  m_desc.dependencies.meshes.size(), m_desc.dependencies.textures.size(), m_desc.name);

    // 分发前同步 heapTag：编辑器多堆模式下纹理 SRV 必须落在渲染绑定的 EditorViewport 堆
    Resource::AssetManager::GetInstance().SetHeapTag(m_heapTag);
    m_batch = Resource::AssetManager::GetInstance().LoadBatch(assets, nullptr, [this]() {
        auto *l = m_context ? m_context->Logging : nullptr;
        if (l)
            l->Info("[{}] 依赖批完成 → OnDependenciesLoaded", kLogTag);
        OnDependenciesLoaded();
    });

    if (log)
        log->Info("[{}] 依赖批已提交，batch={}", kLogTag, static_cast<void *>(m_batch.get()));
    return true;
}

// ========================================================================
// OnDependenciesLoaded — 依赖就绪（主线程）：句柄映射 → 材质注册 → 产物组装 → 材质上传
// ========================================================================

void CharacterTaskOrchestrator::OnDependenciesLoaded() {
    if (!m_context || !m_context->Logging) {
        Fail("GameContext/Logging 为空");
        return;
    }

    // 句柄映射 / 内联材质注册：直接吃角色描述的原料（键表 + 实体表），不经场景描述
    const Construct::TextureSrvTable texTable =
        Construct::BuildTextureSrvTable(m_desc.dependencies.textures, m_context, kLogTag);
    auto geoMap = Construct::BuildGeometryMap(m_desc.dependencies.meshes, m_desc.entities, m_context, kLogTag,
                                              /*collectProceduralUris=*/false); // 角色几何只来自 mesh 依赖
    auto matMap = Construct::RegisterInlineMaterials(m_desc.materials, m_context, texTable, kLogTag);

    // 产物组装（角色自己的结构 / 只注入会话）
    auto data = std::make_shared<CharacterConstructData>();
    data->name = m_desc.name;
    data->genType = GENERATOR_TYPE_CHARACTER_CONSTRUCTOR;
    data->ownerSessionId = m_ownerSessionId;
    data->entities = m_desc.entities;
    data->geoMap = std::move(geoMap);
    data->matMap = std::move(matMap);
    // 环境随产物带走（`Compose` 内 `EnsureDefaultAmbient` 已保证至少有一份环境光）；
    //   装配阶段把它交给装配，**不**在这里写全局渲染状态。
    data->environment = m_desc.environment;

    // 构建身份 + 入库：票号由进程级发号器分配（与场景/预览共享同一发号空间，绝不撞号）
    m_taskId = Construct::StoreConstructProduct(data, kLogTag);

    // 材质常量缓冲上传（GPU 就绪后才发事件）
    Construct::UploadMaterialBuffer(m_context, m_heapTag, m_batch, kLogTag, m_desc.name, [this](bool ok) {
        if (ok)
            OnReady();
        else
            Fail("材质常量缓冲上传失败");
    });
}

// ========================================================================
// OnReady — 材质（含 buffer）GPU 就绪 → 发事件（角色唯一的完成通知）
// ========================================================================

void CharacterTaskOrchestrator::OnReady() {
    // payload：高位 = 生成器类型（角色 = 1），低位 = 票号；产物 key 由同一对值生成
    Construct::DispatchConstructComplete(GENERATOR_TYPE_CHARACTER_CONSTRUCTOR, m_taskId);

    if (m_context && m_context->Logging)
        m_context->Logging->Info("[{}] 角色 '{}' 就绪（taskId={} genType={} ownerSession={}）", kLogTag, m_desc.name,
                                 m_taskId, GENERATOR_TYPE_CHARACTER_CONSTRUCTOR, m_ownerSessionId);

    m_loading = false;
    auto cb = std::move(m_onComplete);
    m_onComplete = nullptr;
    if (cb)
        cb(true);
}

// ========================================================================
// Fail — 统一失败路径（复位状态 + 回调 false）
// ========================================================================

void CharacterTaskOrchestrator::Fail(const char *reason) {
    if (m_context && m_context->Logging)
        m_context->Logging->Error("[{}] 构建失败：{}（角色='{}' ownerSession={}）", kLogTag, reason, m_desc.name,
                                  m_ownerSessionId);

    m_loading = false;
    auto cb = std::move(m_onComplete);
    m_onComplete = nullptr;
    if (cb)
        cb(false);
}

} // namespace DX12Engine::Scene
