#include "AssetLoader.h"
#include "Core/Vfs.h" // 路径统一解析（虚拟根 = 项目根）
#include "Logger/Logger.h"
#include <fstream>

namespace DX12Engine::Resource {

AssetLoader &AssetLoader::GetInstance() {
    static AssetLoader instance;
    return instance;
}

// 将调用方路径解析为物理绝对路径（2026-12-05：改走 Core::Vfs，虚拟根 = 项目根）
//   调用方传入的是"相对虚拟根"的路径，如 "Content/Textures/bricks.dds"；绝对路径原样归一化。
static std::wstring ResolveAssetPath(const std::wstring &path) {
    const std::string narrow(path.begin(), path.end()); // 资产路径为 ASCII
    const std::string resolved = DX12Engine::Core::Vfs::ResolveFromRoot(narrow);
    if (resolved.empty())
        return path;
    return std::wstring(resolved.begin(), resolved.end());
}

bool AssetLoader::LoadTextureFromFile(const std::wstring &path, DDSTextureInfo &outInfo) {
    std::wstring fullPath = ResolveAssetPath(path);
    Logger::Logger::GetInstance()->Info("[AssetLoader] Loading texture: {}",
                                        std::string(fullPath.begin(), fullPath.end()));
    // 1. 打开文件
    std::ifstream file(fullPath, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        ErrorReporter::Report("AssetLoader: Failed to open file");
        return false;
    }

    // 2. 读取二进制数据
    size_t fileSize = file.tellg();
    file.seekg(0, std::ios::beg);

    std::vector<uint8_t> fileData(fileSize);
    file.read(reinterpret_cast<char *>(fileData.data()), fileSize);
    file.close();

    // 3. 调用 DDSLoader 解析
    return DDSLoader::LoadFromMemory(fileData.data(), fileSize, outInfo);
}

bool AssetLoader::LoadTextureFromMemory(const uint8_t *data, size_t dataSize, DDSTextureInfo &outInfo) {
    if (!data || dataSize == 0) {
        return false;
    }
    return DDSLoader::LoadFromMemory(data, dataSize, outInfo);
}

// ========================================================================
// 地形加载
// ========================================================================

bool AssetLoader::LoadTerrainFromFile(const std::wstring &path, float width, float depth, float maxHeight,
                                      uint32_t segments, TerrainMeshData &outMesh) {
    std::wstring fullPath = ResolveAssetPath(path);
    std::ifstream file(fullPath, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        ErrorReporter::Report("AssetLoader: Failed to open terrain file");
        return false;
    }

    size_t fileSize = file.tellg();
    file.seekg(0, std::ios::beg);

    std::vector<uint8_t> fileData(fileSize);
    file.read(reinterpret_cast<char *>(fileData.data()), fileSize);
    file.close();

    return LoadTerrainFromMemory(fileData.data(), fileSize, width, depth, maxHeight, segments, outMesh);
}

bool AssetLoader::LoadTerrainFromMemory(const uint8_t *data, size_t dataSize, float width, float depth, float maxHeight,
                                        uint32_t segments, TerrainMeshData &outMesh) {
    if (!data || dataSize == 0) {
        return false;
    }
    return TerrainLoader::LoadFromPNG(data, dataSize, width, depth, maxHeight, segments, outMesh);
}

} // namespace DX12Engine::Resource
