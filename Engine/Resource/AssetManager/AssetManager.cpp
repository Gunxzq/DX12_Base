#include "AssetManager.h"
#include "Asset/IO/Loader/SceneDescription.h"
#include "Background/AnimationLoadTask.h"
#include "Background/GeometryProceduralTask.h"
#include "Common/Common.h"
#include "Core/Vfs.h" // 路径统一解析（虚拟根 = 项目根）
#include "Renderer/RHI/D3D12DeviceContext.h"
#include <algorithm>
#include <cctype>
#include <filesystem>

namespace DX12Engine::Resource {

AssetManager &AssetManager::GetInstance() {
    static AssetManager instance;
    return instance;
}

void AssetManager::Initialize(Renderer::D3D12DeviceContext *deviceContext, Async::BackgroundExecutor *executor,
                              Resource::GeometryResourceManager *geoMgr, Resource::MaterialManager *matMgr,
                              Resource::TextureManager *texMgr, Resource::SkeletonManager *skeletonMgr,
                              Resource::AnimationManager *animMgr, Resource::DescriptorHeapCollection *descHeaps) {
    m_deviceContext = deviceContext;
    m_executor = executor;
    m_geoMgr = geoMgr;
    m_matMgr = matMgr;
    m_texMgr = texMgr;
    m_skeletonMgr = skeletonMgr;
    m_animMgr = animMgr;
    m_descHeaps = descHeaps;

    // ── 注册默认加载器（2026-08-02 定案：后缀注册表替代 switch(type)） ──
    // 各资产类型 Loader 定义在 Loaders/*.cpp（按资产类型拆文件，参照属性卡 Register*Editor 模式）
    // 编辑器/Game 端也可在使用 AssetManager 之前自行调用 Register*Loader 覆盖默认注册
    RegisterMeshLoader();
    RegisterTextureLoader();
    RegisterMaterialLoader();
    RegisterSkeletonLoader();
}

void AssetManager::Shutdown() {
    m_activeBatches.clear();
    m_loaders.clear();
    m_deviceContext = nullptr;
    m_executor = nullptr;
}

// ========================================================================
// 注册表：RegisterLoader / InferType / FindLoader / Load
// ========================================================================

void AssetManager::RegisterLoader(std::string ext, AssetType type, LoaderFunc func) {
    // 统一小写带点（".dxmesh"），忽略大小写
    for (auto &c : ext)
        c = (char)tolower((unsigned char)c);
    if (ext.empty() || ext[0] != '.')
        ext = "." + ext;
    m_loaders[ext] = LoaderEntry{std::move(func), type};
}

AssetType AssetManager::InferType(const std::string &path) const {
    const LoaderEntry *entry = FindLoader(path);
    return entry ? entry->type : AssetType::None;
}

const LoaderEntry *AssetManager::FindLoader(const std::string &path) const {
    // 1. 取 extension() 小写查表
    std::filesystem::path p(path);
    std::string ext = p.extension().string();
    for (auto &c : ext)
        c = (char)tolower((unsigned char)c);
    auto it = m_loaders.find(ext);
    if (it != m_loaders.end())
        return &it->second;

    // 2. 双后缀：剥掉 .json 再查（kd-03.scene.json → stem=kd-03.scene → .scene）
    if (ext == ".json") {
        std::string ext2 = p.stem().extension().string();
        for (auto &c : ext2)
            c = (char)tolower((unsigned char)c);
        auto it2 = m_loaders.find(ext2);
        if (it2 != m_loaders.end())
            return &it2->second;
    }
    return nullptr;
}

uint32_t AssetManager::Load(const std::string &path, AssetCallback onComplete, uint8_t priority) {
    uint32_t id = m_nextRequestId++;

    // 相对路径 → Content 根下的绝对路径（2026-12-03）：
    // 路径与缓存身份（2026-12-05）：
    //   resolvedPath = 物理绝对（loader / ifstream 用）
    //   cacheKey     = **虚拟绝对**（/Content/...，资产身份）—— 描述文件里存的就是这个形态，
    //                  消费者（BuildTextureSrvTable / BuildGeometryMap 等）按同一字符串查缓存才命中。
    //   `procedural://` 这类 URI 两者都原样透传。
    const bool isUri = path.find("://") != std::string::npos;
    const std::string resolvedPath = isUri ? path : Core::Vfs::ResolveFromRoot(path);
    const std::string cacheKey = isUri ? resolvedPath : Core::Vfs::ToVirtual(resolvedPath);

    // 检查缓存：同资产已加载过则直接回调解
    if (TryCache(cacheKey, onComplete)) {
        return id;
    }

    if (!m_deviceContext || !m_executor) {
        if (onComplete) {
            AssetResult result;
            result.type = InferType(resolvedPath);
            result.path = resolvedPath;
            result.success = false;
            onComplete(result);
        }
        return id;
    }

    // 处理 procedural:// URI scheme（程序化几何体，不走文件后缀注册表）
    if (resolvedPath.find("procedural://") == 0) {
        OutputDebugStringA(("[AssetManager] Load: procedural URI detected: " + resolvedPath + "\n").c_str());
        return LoadProceduralGeometry(resolvedPath, std::move(onComplete), priority);
    }

    // 按后缀查加载器（剥 .json 再试）；无匹配加载器则失败
    const LoaderEntry *entry = FindLoader(resolvedPath);
    if (!entry) {
        if (onComplete) {
            AssetResult result;
            result.type = InferType(resolvedPath);
            result.path = resolvedPath;
            result.success = false;
            onComplete(result);
        }
        return id;
    }

    return entry->func(resolvedPath, std::move(onComplete), priority);
}

// ========================================================================
// LoadAnimation（.anim 专用入口：anim 与 bone 以骨骼名紧密耦合，不注册注册表）
// ========================================================================

uint32_t AssetManager::LoadAnimation(const std::string &path, const std::vector<std::string> &boneNames,
                                     AssetCallback onComplete, uint8_t priority) {
    uint32_t id = m_nextRequestId++;

    // 路径与缓存身份（2026-12-05，同 Load 口径）：IO 用物理路径，缓存 key 用虚拟绝对
    const std::string resolvedPath = Core::Vfs::ResolveFromRoot(path);
    const std::string cacheKey = Core::Vfs::ToVirtual(resolvedPath);

    // 检查缓存：同资产已加载过则直接回调解
    if (TryCache(cacheKey, onComplete)) {
        return id;
    }

    if (!m_executor || !m_animMgr) {
        if (onComplete) {
            AssetResult result;
            result.type = AssetType::Animation;
            result.path = resolvedPath;
            result.success = false;
            onComplete(result);
        }
        return id;
    }

    auto sharedPath = std::make_shared<std::string>(resolvedPath);
    auto sharedKey = std::make_shared<std::string>(cacheKey);
    auto callback = std::move(onComplete);

    {
        char buf[256];
        sprintf_s(buf, "[AssetManager] Loading Animation: %s\n", resolvedPath.c_str());
        OutputDebugStringA(buf);
    }

    // Delegate to AnimationLoadTask（纯 CPU：解析 .anim JSON → 注册到 AnimationManager）
    auto result = std::make_shared<Async::AnimationLoadResult>();
    auto task = Async::AnimationLoadTask::Create(resolvedPath, m_animMgr, boneNames, result);
    auto origOnComplete = std::move(task.onComplete);
    task.onComplete = [this, sharedPath, sharedKey, callback, result,
                       origOnComplete = std::move(origOnComplete)](bool success) mutable {
        if (origOnComplete)
            origOnComplete(success);
        AssetResult res;
        res.type = AssetType::Animation;
        res.path = *sharedPath;
        res.success = result->handle.IsValid();
        if (result->handle.IsValid())
            res.clipHandle = result->handle;
        m_cache[*sharedKey] = res; // 缓存身份 = 虚拟绝对路径（与描述文件一致）
        if (callback)
            callback(res);
    };
    m_executor->SubmitLoadTask(std::move(task));
    return id;
}

bool AssetManager::TryCache(const std::string &path, AssetCallback &callback) {
    auto it = m_cache.find(path);
    if (it != m_cache.end()) {
        if (callback)
            callback(it->second);
        return true;
    }
    return false;
}

// ========================================================================
// LoadProceduralGeometry — 程序化几何体加载器（procedural:// URI scheme）
//
// URI 格式：procedural://<type>/<param1>/<param2>/...
//   示例：procedural://grid/840/780/32/32
//         procedural://cube
//         procedural://sphere/radius/rings/segments
// ========================================================================

uint32_t AssetManager::LoadProceduralGeometry(const std::string &uri, AssetCallback onComplete, uint8_t priority) {
    uint32_t id = m_nextRequestId++;

    // 解析 URI：procedural://<type>/<params...>
    std::string remain = uri;
    // 去掉 "procedural://" 前缀
    const std::string prefix = "procedural://";
    if (remain.find(prefix) == 0)
        remain = remain.substr(prefix.size());

    // 按 '/' 分割
    std::vector<std::string> parts;
    size_t start = 0, end;
    while ((end = remain.find('/', start)) != std::string::npos) {
        parts.push_back(remain.substr(start, end - start));
        start = end + 1;
    }
    parts.push_back(remain.substr(start));

    if (parts.empty()) {
        if (onComplete) {
            AssetResult result;
            result.type = AssetType::Mesh;
            result.path = uri;
            result.success = false;
            onComplete(result);
        }
        return id;
    }

    std::string type = parts[0];
    Resource::ProceduralGeometryDesc pgd;
    pgd.type = type;

    if (type == "grid" && parts.size() >= 3) {
        pgd.width = std::stof(parts[1]);
        pgd.depth = std::stof(parts[2]);
        pgd.widthSegments = (parts.size() >= 4) ? (uint32_t)std::stoul(parts[3]) : 32;
        pgd.depthSegments = (parts.size() >= 5) ? (uint32_t)std::stoul(parts[4]) : 32;
    } else if (type == "sphere" && parts.size() >= 2) {
        pgd.radius = std::stof(parts[1]);
        pgd.rings = (parts.size() >= 3) ? (uint32_t)std::stoul(parts[2]) : 16;
        pgd.segments = (parts.size() >= 4) ? (uint32_t)std::stoul(parts[3]) : 16;
    }
    // "cube" 无需额外参数

    auto result = std::make_shared<Async::GeometryProceduralOutput>();
    auto task = Async::GeometryProceduralTask::Create(type, pgd, m_deviceContext->GetDevice(),
                                                      &m_deviceContext->GetCommandManager(), m_geoMgr, result);

    OutputDebugStringA(("[AssetManager] LoadProceduralGeometry: " + uri + " -> task created, submitting\n").c_str());

    auto sharedUri = std::make_shared<std::string>(uri);
    auto prevOnComplete = std::move(task.onComplete);
    task.onComplete = [this, sharedUri, onComplete = std::move(onComplete), result,
                       prevOnComplete = std::move(prevOnComplete)](bool success) mutable {
        // 先调用 GeometryProceduralTask 原始回调（注册几何体到 GeometryResourceManager）
        if (prevOnComplete)
            prevOnComplete(success);
        AssetResult res;
        res.type = AssetType::Mesh;
        res.path = *sharedUri;
        res.success = result->success;
        res.geometryHandle = result->geometryHandle;
        m_cache[*sharedUri] = res;
        if (onComplete)
            onComplete(res);
    };

    m_executor->SubmitLoadTask(std::move(task));
    return id;
}

AssetBatchPtr AssetManager::LoadBatch(const std::vector<std::string> &paths, AssetCallback perAssetComplete,
                                      std::function<void()> onAllComplete) {

    uint32_t batchId = m_nextBatchId++;
    std::vector<AssetRequest> requests;
    requests.reserve(paths.size());

    for (const auto &path : paths) {
        requests.push_back({m_nextRequestId++, path, 1, [this, perAssetComplete, batchId](const AssetResult &result) {
                                if (perAssetComplete)
                                    perAssetComplete(result);

                                auto it = std::find_if(m_activeBatches.begin(), m_activeBatches.end(),
                                                       [batchId](const AssetBatchPtr &b) { return b->id == batchId; });
                                if (it == m_activeBatches.end())
                                    return;

                                (*it)->OnAssetComplete(result.success);
                            }});
    }

    auto batch = std::make_shared<AssetBatch>(batchId, std::move(requests), std::move(onAllComplete));
    m_activeBatches.push_back(batch);

    for (auto &req : batch->requests) {
        Load(req.path, req.onComplete, req.priority);
    }

    return batch;
}

void AssetManager::Update() {
    // BackgroundExecutor::Tick 由 Editor/Game 主循环驱动（见项目规则 #15），
    // AssetManager 自身无需额外动作；保留入口以兼容既有调用。
}

} // namespace DX12Engine::Resource
