#include "CharacterTaskOrchestrator.h"
#include "Boot/GameContext.h"
#include "ConstructTaskUtils.h"
#include "Logger/Logger.h"
#include "Resource/Manager/AnimationManager.h" // 剪辑注册（值已内联，直接 RegisterClip）
#include "Resource/Manager/SkeletonManager.h"  // 骨架注册（值已内联，直接 RegisterSkeleton）
#include <algorithm>
#include <utility>

using namespace DX12Engine;
using namespace DX12Engine::Resource;
using namespace DX12Engine::World;
using namespace DX12Engine::Construct; // 编排器与产物在本命名空间

namespace {
constexpr const char *kLogTag = "CharacterOrchestrator";
}

// ========================================================================
// Load — 编排入口
//
//   描述（已展开内联）→ 选剪辑 → 注册骨架/剪辑（CPU 同步）
//   → 材质纹理键化 + 收集网格/纹理路径 → 依赖批（AssetManager）
// ========================================================================
bool CharacterTaskOrchestrator::Load(const Resource::CharacterDescription &desc, Boot::GameContext *context,
                                     Resource::HeapTag heapTag, uint64_t ownerSessionId, Callback onComplete) {
    m_context = context;
    m_heapTag = heapTag;
    m_ownerSessionId = ownerSessionId;
    m_onComplete = std::move(onComplete);
    m_taskId = 0;
    m_batch.reset();
    m_loading = true;

    m_skeletonHandle = Resource::SkeletonHandle::Invalid();
    m_clipHandle = Resource::ClipHandle::Invalid();
    m_clipName.clear();
    m_meshKeyToPath.clear();
    m_texKeyToPath.clear();
    m_materialDescs.clear();
    m_materialKeyOrder.clear();

    auto *log = context ? context->Logging : nullptr;

    // ── 参数校验（非法即回调 false，不留在 loading 状态）──
    if (!context || !context->GeometryResourceManager || !log || desc.parts.empty() || desc.meshes.empty()) {
        if (log) {
            log->Error("[{}] 参数不合法（context={} geoMgr={} log={} parts={} meshes={}），拒绝编排", kLogTag,
                       context != nullptr, context && context->GeometryResourceManager != nullptr, log != nullptr,
                       desc.parts.size(), desc.meshes.size());
        }
        Fail("参数不合法");
        return false;
    }

    m_desc = desc;

    // ── ① 首选剪辑 = description.defaultClip（loader 已保证命中 clips，否则回退首项）──
    m_clipName = desc.defaultClip;
    if (!m_clipName.empty() && !desc.FindClip(m_clipName)) {
        log->Warn("[{}] 剪辑 '{}' 不在描述中，回退首项", kLogTag, m_clipName);
        m_clipName = desc.clips.empty() ? std::string{} : desc.clips.front().name;
    }

    // ── ② 骨架（CPU 同步注册：描述里已是解析好的值，无需再读文件）──
    if (desc.IsSkinned()) {
        if (!context->SkeletonMgr) {
            log->Error("[{}] SkeletonMgr 为空，无法注册骨架", kLogTag);
        } else {
            m_skeletonHandle = context->SkeletonMgr->RegisterSkeleton(desc.skeleton);
            if (!m_skeletonHandle.IsValid()) {
                Fail("骨架注册失败");
                return false;
            }
            log->Info("[{}] 骨架已注册：bones={} sockets={}", kLogTag, desc.skeleton.BoneCount(),
                      desc.skeleton.Sockets.size());
        }
    }

    // ── ③ 剪辑（只注册选中的那一条；整张表不进组件）──
    if (const auto *clip = desc.FindClip(m_clipName)) {
        if (!context->AnimationMgr) {
            log->Warn("[{}] AnimationMgr 为空，剪辑 '{}' 未注册", kLogTag, m_clipName);
        } else {
            m_clipHandle = context->AnimationMgr->RegisterClip(clip->clip);
            log->Info("[{}] 剪辑已注册：'{}'（{}）handle={}", kLogTag, m_clipName, clip->sourcePath,
                      m_clipHandle.IsValid() ? "ok" : "invalid");
        }
    }

    // ── ④ 材质纹理键化（工具函数按"键"工作）+ 收集依赖路径 ──
    //   每个材质每个非空纹理槽生成键 "m{i}_{slot}"，材质内改为键，路径进 m_texKeyToPath
    for (size_t i = 0; i < desc.materials.size(); ++i) {
        Resource::MaterialDesc md = desc.materials[i].desc;
        const std::string prefix = "m" + std::to_string(i) + "_";
        auto keyify = [&](std::string &slot, const char *slotName) {
            if (slot.empty())
                return;
            const std::string key = prefix + slotName;
            m_texKeyToPath[key] = slot; // 路径（已由 loader 归一化为虚拟绝对）
            slot = key;
        };
        keyify(md.textures.baseColor, "baseColor");
        keyify(md.textures.normal, "normal");
        keyify(md.textures.metallicRoughness, "metallicRoughness");
        keyify(md.textures.ao, "ao");
        keyify(md.textures.emissive, "emissive");

        const std::string matKey = "m" + std::to_string(i);
        m_materialDescs[matKey] = std::move(md);
        m_materialKeyOrder.push_back(matKey);
    }

    // 网格键（v4 描述给下标 → 工具函数要键）
    for (size_t i = 0; i < desc.meshes.size(); ++i)
        m_meshKeyToPath["g" + std::to_string(i)] = desc.meshes[i];

    // ── ⑤ 依赖批：网格 + 纹理（去重后提交）──
    std::vector<std::string> assets;
    assets.reserve(m_meshKeyToPath.size() + m_texKeyToPath.size());
    for (const auto &[key, path] : m_meshKeyToPath) {
        if (!path.empty())
            assets.push_back(path);
    }
    for (const auto &[key, path] : m_texKeyToPath) {
        if (!path.empty())
            assets.push_back(path);
    }
    std::sort(assets.begin(), assets.end());
    assets.erase(std::unique(assets.begin(), assets.end()), assets.end());

    if (assets.empty()) {
        log->Info("[{}] 无 GPU 依赖（无网格/纹理），直接组装产物：角色='{}'", kLogTag, desc.name);
        OnDependenciesLoaded();
        return true;
    }

    log->Info("[{}] 提交依赖批：{} 项（{} meshes / {} textures）角色='{}'", kLogTag, assets.size(),
              m_meshKeyToPath.size(), m_texKeyToPath.size(), desc.name);

    // 多堆模式下纹理 SRV 必须落在渲染绑定的堆
    Resource::AssetManager::GetInstance().SetHeapTag(m_heapTag);
    m_batch = Resource::AssetManager::GetInstance().LoadBatch(assets, nullptr, [this]() {
        if (m_context && m_context->Logging)
            m_context->Logging->Info("[{}] 依赖批完成 → OnDependenciesLoaded", kLogTag);
        OnDependenciesLoaded();
    });
    return true;
}

// ========================================================================
// OnDependenciesLoaded — 依赖就绪（主线程）
//
//   SRV 表 → 材质注册 → 几何句柄 → 组装 CharacterConstructData → 入库 → 材质 buffer 上传
// ========================================================================
void CharacterTaskOrchestrator::OnDependenciesLoaded() {
    if (!m_context || !m_context->Logging) {
        Fail("GameContext/Logging 为空");
        return;
    }
    auto *log = m_context->Logging;

    // ① 纹理 → SRV 索引表；② 材质按纹理键注册
    const Construct::TextureSrvTable texTable = Construct::BuildTextureSrvTable(m_texKeyToPath, m_context, kLogTag);
    const auto matMap = Construct::RegisterInlineMaterials(m_materialDescs, m_context, texTable, kLogTag);

    // ③ 几何句柄（角色几何只来自描述网格表，无程序化 URI）
    const auto geoMap = Construct::BuildGeometryMap(m_meshKeyToPath, {}, m_context, kLogTag,
                                                    /*collectProceduralUris=*/false);

    // ④ 组装产物（字段逐项对应 ECS 组件，装配侧零查表）
    auto data = std::make_shared<CharacterConstructData>();
    data->id.name = m_desc.name;
    data->id.genType = m_genType;
    data->id.ownerSessionId = m_ownerSessionId;
    data->skeleton = m_skeletonHandle;
    data->initialClipName = m_clipName;
    data->initialClip = m_clipHandle;

    uint32_t missingMesh = 0, missingMat = 0;
    data->parts.reserve(m_desc.parts.size());
    for (size_t pi = 0; pi < m_desc.parts.size(); ++pi) {
        const auto &src = m_desc.parts[pi];
        CharacterPartConstructData part;
        part.name = src.name;
        part.castsShadow = src.castsShadow;
        part.receivesShadow = src.receivesShadow;
        part.socket = src.socket;
        part.group = src.group;
        part.variant = src.variant;

        // 父部件：描述侧是名字，产物侧是下标（装配按顺序建实体，父必在更靠前）
        part.parentPart = -1;
        if (!src.parent.empty()) {
            for (size_t k = 0; k < pi; ++k) {
                if (m_desc.parts[k].name == src.parent) {
                    part.parentPart = static_cast<int32_t>(k);
                    break;
                }
            }
            if (part.parentPart < 0)
                log->Error("[{}] 部件 '{}' 的父 '{}' 未在前序部件中找到（关系将丢失）", kLogTag, src.name, src.parent);
        }

        // 网格句柄
        const auto git = geoMap.find("g" + std::to_string(src.mesh));
        if (git != geoMap.end() && git->second.IsValid()) {
            part.mesh = git->second;
        } else {
            ++missingMesh;
            log->Error("[{}] 部件 '{}' 的网格下标 {} 无有效 GeometryHandle（该部件画不出来）", kLogTag, src.name,
                       src.mesh);
        }

        // 材质槽句柄（下标 = 槽位 = 子网格）
        part.materialSlots.reserve(src.materialSlots.size());
        for (uint32_t matIdx : src.materialSlots) {
            if (matIdx >= m_materialKeyOrder.size()) {
                ++missingMat;
                part.materialSlots.push_back(Resource::MaterialHandle::Invalid());
                log->Error("[{}] 部件 '{}' 的材质下标 {} 越界（materials 共 {}）", kLogTag, src.name, matIdx,
                           m_materialKeyOrder.size());
                continue;
            }
            const auto mit = matMap.find(m_materialKeyOrder[matIdx]);
            if (mit == matMap.end() || !mit->second.IsValid()) {
                ++missingMat;
                part.materialSlots.push_back(Resource::MaterialHandle::Invalid());
                log->Error("[{}] 部件 '{}' 的材质下标 {} 注册失败", kLogTag, src.name, matIdx);
                continue;
            }
            part.materialSlots.push_back(mit->second);
        }

        data->parts.push_back(std::move(part));
    }

    log->Info("[{}] 产物组装：角色='{}' parts={} skeleton={} clip='{}' 缺网格={} 缺材质={}", kLogTag, m_desc.name,
              data->parts.size(), data->skeleton.IsValid() ? "ok" : "none", data->initialClipName, missingMesh,
              missingMat);

    // ⑤ 入库（票号由进程级发号器分配）
    m_taskId = Construct::StoreConstructProduct(data, kLogTag);

    // ⑥ 材质常量缓冲上传完成 → 才发事件
    Construct::UploadMaterialBuffer(m_context, m_heapTag, m_batch, kLogTag, m_desc.name, [this](bool ok) {
        if (ok)
            OnReady();
        else
            Fail("材质常量缓冲上传失败");
    });
}

// ========================================================================
// OnReady — GPU 就绪后发完成事件（角色唯一的完成通知）
// ========================================================================
void CharacterTaskOrchestrator::OnReady() {
    Construct::DispatchConstructComplete(m_genType, m_taskId);

    if (m_context && m_context->Logging) {
        m_context->Logging->Info("[{}] 角色 '{}' 就绪（taskId={} genType={} ownerSession={}）", kLogTag, m_desc.name,
                                 m_taskId, m_genType, m_ownerSessionId);
    }

    m_loading = false;
    auto cb = std::move(m_onComplete);
    m_onComplete = nullptr;
    if (cb)
        cb(true);
}

// ========================================================================
// Fail — 统一失败路径
// ========================================================================
void CharacterTaskOrchestrator::Fail(const char *reason) {
    if (m_context && m_context->Logging) {
        m_context->Logging->Error("[{}] 编排失败：{}（角色='{}' ownerSession={}）", kLogTag, reason, m_desc.name,
                                  m_ownerSessionId);
    }

    m_loading = false;
    auto cb = std::move(m_onComplete);
    m_onComplete = nullptr;
    if (cb)
        cb(false);
}

// ========================================================================
// 产物 → 资产描述（双向管线的反向端，与 `Load` 对称）
//
//   正向：`CharacterDescription` ──(Load)──> `CharacterConstructData`
//   反向：`CharacterConstructData` + `sourceMeta` ──> `CharacterDescription`
//
//   句柄无法反推资产键（`mesh` / `materialSlots` / `skeleton` / `initialClip`）→ 一律沿用 `sourceMeta`；
//   产物覆盖**结构字段**：部件名 / 阴影标志 / 父子与挂点 / group / variant / 初始剪辑名。
//   部件数量不一致时整体沿用 `sourceMeta` 的结构（无法按序对齐，宁保守不错位）。
// ========================================================================
Resource::CharacterDescription
CharacterTaskOrchestrator::ToDescription(const CharacterConstructData &data,
                                         const Resource::CharacterDescription &sourceMeta) {
    Resource::CharacterDescription desc = sourceMeta; // 资产键与展开值保留

    if (!data.id.name.empty())
        desc.name = data.id.name;
    if (!data.initialClipName.empty())
        desc.defaultClip = data.initialClipName;

    if (desc.parts.size() != data.parts.size())
        return desc; // 结构对不齐：只回写名称 / 默认剪辑

    for (size_t i = 0; i < data.parts.size(); ++i) {
        const CharacterPartConstructData &src = data.parts[i];
        Resource::CharacterPart &dst = desc.parts[i];

        if (!src.name.empty())
            dst.name = src.name;
        dst.castsShadow = src.castsShadow;
        dst.receivesShadow = src.receivesShadow;
        dst.group = src.group;
        dst.variant = src.variant;

        // 产物用下标表达父子，描述用**部件名**（必须指向更靠前的部件）
        dst.parent.clear();
        dst.socket.clear();
        if (src.parentPart >= 0 && static_cast<size_t>(src.parentPart) < i) {
            const size_t parentIndex = static_cast<size_t>(src.parentPart);
            dst.parent = data.parts[parentIndex].name;
            if (dst.parent.empty())
                dst.parent = desc.parts[parentIndex].name;
        } else if (!src.socket.empty()) {
            dst.socket = src.socket;
        }
    }

    return desc;
}
