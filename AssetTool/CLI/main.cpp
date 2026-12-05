// ========================================================================
// AssetTool — UKW PowerUp Kit 资产离线转换工具
//
// 用法:
//   AssetTool x2mesh <input.x> <output.dxmesh>         — .x → .dxmesh
//   AssetTool x2scene <input.x> <output.scene.json>    — .x → scene.json
//   AssetTool hod2json <input.hod> <output.json>       — .hod → JSON
//   AssetTool hod2txt <input.hod> <output.txt>         — .hod → 可读文本
//   AssetTool spt2json <input.spt> <output.json>       — .spt → 场景JSON
//   AssetTool png2dds <input.png> <output.dds>         — PNG → DDS
//   AssetTool ddsdecrypt <input.dds> <output.dds>      — XOR 解密 DDS
//   AssetTool decrypt <input> <output>                  — XOR 解密
//   AssetTool batch <input_dir> <output_dir>            — 批量处理目录
// ========================================================================

#include "Asset/Definitions/Mesh/DxMeshFormat.h"
#include "Asset/IO/Writer/DxMeshWriter.h"
#include "Core/ANIParser.h"
#include "Core/AnimClipConverter.h"
#include "Core/FbxMeshConverter.h"
#include "Core/HODParser.h"
#include "Core/IKSolver.h"
#include "Core/MPDParser.h"
#include "Core/MPDSceneParser.h"
#include "Core/MapSceneConverter.h"
#include "Core/RobotMerger.h"
#include "Core/ScriptSPTParser.h"
#include "Core/TextureConverter.h"
#include "Core/XFileDirectReader.h"
#include "Core/XFileParser.h"
#include "Core/XORCipher.h"

#include <assimp/Importer.hpp>
#include <assimp/postprocess.h>
#include <assimp/scene.h>

#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

// ==========================================================================
// 辅助函数
// ==========================================================================

/// 确定性伪随机噪声（基于输入坐标返回 0..1 的稳定值，无状态依赖）
static float DeterministicNoise(int x, int y) {
    unsigned h = static_cast<unsigned>(x) * 374761393u + static_cast<unsigned>(y) * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h = h ^ (h >> 16);
    return static_cast<float>(h) / 4294967295.0f; // 0..1 range over full uint32
}

static std::string GetExtension(const std::string &path) {
    auto ext = fs::path(path).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext;
}

static std::string ReplaceExtension(const std::string &path, const std::string &newExt) {
    auto p = fs::path(path);
    return p.replace_extension(newExt).string();
}

static std::string GetStem(const std::string &path) { return fs::path(path).stem().string(); }

static bool ReadFile(const std::string &path, std::vector<uint8_t> &outData) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file)
        return false;
    size_t size = static_cast<size_t>(file.tellg());
    file.seekg(0, std::ios::beg);
    outData.resize(size);
    file.read(reinterpret_cast<char *>(outData.data()), size);
    return true;
}

static bool WriteFile(const std::string &path, const void *data, size_t size) {
    std::ofstream file(path, std::ios::binary);
    if (!file)
        return false;
    file.write(reinterpret_cast<const char *>(data), size);
    return true;
}

// ==========================================================================
// 命令：x2mesh — .x → .dxmesh 转换
// ==========================================================================

static int CommandX2Mesh(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool x2mesh <input.x> <output.dxmesh>\n";
        return 1;
    }

    std::string inputPath = args[0];
    std::string outputPath = args[1];

    std::cout << "[x2mesh] Reading: " << inputPath << "\n";

    AssetTool::XFileParser parser;
    if (!parser.ParseFile(inputPath)) {
        std::cerr << "[x2mesh] Error: " << parser.GetError() << "\n";
        return 1;
    }

    const auto &meshes = parser.GetMeshes();
    if (meshes.empty()) {
        std::cerr << "[x2mesh] No meshes found in .x file\n";
        return 1;
    }

    std::cout << "[x2mesh] Found " << meshes.size() << " mesh(es)\n";

    for (size_t i = 0; i < meshes.size(); ++i) {
        const auto &mesh = meshes[i];
        std::string meshOutputPath = outputPath;

        // 多 mesh 时添加序号
        if (meshes.size() > 1) {
            auto p = fs::path(outputPath);
            std::string stem = p.stem().string();
            meshOutputPath = p.parent_path().string() + "/" + stem + "_" + std::to_string(i) + ".dxmesh";
        }

        std::cout << "[x2mesh]   Mesh " << i << ": " << mesh.VertexCount() << " verts, " << (mesh.indices.size() / 3)
                  << " faces, "
                  << "1 material\n";

        if (!mesh.WriteDxMesh(meshOutputPath)) {
            std::cerr << "[x2mesh]   Failed to write: " << meshOutputPath << "\n";
            return 1;
        }
        std::cout << "[x2mesh]   Written: " << meshOutputPath << "\n";
    }

    return 0;
}

// ==========================================================================
// 命令：x2scene — .x → scene.json（含内联材质）
// ==========================================================================

static int CommandX2Scene(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool x2scene <input.x> <output.scene.json>\n";
        return 1;
    }

    std::string inputPath = args[0];
    std::string outputPath = args[1];

    std::cout << "[x2scene] Reading: " << inputPath << "\n";

    AssetTool::XFileParser parser;
    if (!parser.ParseFile(inputPath)) {
        std::cerr << "[x2scene] Error: " << parser.GetError() << "\n";
        return 1;
    }

    const auto &meshes = parser.GetMeshes();
    if (meshes.empty()) {
        std::cerr << "[x2scene] No meshes found\n";
        return 1;
    }

    // 构建 scene.json
    nlohmann::json scene;
    scene["version"] = 1;

    scene["metadata"]["name"] = GetStem(inputPath);
    scene["metadata"]["description"] = "Converted from " + fs::path(inputPath).filename().string();

    // 依赖
    auto &deps = scene["dependencies"];
    auto &depMeshes = deps["meshes"] = nlohmann::json::object();
    auto &depTextures = deps["textures"] = nlohmann::json::object();

    // 材质
    auto &materials = scene["materials"] = nlohmann::json::object();

    // 实体
    auto &entities = scene["entities"] = nlohmann::json::array();

    int textureCounter = 0;

    for (size_t mi = 0; mi < meshes.size(); ++mi) {
        const auto &mesh = meshes[mi];
        std::string meshKey = GetStem(inputPath);
        if (meshes.size() > 1)
            meshKey += "_" + std::to_string(mi);

        // 依赖：mesh路径
        std::string meshFileName = meshKey + ".dxmesh";
        depMeshes[meshKey] = "Models/" + meshFileName;

        // 材质（单个材质）
        {
            const auto &xMat = mesh.material;
            std::string matKey = meshKey + "_mat0";

            // 嵌入材质描述
            auto matDesc = xMat.ToMaterialDesc();
            nlohmann::json jMat;
            jMat["shader"] = matDesc.shader;

            auto &jParams = jMat["params"];
            jParams["baseColor"] = {matDesc.params.baseColor[0], matDesc.params.baseColor[1],
                                    matDesc.params.baseColor[2], matDesc.params.baseColor[3]};
            jParams["metallic"] = matDesc.params.metallic;
            jParams["roughness"] = matDesc.params.roughness;
            jParams["ao"] = matDesc.params.ao;

            // 纹理引用
            if (!xMat.textureFilename.empty()) {
                auto &jTex = jMat["textures"];
                std::string texKey = meshKey + "_tex" + std::to_string(textureCounter++);

                // 提取纹理文件名
                std::string texPath = xMat.textureFilename;
                // 如果是绝对路径或者包含路径，提取文件名
                std::string texName = fs::path(texPath).filename().string();
                depTextures[texKey] = "Textures/" + texName;
                jTex["baseColor"] = texKey;
            }

            materials[matKey] = jMat;
        }

        // 实体
        nlohmann::json entity;
        entity["name"] = meshKey;

        auto &comp = entity["components"];
        comp["transform"]["position"] = {0, 0, 0};
        comp["transform"]["rotation"] = {0, 0, 0, 1};
        comp["transform"]["scale"] = {1, 1, 1};

        auto &meshComp = comp["mesh"];
        meshComp["geometry"] = meshKey;
        meshComp["materials"] = {meshKey + "_mat0"};

        entities.push_back(entity);
    }

    // 写入
    std::string jsonStr = scene.dump(2);
    if (!WriteFile(outputPath, jsonStr.data(), jsonStr.size())) {
        std::cerr << "[x2scene] Failed to write: " << outputPath << "\n";
        return 1;
    }

    std::cout << "[x2scene] Written: " << outputPath << "\n";
    std::cout << "[x2scene]   Meshes: " << meshes.size() << "\n";
    std::cout << "[x2scene]   Materials: " << materials.size() << "\n";

    return 0;
}

// ==========================================================================
// 命令：hod2json — .hod → JSON 骨架
// ==========================================================================

static int CommandHOD2JSON(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool hod2json <input.hod> <output.json>\n";
        return 1;
    }

    std::string inputPath = args[0];
    std::string outputPath = args[1];

    std::cout << "[hod2json] Reading: " << inputPath << "\n";

    AssetTool::HODParser parser;
    if (!parser.ParseFile(inputPath)) {
        std::cerr << "[hod2json] Error: " << parser.GetError() << "\n";
        return 1;
    }

    const auto &hod = parser.GetResult();
    std::cout << "[hod2json] Found " << hod.BoneCount() << " bones\n";

    if (!hod.WriteJSON(outputPath)) {
        std::cerr << "[hod2json] Failed to write: " << outputPath << "\n";
        return 1;
    }

    std::cout << "[hod2json] Written: " << outputPath << "\n";
    return 0;
}

// ==========================================================================
// 命令：hod2txt — .hod → 可读文本
// ==========================================================================

static int CommandHOD2Txt(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool hod2txt <input.hod> <output.txt>\n";
        return 1;
    }

    std::string inputPath = args[0];
    std::string outputPath = args[1];

    std::cout << "[hod2txt] Reading: " << inputPath << "\n";

    AssetTool::HODParser parser;
    if (!parser.ParseFile(inputPath)) {
        std::cerr << "[hod2txt] Error: " << parser.GetError() << "\n";
        return 1;
    }

    const auto &hod = parser.GetResult();

    if (!hod.WriteText(outputPath)) {
        std::cerr << "[hod2txt] Failed to write: " << outputPath << "\n";
        return 1;
    }

    std::cout << "[hod2txt] Written: " << outputPath << "\n";
    return 0;
}

// ==========================================================================
// 命令：mpd2txt — .mpd → 可读文本
// ==========================================================================

static int CommandMPD2Txt(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool mpd2txt <input.mpd> <output.txt> [asset_dir]\n"
                  << "       asset_dir: 可选，扫描该目录的 .x 文件过滤名字表\n";
        return 1;
    }

    std::string inputPath = args[0];
    std::string outputPath = args[1];

    AssetTool::MPDParser parser;
    if (!parser.ParseFile(inputPath)) {
        std::cerr << "[mpd2txt] Error: " << parser.GetError() << "\n";
        return 1;
    }

    auto mpd = parser.GetResult();

    // 自动扫描 MPD 所在目录的 .x 文件过滤名字表（也可以用 asset_dir 覆盖）
    fs::path mpdAbs = fs::absolute(inputPath);
    std::string assetDir = (args.size() >= 3) ? args[2] : mpdAbs.parent_path().string();
    std::vector<std::string> xFiles;
    if (fs::exists(assetDir)) {
        for (auto &entry : fs::directory_iterator(assetDir)) {
            if (entry.is_regular_file()) {
                std::string ext = entry.path().extension().string();
                if (ext.size() == 2) {
                    ext[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(ext[0])));
                    ext[1] = static_cast<char>(std::tolower(static_cast<unsigned char>(ext[1])));
                }
                if (ext == ".x")
                    xFiles.push_back(entry.path().filename().string());
            }
        }
        std::cout << "[mpd2txt] Found " << xFiles.size() << " .x files in: " << assetDir << "\n";
        if (!xFiles.empty())
            mpd.FilterByExistingFiles(xFiles);
    } else {
        std::cerr << "[mpd2txt] Warning: directory not found: " << assetDir << "\n";
    }

    if (!mpd.WriteText(outputPath)) {
        std::cerr << "[mpd2txt] Failed to write: " << outputPath << "\n";
        return 1;
    }

    std::cout << "[mpd2txt] Written: " << outputPath << " (" << mpd.TileCount() << " tiles, " << mpd.tileNames.size()
              << " tile names)\n";
    return 0;
}

// ==========================================================================
// 命令：mpd2x — .mpd → 拼接导出合并 .x 文件（供 DE 确认地图布局）
//
// 按权威结构解析 MPD（MPDSceneParser，社区编辑器 mpd.cs 对照），
// 对每个对象加载对应 piece 的 .x，用对象矩阵（列主序，平移列 = 世界坐标）
// 变换顶点，合并为一个 xof 0303txt .x 文件输出。
// ==========================================================================

static int CommandMPD2X(const std::vector<std::string> &args) {
    if (args.size() < 3) {
        std::cerr << "Usage: AssetTool mpd2x <input.mpd> <asset_dir> <output.x>\n"
                  << "       asset_dir: 包含 piece .x 文件的目录（如 map/City）\n"
                  << "       输出: 合并所有对象（矩阵变换后）的 xof 0303txt .x 文件\n";
        return 1;
    }
    std::string inputPath = args[0];
    std::string assetDir = args[1];
    std::string outputPath = args[2];

    AssetTool::MPDSceneParser parser;
    if (!parser.ParseFile(inputPath)) {
        std::cerr << "[mpd2x] Error: " << parser.GetError() << "\n";
        return 1;
    }
    const auto &scene = parser.GetResult();
    std::cout << "[mpd2x] pieces=" << scene.PieceCount() << " objects=" << scene.ObjectCount()
              << " grid=" << scene.gridX << "x" << scene.gridY << " unk=" << scene.unk << "\n";

    // 缓存 piece → 网格（文件名 → XFileMesh 列表），避免重复加载
    std::map<std::string, std::vector<AssetTool::XFileMesh>> meshCache;

    // 合并缓冲
    std::vector<float> outPos; // float3
    std::vector<float> outNrm; // float3（可选）
    std::vector<float> outUv;  // float2（可选）
    std::vector<uint32_t> outIdx;
    size_t vertBase = 0;
    size_t loadedPieces = 0, skipped = 0;

    for (const auto &obj : scene.objects) {
        if (obj.pieceID < 0 || obj.pieceID >= static_cast<int>(scene.pieces.size())) {
            skipped++;
            continue;
        }
        const std::string &name = scene.pieces[obj.pieceID].visualMesh;
        if (name.empty()) {
            skipped++;
            continue;
        }

        // 过滤出生点/物品放置标记（point_* / item）——非场景几何，不合并进输出 .x
        {
            std::string stem = fs::path(name).stem().string();
            std::string lower = stem;
            std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
            if (lower.rfind("point_", 0) == 0 || lower == "item") {
                skipped++;
                continue;
            }
        }

        // 加载 piece .x（带缓存；优先 XFileParser/assimp，弃用 XFileDirectReader——
        // DirectReader 会把模板定义区的 Mesh GUID 误当实例解析，顶点数据错乱）
        std::vector<AssetTool::XFileMesh> *meshes = nullptr;
        auto it = meshCache.find(name);
        if (it == meshCache.end()) {
            std::string xPath = (fs::path(assetDir) / name).string();
            std::vector<AssetTool::XFileMesh> parsed;
            AssetTool::XFileParser parser;
            if (parser.ParseFile(xPath) && !parser.GetMeshes().empty()) {
                parsed = parser.GetMeshes();
            }
            if (parsed.empty()) {
                std::cerr << "[mpd2x] 警告: 无法加载 " << name << "\n";
                skipped++;
                continue;
            }
            it = meshCache.emplace(name, std::move(parsed)).first;
            loadedPieces++;
        }
        meshes = &it->second;

        // 对象矩阵列主序变换：world = M · local，平移列 m[12..14] = (X,Y,Z)
        const float *m = obj.matrix;
        for (const auto &mesh : *meshes) {
            size_t vCount = mesh.VertexCount();
            for (size_t i = 0; i < vCount; ++i) {
                float lx = mesh.positions[i * 3 + 0];
                float ly = mesh.positions[i * 3 + 1];
                float lz = mesh.positions[i * 3 + 2];
                outPos.push_back(m[0] * lx + m[4] * ly + m[8] * lz + m[12]);
                outPos.push_back(m[1] * lx + m[5] * ly + m[9] * lz + m[13]);
                outPos.push_back(m[2] * lx + m[6] * ly + m[10] * lz + m[14]);
            }
            if (mesh.HasNormals()) {
                for (size_t i = 0; i < vCount; ++i) {
                    float nx = mesh.normals[i * 3 + 0], ny = mesh.normals[i * 3 + 1], nz = mesh.normals[i * 3 + 2];
                    outNrm.push_back(m[0] * nx + m[4] * ny + m[8] * nz);
                    outNrm.push_back(m[1] * nx + m[5] * ny + m[9] * nz);
                    outNrm.push_back(m[2] * nx + m[6] * ny + m[10] * nz);
                }
            }
            if (mesh.HasTexcoords())
                outUv.insert(outUv.end(), mesh.texcoords.begin(), mesh.texcoords.end());
            for (uint32_t idx : mesh.indices)
                outIdx.push_back(idx + static_cast<uint32_t>(vertBase));
            vertBase += vCount;
        }
    }

    std::cout << "[mpd2x] 加载 piece: " << loadedPieces << "，跳过: " << skipped << "，顶点: " << outPos.size() / 3
              << "，三角形: " << outIdx.size() / 3 << "\n";
    if (outIdx.empty()) {
        std::cerr << "[mpd2x] 无输出几何\n";
        return 1;
    }

    // 写出 xof 0303txt（合并单 Mesh；DE 确认几何布局用）
    std::ofstream out(outputPath);
    if (!out) {
        std::cerr << "[mpd2x] 无法写入: " << outputPath << "\n";
        return 1;
    }
    size_t numVerts = outPos.size() / 3;
    size_t numFaces = outIdx.size() / 3;
    out << "xof 0303txt 0032\n";
    out << "Header {\n  1;\n  0;\n  1;\n}\n";
    out << "Mesh {\n  " << numVerts << ";\n";
    for (size_t i = 0; i < numVerts; ++i) {
        out << "  " << outPos[i * 3] << ";" << outPos[i * 3 + 1] << ";" << outPos[i * 3 + 2] << ";"
            << (i + 1 < numVerts ? "," : ";") << "\n"; // 数组以 ; 结束（最后元素双分号）
    }
    out << "  " << numFaces << ";\n";
    for (size_t i = 0; i < numFaces; ++i) {
        out << "  3;" << outIdx[i * 3] << ";" << outIdx[i * 3 + 1] << ";" << outIdx[i * 3 + 2] << ";"
            << (i + 1 < numFaces ? "," : ";") << "\n";
    }
    out << "}\n";
    if (!outNrm.empty() && outNrm.size() == outPos.size()) {
        out << "MeshNormals {\n  " << numVerts << ";\n";
        for (size_t i = 0; i < numVerts; ++i) {
            out << "  " << outNrm[i * 3] << ";" << outNrm[i * 3 + 1] << ";" << outNrm[i * 3 + 2] << ";"
                << (i + 1 < numVerts ? "," : ";") << "\n";
        }
        out << "  " << numFaces << ";\n";
        for (size_t i = 0; i < numFaces; ++i) {
            out << "  3;" << outIdx[i * 3] << ";" << outIdx[i * 3 + 1] << ";" << outIdx[i * 3 + 2] << ";"
                << (i + 1 < numFaces ? "," : ";") << "\n";
        }
        out << "}\n";
    }
    out.close();
    std::cout << "[mpd2x] 已导出: " << outputPath << "\n";
    return 0;
}

// ==========================================================================
// 命令：spt2json — Script.spt → scene.json
// ==========================================================================

static int CommandSPT2JSON(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool spt2json <Script.spt> <scene.json>\n";
        return 1;
    }

    AssetTool::ScriptSPTParser parser;
    if (!parser.ParseFile(args[0])) {
        std::cerr << "[spt2json] Error: " << parser.GetError() << "\n";
        return 1;
    }

    const auto &scene = parser.GetResult();
    if (!scene.WriteJSON(args[1])) {
        std::cerr << "[spt2json] Failed to write: " << args[1] << "\n";
        return 1;
    }

    std::cout << "[spt2json] Written: " << args[1] << " (" << scene.mapTiles.size() << " tiles, "
              << scene.buildings.size() << " buildings)\n";
    return 0;
}

// ==========================================================================
// 命令：decrypt — XOR 解密文件
// ==========================================================================

static int CommandDecrypt(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool decrypt <input> <output> [key_hex]\n";
        std::cerr << "  default key: 0x0B7E7759 (PowerUp Kit)\n";
        return 1;
    }

    std::string inputPath = args[0];
    std::string outputPath = args[1];
    uint32_t key = 0x0B7E7759;

    if (args.size() >= 3) {
        key = static_cast<uint32_t>(std::stoul(args[2], nullptr, 16));
    }

    std::cout << "[decrypt] Reading: " << inputPath << "\n";
    std::cout << "[decrypt] Key: 0x" << std::hex << key << std::dec << "\n";

    std::vector<uint8_t> data;
    if (!ReadFile(inputPath, data)) {
        std::cerr << "[decrypt] Cannot read file\n";
        return 1;
    }

    AssetTool::XORCipher cipher(key);
    cipher.DecryptBuffer(data.data(), data.size());

    if (!WriteFile(outputPath, data.data(), data.size())) {
        std::cerr << "[decrypt] Failed to write: " << outputPath << "\n";
        return 1;
    }

    std::cout << "[decrypt] Written: " << outputPath << " (" << data.size() << " bytes)\n";
    return 0;
}

// ==========================================================================
// 命令：png2dds — 纹理 → DDS（DX10 头 + mip 链；不依赖 DirectXTex/Texconv）
//        png2dds-dir   批量转换目录（递归，保持相对结构）
//        png2dds-watch 监视目录：开发者丢入 png/jpg 自动转换为 dds
// ==========================================================================

/// 解析纹理转换开关（三个子命令共用）；非开关参数按顺序放进 outPaths
static AssetTool::TextureConvertOptions ParseTextureOptions(const std::vector<std::string> &args, size_t from,
                                                           std::vector<std::string> *outPaths) {
    AssetTool::TextureConvertOptions opt;
    for (size_t i = from; i < args.size(); ++i) {
        const std::string &a = args[i];
        if (a == "--no-mips") {
            opt.generateMips = false;
        } else if (a == "--mips") {
            opt.generateMips = true;
        } else if (a == "--srgb") {
            opt.srgb = AssetTool::TextureConvertOptions::SrgbMode::ForceSrgb;
        } else if (a == "--linear") {
            opt.srgb = AssetTool::TextureConvertOptions::SrgbMode::ForceLinear;
        } else if (a == "--auto-srgb") {
            opt.srgb = AssetTool::TextureConvertOptions::SrgbMode::Auto;
        } else if (a == "--flip-green") {
            opt.flipGreen = true;
        } else if (a == "--no-flip-green") {
            opt.flipGreen = false;
            opt.flipGreenAuto = false;
        } else if (a == "--pack-mr") {
            opt.packMetallicRoughness = true;
        } else if (outPaths) {
            outPaths->push_back(a);
        }
    }
    return opt;
}

static std::string ToLowerExt(std::string s) {
    for (auto &c : s)
        c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    return s;
}

static bool IsConvertibleTexture(const std::string &ext) {
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg";
}

static void PrintConvertResult(const std::string &outPath, const AssetTool::TextureConvertResult &r) {
    std::cout << "[png2dds] Written: " << outPath << " (" << r.width << "x" << r.height << ", mips=" << r.mipCount
              << (r.srgb ? ", sRGB" : ", linear") << ")\n";
}

static int CommandPNG2DDS(const std::vector<std::string> &args) {
    std::vector<std::string> paths;
    auto opt = ParseTextureOptions(args, 0, &paths);
    if (paths.size() < 2) {
        std::cerr << "Usage: AssetTool png2dds <input.png|jpg> <output.dds> [--mips|--no-mips] "
                     "[--srgb|--linear|--auto-srgb] [--flip-green] [--pack-mr]\n";
        return 1;
    }

    auto result = AssetTool::ConvertTextureToDDS(paths[0], paths[1], opt);
    if (!result.success) {
        std::cerr << "[png2dds] Error: " << result.error << "\n";
        return 1;
    }

    PrintConvertResult(paths[1], result);
    return 0;
}

static int CommandPNG2DDSDir(const std::vector<std::string> &args) {
    std::vector<std::string> paths;
    auto opt = ParseTextureOptions(args, 0, &paths);
    if (paths.size() < 2) {
        std::cerr << "Usage: AssetTool png2dds-dir <input_dir> <output_dir> [--mips|--no-mips] "
                     "[--srgb|--linear|--auto-srgb] [--flip-green] [--pack-mr]\n";
        return 1;
    }

    std::string err;
    const int count = AssetTool::BatchConvertTextures(paths[0], paths[1], opt, &err);
    std::cout << "[png2dds-dir] converted=" << count;
    if (!err.empty())
        std::cout << " lastError=" << err;
    std::cout << "\n";
    return count > 0 ? 0 : 1;
}

static int CommandPNG2DDSWatch(const std::vector<std::string> &args) {
    std::vector<std::string> paths;
    auto opt = ParseTextureOptions(args, 0, &paths);

    // --interval <ms>：从 paths 里摘出来（其它非开关项同样忽略）
    int intervalMs = 2000;
    std::vector<std::string> positional;
    for (size_t i = 0; i < paths.size(); ++i) {
        if (paths[i] == "--interval" && i + 1 < paths.size()) {
            intervalMs = std::atoi(paths[++i].c_str());
            if (intervalMs < 200)
                intervalMs = 200;
            continue;
        }
        positional.push_back(paths[i]);
    }
    if (positional.size() < 2) {
        std::cerr << "Usage: AssetTool png2dds-watch <input_dir> <output_dir> [--interval <ms>] "
                     "[--mips|--no-mips] [--srgb|--linear|--auto-srgb] [--flip-green] [--pack-mr]\n";
        return 1;
    }

    const std::string inDir = positional[0];
    const std::string outDir = positional[1];
    if (!std::filesystem::is_directory(inDir)) {
        std::cerr << "[png2dds-watch] Not a directory: " << inDir << "\n";
        return 1;
    }

    std::cout << "[png2dds-watch] watching " << inDir << " -> " << outDir << " (interval=" << intervalMs
              << " ms, Ctrl+C 退出)\n";
    std::cout.flush();

    std::map<std::string, std::filesystem::file_time_type> seen;
    for (;;) {
        int converted = 0;
        for (const auto &entry : std::filesystem::recursive_directory_iterator(inDir)) {
            if (!entry.is_regular_file())
                continue;
            if (!IsConvertibleTexture(ToLowerExt(entry.path().extension().string())))
                continue;

            const std::string key = entry.path().string();
            const auto stamp = std::filesystem::last_write_time(entry.path());
            auto it = seen.find(key);
            if (it != seen.end() && it->second == stamp)
                continue;

            auto rel = std::filesystem::relative(entry.path(), inDir);
            std::filesystem::path outPath = std::filesystem::path(outDir) / rel;
            outPath.replace_extension(".dds");

            auto r = AssetTool::ConvertTextureToDDS(key, outPath.string(), opt);
            if (r.success) {
                seen[key] = stamp;
                ++converted;
                std::cout << "[png2dds-watch] " << rel.string() << " → " << outPath.filename().string() << " ("
                          << r.width << "x" << r.height << ", mips=" << r.mipCount << (r.srgb ? ", sRGB" : ", linear")
                          << ")\n";
            } else {
                std::cerr << "[png2dds-watch] Error: " << key << " — " << r.error << "\n";
            }
        }
        if (converted > 0)
            std::cout.flush();
        std::this_thread::sleep_for(std::chrono::milliseconds(intervalMs));
    }
}

// ==========================================================================
// 命令：dds-srgb — 纯头部补丁：把颜色贴图标成 _SRGB（零重压缩、零质量损失）
//
//   AssetTool dds-srgb <file|dir> [--dry-run] [--include-all] [--revert]
//
// 背景：旧管线"贴图当线性 + 输出不编码"互相抵消（实测偏差 0.0%），
//       HDR + 输出 sRGB 编码之后抵消被打破，只剩"贴图偏亮约 2×、暗部被抬平"。
//       色彩空间应由 **DDS 格式**携带（D1 方案）：引擎 SRV 直接继承资源格式，无运行时转换。
//
// 做的事（都不触碰压缩数据）：
//   1) fourCC DXT1/DXT5      → 重写为 DX10 头 + BC1/BC3_UNORM_SRGB（数据整体后移 20B）
//   2) 已有 DX10 头的 UNORM  → 只改 dxgiFormat（同族 _SRGB）
//   3) mask RGB32（通道序匹配）→ 重写为 DX10 头 + R8G8B8A8/B8G8R8A8_UNORM_SRGB
//   4) dwMipMapCount == 0    → 按实际数据量反推真实层数（引擎把 0 当"完整链"→ 加载失败）
//
// 默认排除数据贴图（文件名含 _normal/_nrm/_mr/_ao/_occ/_disp/_height/_spec/_mask），
// 这些必须保持线性；--include-all 可强制处理。
// ==========================================================================

namespace {

constexpr uint32_t kDdsFourCCDx10 = 0x30315844u; // 'DX10'

bool NameLooksLikeDataTexture(const std::string &name) {
    std::string n;
    n.reserve(name.size());
    for (char c : name)
        n.push_back(static_cast<char>(::tolower(static_cast<unsigned char>(c))));
    static const char *kTags[] = {"_normal", "_nrm", "_mr", "_ao",  "_occ",
                                  "_disp",   "_height", "_spec", "_mask"};
    for (const char *tag : kTags) {
        if (n.find(tag) != std::string::npos)
            return true;
    }
    return false;
}

bool DdsIsSrgbFormat(uint32_t f) {
    return f == 29 || f == 91 || f == 72 || f == 75 || f == 78 || f == 99;
}

/// UNORM → 同族 _SRGB；返回 0xFFFFFFFF 表示该格式没有 sRGB 变体
uint32_t DdsToSrgbFormat(uint32_t f) {
    switch (f) {
    case 28: // R8G8B8A8_UNORM
        return 29;
    case 87: // B8G8R8A8_UNORM
        return 91;
    case 71: // BC1_UNORM
        return 72;
    case 74: // BC2_UNORM
        return 75;
    case 77: // BC3_UNORM
        return 78;
    case 98: // BC7_UNORM
        return 99;
    default:
        return 0xFFFFFFFFu;
    }
}

/// _SRGB → UNORM（--revert）
uint32_t DdsToLinearFormat(uint32_t f) {
    switch (f) {
    case 29:
        return 28;
    case 91:
        return 87;
    case 72:
        return 71;
    case 75:
        return 74;
    case 78:
        return 77;
    case 99:
        return 98;
    default:
        return 0xFFFFFFFFu;
    }
}

/// BC 系每 4×4 块字节数；非 BC 返回 0
uint32_t DdsBcBlockBytes(uint32_t f) {
    switch (f) {
    case 71: // BC1
    case 72: // BC1_SRGB
    case 80: // BC4
    case 81:
        return 8;
    case 74: // BC2
    case 75:
    case 77: // BC3
    case 78:
    case 83: // BC5
    case 84:
    case 95: // BC6H
    case 96:
    case 98: // BC7
    case 99:
        return 16;
    default:
        return 0;
    }
}

size_t DdsMipBytes(uint32_t w, uint32_t h, uint32_t blockBytes) {
    const uint32_t cw = w ? w : 1;
    const uint32_t ch = h ? h : 1;
    if (blockBytes) {
        const size_t bw = (cw + 3) / 4;
        const size_t bh = (ch + 3) / 4;
        return bw * bh * blockBytes;
    }
    return static_cast<size_t>(cw) * static_cast<size_t>(ch) * 4u;
}

/// 在给定数据量下能容纳多少层 mip（从第 0 层算起）
uint32_t DdsInferMipCount(uint32_t w, uint32_t h, uint32_t blockBytes, size_t dataBytes) {
    uint32_t cw = w ? w : 1, ch = h ? h : 1;
    size_t consumed = 0;
    uint32_t count = 0;
    for (;;) {
        const size_t need = DdsMipBytes(cw, ch, blockBytes);
        if (consumed + need > dataBytes)
            break;
        consumed += need;
        ++count;
        if (cw == 1 && ch == 1)
            break;
        cw = cw > 1 ? cw >> 1 : 1;
        ch = ch > 1 ? ch >> 1 : 1;
    }
    return count ? count : 1;
}

struct DdsPatchOutcome {
    bool changed = false;
    std::string note;
};

DdsPatchOutcome PatchOneDds(const std::filesystem::path &file, bool revert, bool dryRun) {
    DdsPatchOutcome out;

    std::ifstream in(file, std::ios::binary);
    if (!in) {
        out.note = "打开失败";
        return out;
    }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    if (bytes.size() < 128 || std::memcmp(bytes.data(), "DDS ", 4) != 0) {
        out.note = "不是 DDS";
        return out;
    }

    auto rd32 = [&](size_t off) {
        uint32_t v = 0;
        std::memcpy(&v, bytes.data() + off, 4);
        return v;
    };
    auto wr32 = [&](size_t off, uint32_t v) { std::memcpy(bytes.data() + off, &v, 4); };

    const uint32_t w = rd32(16);
    const uint32_t h = rd32(12);
    const uint32_t mipCount = rd32(28);
    const uint32_t pfFlags = rd32(80);
    const uint32_t fourCC = rd32(84);
    const uint32_t rgbBits = rd32(88);
    const uint32_t caps2 = rd32(112);
    const bool hasDx10 = (fourCC == kDdsFourCCDx10);
    const size_t dataOffset = hasDx10 ? 148 : 128;

    uint32_t curFormat = hasDx10 ? rd32(128) : 0; // 非 DX10 时未知（下面按 fourCC/掩码判定）
    uint32_t blockBytes = hasDx10 ? DdsBcBlockBytes(curFormat) : 0;
    if (!hasDx10) {
        if (fourCC == 0x31545844u) // 'DXT1'
            blockBytes = 8;
        else if (fourCC == 0x35545844u) // 'DXT5'
            blockBytes = 16;
        else if (fourCC == 0x31495441u || fourCC == 0x55344342u) // 'ATI1' / 'BC4U'
            blockBytes = 8;
        else if (fourCC == 0x32495441u || fourCC == 0x55354342u) // 'ATI2' / 'BC5U'
            blockBytes = 16;
    }

    bool dirty = false;

    // ── (4) 先修 mip 数：引擎把 dwMipMapCount==0 当"完整链"解析，数据不足会直接加载失败 ──
    if (mipCount == 0 && bytes.size() > dataOffset) {
        const uint32_t inferred = DdsInferMipCount(w, h, blockBytes, bytes.size() - dataOffset);
        wr32(28, inferred);
        wr32(8, rd32(8) | 0x00020000u); // DDSD_MIPMAPCOUNT
        dirty = true;
        out.note += "修 mips→" + std::to_string(inferred) + " ";
    }

    // ── (1)(2)(3) 格式改成 sRGB ──
    if (hasDx10) {
        // 规范化 DX10 头：mask 系文件被改写成 DX10 后，ddspf 必须标 FOURCC 并清掉 RGB 掩码，
        // 否则加载器仍按掩码走 → 读成线性 UNORM，sRGB 标记等于白写。
        if ((pfFlags & 0x4u) == 0) {
            wr32(80, 0x4u); // DDPF_FOURCC
            wr32(88, 0);    // dwRGBBitCount
            wr32(92, 0);
            wr32(96, 0);
            wr32(100, 0);
            wr32(104, 0);
            dirty = true;
            out.note += "规范化 DX10 标志 ";
        }
        if (DdsIsSrgbFormat(curFormat) && !revert) {
            out.note += "已经是 sRGB，跳过";
        } else {
            const uint32_t target = revert ? DdsToLinearFormat(curFormat) : DdsToSrgbFormat(curFormat);
            if (target == 0xFFFFFFFFu) {
                out.note += revert ? "已经是线性格式" : "该格式无 sRGB 变体（数据贴图？）";
            } else {
                wr32(128, target);
                dirty = true;
                out.note += "dxgi " + std::to_string(curFormat) + "→" + std::to_string(target) + " ";
            }
        }
    } else if (fourCC == 0x31545844u || fourCC == 0x35545844u) { // DXT1 / DXT5
        if (revert) {
            out.note += "fourCC 格式本就是线性";
        } else {
            const uint32_t dxgi = (fourCC == 0x31545844u) ? 72u /*BC1_SRGB*/ : 78u /*BC3_SRGB*/;
            const bool isCube = (caps2 & 0x00000200u) != 0;
            // 数据整体后移 20B，腾出 DX10 头
            bytes.resize(bytes.size() + 20);
            std::memmove(bytes.data() + 148, bytes.data() + 128, bytes.size() - 148);
            wr32(84, kDdsFourCCDx10);
            wr32(128, dxgi);
            wr32(132, 3);                       // D3D12_RESOURCE_DIMENSION_TEXTURE2D
            wr32(136, isCube ? 0x4u : 0u);      // DDS_RESOURCE_MISC_TEXTURECUBE
            wr32(140, isCube ? 6u : 1u);        // arraySize
            wr32(144, 0);                       // miscFlags2
            dirty = true;
            out.note += std::string("fourCC→DX10 + ") + (dxgi == 72u ? "BC1_UNORM_SRGB" : "BC3_UNORM_SRGB") + " ";
        }
    } else if (!hasDx10 && (pfFlags & 0x4u) == 0 && rgbBits == 32) {
        // mask RGB32：仅在通道序可判定时改写，否则跳过（避免颜色错位）
        if (revert) {
            out.note += "mask 格式本就是线性";
        } else {
            const uint32_t mr = rd32(92), mg = rd32(96), mb = rd32(100), ma = rd32(104);
            uint32_t dxgi = 0xFFFFFFFFu;
            if (mr == 0x000000FFu && mg == 0x0000FF00u && mb == 0x00FF0000u)
                dxgi = 29u; // R8G8B8A8_UNORM_SRGB
            else if (mr == 0x00FF0000u && mg == 0x0000FF00u && mb == 0x000000FFu)
                dxgi = 91u; // B8G8R8A8_UNORM_SRGB
            if (dxgi == 0xFFFFFFFFu) {
                out.note += "mask 通道序无法判定，跳过";
            } else {
                const bool isCube = (caps2 & 0x00000200u) != 0;
                bytes.resize(bytes.size() + 20);
                std::memmove(bytes.data() + 148, bytes.data() + 128, bytes.size() - 148);
                // ddspf 改成 FOURCC + 清掩码（否则加载器仍按掩码解析，sRGB 标记失效）
                wr32(80, 0x4u); // DDPF_FOURCC
                wr32(84, kDdsFourCCDx10);
                wr32(88, 0);
                wr32(92, 0);
                wr32(96, 0);
                wr32(100, 0);
                wr32(104, 0);
                wr32(128, dxgi);
                wr32(132, 3);
                wr32(136, isCube ? 0x4u : 0u);
                wr32(140, isCube ? 6u : 1u);
                wr32(144, 0);
                dirty = true;
                out.note += dxgi == 29u ? "mask→RGBA8_SRGB " : "mask→BGRA8_SRGB ";
            }
        }
    } else {
        out.note += "未识别的格式，跳过";
    }

    if (!dirty)
        return out;

    out.changed = true;
    if (!dryRun) {
        std::ofstream outFile(file, std::ios::binary | std::ios::trunc);
        if (!outFile) {
            out.changed = false;
            out.note = "写入失败";
            return out;
        }
        outFile.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    return out;
}

} // namespace

static int CommandDDSSrgb(const std::vector<std::string> &args) {
    bool dryRun = false;
    bool includeAll = false;
    bool revert = false;
    std::string target;

    for (const auto &a : args) {
        if (a == "--dry-run")
            dryRun = true;
        else if (a == "--include-all")
            includeAll = true;
        else if (a == "--revert")
            revert = true;
        else if (target.empty())
            target = a;
        else
            std::cerr << "[dds-srgb] 忽略多余参数: " << a << "\n";
    }

    if (target.empty()) {
        std::cerr << "Usage: AssetTool dds-srgb <file|dir> [--dry-run] [--include-all] [--revert]\n";
        return 1;
    }
    if (!std::filesystem::exists(target)) {
        std::cerr << "[dds-srgb] 路径不存在: " << target << "\n";
        return 1;
    }

    std::vector<std::filesystem::path> files;
    if (std::filesystem::is_directory(target)) {
        for (const auto &entry : std::filesystem::recursive_directory_iterator(target)) {
            if (entry.is_regular_file() && entry.path().extension() == ".dds")
                files.push_back(entry.path());
        }
    } else {
        files.push_back(target);
    }

    int changed = 0, skipped = 0, failed = 0;
    for (const auto &f : files) {
        const std::string name = f.filename().string();
        if (!includeAll && NameLooksLikeDataTexture(name)) {
            ++skipped;
            continue;
        }
        auto outcome = PatchOneDds(f, revert, dryRun);
        if (outcome.changed) {
            ++changed;
            std::cout << "[dds-srgb] " << (dryRun ? "(dry-run) " : "") << name << " : " << outcome.note << "\n";
        } else if (outcome.note.find("失败") != std::string::npos || outcome.note.find("不是 DDS") != std::string::npos) {
            ++failed;
            std::cerr << "[dds-srgb] " << name << " : " << outcome.note << "\n";
        } else {
            ++skipped;
            std::cout << "[dds-srgb] " << name << " : skip（" << outcome.note << "）\n";
        }
    }

    std::cout << "[dds-srgb] 完成: changed=" << changed << " skipped=" << skipped << " failed=" << failed
              << (dryRun ? "（dry-run，未写盘）" : "") << "\n";
    return failed == 0 ? 0 : 1;
}

// ==========================================================================
// 命令：ddsdecrypt — XOR 解密 DDS 纹理
// ==========================================================================

static int CommandDDSDecrypt(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool ddsdecrypt <input.dds> <output.dds> [key_hex]\n";
        return 1;
    }

    uint32_t key = 0x0B7E7759;
    if (args.size() >= 3) {
        key = static_cast<uint32_t>(std::stoul(args[2], nullptr, 16));
    }

    std::cout << "[ddsdecrypt] Reading: " << args[0] << "\n";

    // 使用 DecryptOrCopyDDS 自动检测已解密文件
    auto result = AssetTool::DecryptOrCopyDDS(args[0], args[1], key);
    if (!result.success) {
        std::cerr << "[ddsdecrypt] Error: " << result.error << "\n";
        return 1;
    }

    std::cout << "[ddsdecrypt] Written: " << args[1] << "\n";
    return 0;
}

// ==========================================================================
// 命令：batch — 批量处理目录
// ==========================================================================

static int CommandBatch(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool batch <input_dir> <output_dir>\n";
        return 1;
    }

    std::string inputDir = args[0];
    std::string outputDir = args[1];

    if (!fs::is_directory(inputDir)) {
        std::cerr << "[batch] Input is not a directory: " << inputDir << "\n";
        return 1;
    }

    fs::create_directories(outputDir);

    int totalFiles = 0, successCount = 0, errorCount = 0;

    for (const auto &entry : fs::recursive_directory_iterator(inputDir)) {
        if (!entry.is_regular_file())
            continue;

        std::string path = entry.path().string();
        std::string ext = GetExtension(path);
        std::string stem = GetStem(path);
        std::string relPath = fs::relative(entry.path(), inputDir).string();

        std::cout << "[batch] (" << (totalFiles + 1) << ") " << relPath << "\n";

        if (ext == ".x") {
            // .x → .dxmesh + scene.json
            AssetTool::XFileParser parser;
            if (!parser.ParseFile(path)) {
                std::cerr << "[batch]   Error parsing .x: " << parser.GetError() << "\n";
                errorCount++;
                totalFiles++;
                continue;
            }

            const auto &meshes = parser.GetMeshes();
            for (size_t mi = 0; mi < meshes.size(); ++mi) {
                std::string meshName = stem;
                if (meshes.size() > 1)
                    meshName += "_" + std::to_string(mi);

                std::string dxmeshPath = outputDir + "/" + meshName + ".dxmesh";
                if (meshes[mi].WriteDxMesh(dxmeshPath)) {
                    std::cout << "[batch]   → " << meshName << ".dxmesh\n";
                }
            }

            // 生成 scene.json
            // (简化处理：只输出第一个 mesh 的信息)
            // 完整的 scene.json 生成在独立命令中处理
            successCount++;

        } else if (ext == ".hod") {
            // .hod → JSON + txt
            AssetTool::HODParser parser;
            if (!parser.ParseFile(path)) {
                std::cerr << "[batch]   Error parsing .hod: " << parser.GetError() << "\n";
                errorCount++;
                totalFiles++;
                continue;
            }

            const auto &hod = parser.GetResult();
            hod.WriteJSON(outputDir + "/" + stem + ".hod.json");
            hod.WriteText(outputDir + "/" + stem + ".hod.txt");
            std::cout << "[batch]   → " << stem << ".hod.json, .hod.txt (" << hod.BoneCount() << " bones)\n";
            successCount++;

        } else if (ext == ".mpd") {
            // .mpd → 解析输出 txt
            AssetTool::MPDParser parser;
            if (!parser.ParseFile(path)) {
                std::cerr << "[batch]   Error parsing .mpd: " << parser.GetError() << "\n";
                errorCount++;
                totalFiles++;
                continue;
            }

            const auto &mpd = parser.GetResult();
            mpd.WriteText(outputDir + "/" + stem + ".mpd.txt");
            std::cout << "[batch]   → " << stem << ".mpd.txt (" << mpd.TileCount() << " tiles)\n";
            successCount++;

        } else if (ext == ".ani" || ext == ".sdt") {
            // 解密并输出
            std::vector<uint8_t> data;
            if (!ReadFile(path, data)) {
                std::cerr << "[batch]   Cannot read\n";
                errorCount++;
                totalFiles++;
                continue;
            }

            AssetTool::XORCipher cipher(0x0B7E7759);
            cipher.DecryptBuffer(data.data(), data.size());

            std::string outPath = outputDir + "/" + stem + ext + ".decrypted";
            WriteFile(outPath, data.data(), data.size());
            std::cout << "[batch]   → " << stem << ext << ".decrypted\n";
            successCount++;

        } else if (ext == ".dds") {
            // XOR 解密 DDS（而非直接拷贝）
            auto r = AssetTool::DecryptOrCopyDDS(path, outputDir + "/" + relPath);
            if (r.success) {
                std::cout << "[batch]   → " << relPath << " (decrypted)\n";
                successCount++;
            } else {
                std::cerr << "[batch]   DDS decrypt failed: " << r.error << "\n";
                errorCount++;
            }

        } else if (ext == ".png" || ext == ".bmp") {
            // PNG/BMP → DDS 转换
            std::string ddsRel = fs::path(relPath).stem().string() + ".dds";
            auto r = AssetTool::ConvertPNGToDDS(path, outputDir + "/" + ddsRel);
            if (r.success) {
                std::cout << "[batch]   → " << ddsRel << "\n";
                successCount++;
            } else {
                std::cerr << "[batch]   Convert failed: " << r.error << "\n";
                errorCount++;
            }
        }

        totalFiles++;
    }

    std::cout << "\n[batch] Done: " << totalFiles << " files, " << successCount << " success, " << errorCount
              << " errors\n";
    return errorCount > 0 ? 1 : 0;
}

// ==========================================================================
// 地图扫描结果
// ==========================================================================
struct MapScanResult {
    std::string inputDir;
    std::string mapName;
    std::vector<std::string> xFiles;
    std::string sptPath;
    std::string mpdPath;
};

/// 扫描地图目录，校验 SPT 和 MPD 必须同时存在
/// 成功返回 true 并填充 result；失败返回 false 并输出错误信息
static bool ScanMapDirectory(const std::string &inputDir, MapScanResult &result) {
    result = MapScanResult{};
    result.inputDir = inputDir;
    result.mapName = fs::path(inputDir).filename().string();

    if (!fs::is_directory(inputDir)) {
        std::cerr << "[scan] Input is not a directory: " << inputDir << "\n";
        return false;
    }

    for (const auto &entry : fs::recursive_directory_iterator(inputDir)) {
        if (!entry.is_regular_file())
            continue;
        std::string path = entry.path().string();
        std::string filename = entry.path().filename().string();
        std::string ext = GetExtension(path);

        if (ext == ".x") {
            result.xFiles.push_back(path);
        } else if (filename == "Script.spt") {
            result.sptPath = path;
        } else if (ext == ".mpd") {
            result.mpdPath = path;
        }
    }

    std::cout << "[scan] " << result.mapName << ": " << result.xFiles.size() << " .x files";
    if (!result.sptPath.empty())
        std::cout << ", SPT found";
    if (!result.mpdPath.empty())
        std::cout << ", MPD found";
    std::cout << "\n";

    // 必须有 SPT，否则场景数据不完整；MPD 已弃用，不做要求
    if (result.sptPath.empty()) {
        std::cerr << "[scan] ERROR: Script.spt is required.\n";
        return false;
    }
    if (result.mpdPath.empty()) {
        std::cout << "[scan]   MPD: not found (MPD parsing deprecated, will sample from SPT)\n";
    }

    return true;
}

// ==========================================================================
// 地图场景管线：基于扫描结果生成完整 scene.json
// 输入：扫描结果（至少含 SPT 路径），输出目录
// 输出：{output}/{mapName}.scene.json + Meshes/ + Materials/ + Textures/
// ==========================================================================

static int BuildMapScene(const MapScanResult &scan, const std::string &outDir) {
    // scan 已由外部扫描校验通过，不再内部调 ScanMapDirectory
    std::string inputDir = scan.inputDir;
    std::string mapName = scan.mapName;
    std::string sptPath = scan.sptPath;
    std::string mpdPath = scan.mpdPath;
    const auto &xFiles = scan.xFiles;

    fs::create_directories(outDir);
    fs::path meshesDir = fs::path(outDir) / "Meshes";
    fs::path matsDir = fs::path(outDir) / "Materials";
    fs::path texDir = fs::path(outDir) / "Textures";
    fs::create_directories(meshesDir);
    fs::create_directories(matsDir);
    fs::create_directories(texDir);

    // 1. 解析 SPT（天空、光照、水面、建筑）
    AssetTool::SceneData sceneData;
    {
        AssetTool::ScriptSPTParser sptParser;
        if (!sptParser.ParseFile(sptPath)) {
            std::cerr << "[map] ERROR: SPT parse failed: " << sptParser.GetError() << "\n";
            return 1;
        }
        sceneData = sptParser.GetResult();
        std::cout << "[map]   SPT: " << sceneData.buildings.size() << " buildings, " << sceneData.mapTiles.size()
                  << " tile mappings\n";
    }

    // 3. 解析 MPD（瓦片名称、坐标）— MPD 已弃用，仅做参考，不阻塞流程
    AssetTool::MPDData mpdData;
    if (!mpdPath.empty()) {
        AssetTool::MPDParser mpdParser;
        if (mpdParser.ParseFile(mpdPath)) {
            mpdData = mpdParser.GetResult();
            std::cout << "[map]   MPD: " << mpdData.TileCount() << " tiles, " << mpdData.tileNames.size()
                      << " tile names (reference only)\n";
        } else {
            std::cout << "[map]   MPD: parse failed (" << mpdParser.GetError() << ") — will sample from SPT\n";
        }
    } else {
        std::cout << "[map]   MPD: not found — will sample from SPT\n";
    }

    // ---- 4. 转换所有 .x → .dxmesh + 提取材质 ----
    struct MeshRef {
        std::string stem;
        std::string matKey;
    };
    std::map<std::string, std::vector<MeshRef>> xMeshMap; // 原始 .x 路径 → meshes
    nlohmann::json allMaterials = nlohmann::json::object();
    nlohmann::json allMeshDeps = nlohmann::json::object();
    nlohmann::json texDeps = nlohmann::json::object();
    int matCount = 0, xSuccess = 0, xErrors = 0;

    // 纹理处理辅助：在同一目录下查找纹理并转换
    auto processTexture = [&](const std::string &texFile, const fs::path &xDir) -> std::string {
        if (texFile.empty())
            return {};
        fs::path texPath = xDir / texFile;
        if (!fs::exists(texPath)) {
            // 尝试仅文件名（可能 xDir 搜索不到）
            texPath = fs::path(inputDir) / fs::path(texFile).filename();
            if (!fs::exists(texPath))
                return {};
        }
        std::string texExt = texPath.extension().string();
        std::transform(texExt.begin(), texExt.end(), texExt.begin(), ::tolower);
        std::string stem = texPath.stem().string();
        std::string ddsName = stem + ".dds";
        fs::path ddsOut = texDir / ddsName;

        if (fs::exists(ddsOut)) {
            // 已转换过，直接返回 key
            return stem;
        }

        if (texExt == ".dds") {
            auto r = AssetTool::DecryptOrCopyDDS(texPath.string(), ddsOut.string());
            if (r.success) {
                std::cout << "[map]     texture: " << ddsName << " (decrypted)\n";
                return stem;
            }
        } else if (texExt == ".png" || texExt == ".bmp") {
            auto r = AssetTool::ConvertPNGToDDS(texPath.string(), ddsOut.string());
            if (r.success) {
                std::cout << "[map]     texture: " << ddsName << "\n";
                return stem;
            }
        }
        return {};
    };

    for (const auto &xPath : xFiles) {
        fs::path xDir = fs::path(xPath).parent_path();
        std::string xname = fs::path(xPath).filename().string();

        AssetTool::XFileParser parser;
        if (!parser.ParseFile(xPath)) {
            std::cerr << "[map]   ERROR: " << xname << " — " << parser.GetError() << "\n";
            xErrors++;
            continue;
        }

        const auto &meshes = parser.GetMeshes();
        std::string stem = fs::path(xname).stem().string();
        std::vector<MeshRef> refs;

        for (size_t mi = 0; mi < meshes.size(); ++mi) {
            const auto &mesh = meshes[mi];
            std::string ms = stem;
            if (meshes.size() > 1)
                ms += "_" + std::to_string(mi);

            // 写出 .dxmesh
            mesh.WriteDxMesh((meshesDir / (ms + ".dxmesh")).string());

            // 材质
            auto matDesc = mesh.material.ToMaterialDesc();
            std::string mk = ms + "_mat0";

            nlohmann::json jm;
            jm["shader"] = matDesc.shader;
            jm["params"]["baseColor"] = {matDesc.params.baseColor[0], matDesc.params.baseColor[1],
                                         matDesc.params.baseColor[2], matDesc.params.baseColor[3]};
            jm["params"]["metallic"] = matDesc.params.metallic;
            jm["params"]["roughness"] = matDesc.params.roughness;
            jm["params"]["ao"] = matDesc.params.ao;

            // 纹理
            std::string texRef = processTexture(mesh.material.textureFilename, xDir);
            if (!texRef.empty()) {
                jm["textures"]["baseColor"] = texRef;
                texDeps[texRef] = "Textures/" + texRef + ".dds";
            }

            // 写独立 .mat 文件
            std::ofstream matFile((matsDir / (mk + ".mat")).string());
            if (matFile)
                matFile << jm.dump(2);

            // 收集
            allMaterials[mk] = jm;
            allMeshDeps[ms] = "Meshes/" + ms + ".dxmesh";
            refs.push_back({ms, mk});
            matCount++;
        }

        xMeshMap[xname] = refs;
        xSuccess++;
    }

    std::cout << "[map]   Converted: " << xSuccess << " .x files, " << matCount << " materials, " << texDeps.size()
              << " textures\n";

    // ---- 5. 构建 scene.json ----
    nlohmann::json scene;
    scene["$schema"] = "../../Schemas/scene.schema.json";
    scene["version"] = 1;
    scene["metadata"]["name"] = mapName;
    scene["metadata"]["description"] = "Converted from " + mapName;
    scene["baseURL"] = "Content/" + mapName;

    // 环境光照
    scene["environment"]["ambientLight"] = {sceneData.lightR / 255.0f * 0.4f, sceneData.lightG / 255.0f * 0.4f,
                                            sceneData.lightB / 255.0f * 0.4f, 1.0f};

    // 依赖
    if (!allMeshDeps.empty())
        scene["dependencies"]["meshes"] = allMeshDeps;
    if (!texDeps.empty())
        scene["dependencies"]["textures"] = texDeps;

    // 材质
    scene["materials"] = allMaterials;

    // 实体
    auto &entities = scene["entities"] = nlohmann::json::array();
    int entityIdx = 0;

    auto addEntity = [&](const std::string &name, float px, float py, float pz, const std::string &meshKey,
                         const std::string &matKey, bool isTransparent, bool isSkybox) {
        nlohmann::json e;
        e["name"] = name;
        auto &c = e["components"];
        c["transform"]["position"] = {px, py, pz};
        c["transform"]["rotation"] = {0, 0, 0, 1};
        c["transform"]["scale"] = {1, 1, 1};
        c["mesh"]["geometry"] = meshKey;
        c["mesh"]["materials"] = {matKey};
        if (isSkybox) {
            c["skybox"] = nullptr;
            c["transparent"] = nullptr;
        } else if (isTransparent) {
            c["transparent"] = nullptr;
        } else {
            c["opaque"] = nullptr;
        }
        entities.push_back(e);
        entityIdx++;
    };

    // 辅助：从 .x 文件名找 xMeshMap 中的第一个 mesh ref
    auto findFirstRef = [&](const std::string &xfilename) -> MeshRef {
        auto it = xMeshMap.find(xfilename);
        if (it != xMeshMap.end() && !it->second.empty())
            return it->second[0];
        // 尝试匹配 stem（不带扩展名）
        std::string stem = fs::path(xfilename).stem().string();
        for (const auto &[xf, refs] : xMeshMap) {
            if (fs::path(xf).stem().string() == stem && !refs.empty())
                return refs[0];
        }
        // 前缀匹配：MPD tile stem 是 mesh key 前缀（如 "map00" 匹配 "map00_0"）
        for (const auto &[xf, refs] : xMeshMap) {
            std::string xstem = fs::path(xf).stem().string();
            if (xstem.size() > stem.size() && xstem.substr(0, stem.size()) == stem && xstem[stem.size()] == '_' &&
                !refs.empty())
                return refs[0];
        }
        return {};
    };

    // A) MPD 瓦片实体（直接使用 MPD 坐标数据）
    int mpdEntityCount = 0;
    if (!mpdData.tiles.empty()) {
        for (size_t i = 0; i < mpdData.tiles.size(); ++i) {
            const auto &t = mpdData.tiles[i];
            if (t.name.empty())
                continue; // 跳过无名字的条目
            std::string xname = t.name;
            if (!xname.ends_with(".x"))
                xname += ".x";
            // 如果 name 是纯数字（索引编号），尝试用 name table 还原文件名
            auto ref = findFirstRef(xname);
            if (ref.stem.empty() && t.tileIndex < mpdData.tileNames.size()) {
                std::string altName = mpdData.tileNames[t.tileIndex];
                ref = findFirstRef(altName);
            }
            if (ref.stem.empty())
                continue;
            addEntity(t.name, t.posX, 0, t.posZ, ref.stem, ref.matKey, false, false);
            mpdEntityCount++;
        }
        if (mpdEntityCount > 0)
            std::cout << "[map]   Entities (MPD tiles): " << mpdEntityCount << "\n";
    }

    // B) SPT 瓦片采样模拟 — 仅当 MPD 无数据时作为降级方案
    if (!sceneData.mapTiles.empty() && mpdEntityCount == 0) {
        // 从建筑坐标估算地图范围
        float mapMinX = -500.0f, mapMaxX = 500.0f;
        float mapMinZ = -500.0f, mapMaxZ = 500.0f;
        if (!sceneData.buildings.empty()) {
            mapMinX = mapMaxX = sceneData.buildings[0].posX;
            mapMinZ = mapMaxZ = sceneData.buildings[0].posZ;
            for (const auto &b : sceneData.buildings) {
                if (b.posX < mapMinX)
                    mapMinX = b.posX;
                if (b.posX > mapMaxX)
                    mapMaxX = b.posX;
                if (b.posZ < mapMinZ)
                    mapMinZ = b.posZ;
                if (b.posZ > mapMaxZ)
                    mapMaxZ = b.posZ;
            }
            // 向外扩展 20% 作为瓦片区缓冲
            float ex = (mapMaxX - mapMinX) * 0.2f;
            float ez = (mapMaxZ - mapMinZ) * 0.2f;
            if (ex < 50.0f)
                ex = 50.0f;
            if (ez < 50.0f)
                ez = 50.0f;
            mapMinX -= ex;
            mapMaxX += ex;
            mapMinZ -= ez;
            mapMaxZ += ez;
        }

        float tileSize = 20.0f;
        int gridCols = std::max(1, static_cast<int>((mapMaxX - mapMinX) / tileSize));
        int gridRows = std::max(1, static_cast<int>((mapMaxZ - mapMinZ) / tileSize));
        // 限制总瓦片数避免场景过大
        const int maxTiles = 200;
        if (gridCols * gridRows > maxTiles) {
            float ratio = (float)gridCols / gridRows;
            gridCols = static_cast<int>(std::sqrt((float)maxTiles * ratio));
            gridRows = static_cast<int>((float)maxTiles / gridCols);
            if (gridCols < 1)
                gridCols = 1;
            if (gridRows < 1)
                gridRows = 1;
        }

        size_t tileTypeCount = sceneData.mapTiles.size();
        int added = 0;
        for (int r = 0; r < gridRows; ++r) {
            for (int c = 0; c < gridCols; ++c) {
                // 按位置循环选取 tile 类型
                size_t ti = (r * gridCols + c) % tileTypeCount;
                const auto &t = sceneData.mapTiles[ti];
                std::string xname = t.modelFile;
                auto ref = findFirstRef(xname);
                if (ref.stem.empty())
                    continue;

                // 网格基准位置
                float baseX = mapMinX + (c + 0.5f) * tileSize;
                float baseZ = mapMinZ + (r + 0.5f) * tileSize;

                // 确定性抖动（基于网格坐标），让布局不那么规整
                float jitterX = (DeterministicNoise(c, r) - 0.5f) * tileSize * 0.4f;
                float jitterZ = (DeterministicNoise(r, c + 137) - 0.5f) * tileSize * 0.4f;

                float px = baseX + jitterX;
                float pz = baseZ + jitterZ;

                addEntity(fs::path(xname).stem().string() + "_" + std::to_string(added), px, 0, pz, ref.stem,
                          ref.matKey, false, false);
                added++;
            }
        }
        std::cout << "[map]   Entities (SPT sampled tiles): " << added << "  map area: (" << mapMinX << "," << mapMinZ
                  << ")~(" << mapMaxX << "," << mapMaxZ << ")\n";
    }

    // B) 建筑实体（SPT SetBuilding 位置）
    if (!sceneData.buildings.empty()) {
        int bCount = 0;
        for (const auto &b : sceneData.buildings) {
            std::string mf;
            if (b.buildNo >= 0 && (size_t)b.buildNo < sceneData.buildingFiles.size())
                mf = sceneData.buildingFiles[b.buildNo];
            if (mf.empty())
                continue;

            auto ref = findFirstRef(mf);
            if (ref.stem.empty()) {
                if (bCount < 5)
                    std::cout << "[map]   WARN: building '" << mf << "' no match in meshes\n";
                continue;
            }

            addEntity(fs::path(mf).stem().string() + "_" + std::to_string(entityIdx), b.posX, b.posY, b.posZ, ref.stem,
                      ref.matKey, false, false);
            bCount++;
        }
        std::cout << "[map]   Entities (buildings): " << bCount << "\n";
    }

    // C) 水面实体
    if (!sceneData.waterModel.empty()) {
        auto ref = findFirstRef(sceneData.waterModel);
        if (!ref.stem.empty()) {
            addEntity("water", 0, 0, 0, ref.stem, ref.matKey, true, false);
            std::cout << "[map]   Entity: water\n";
        }
    }

    // D) 天空盒（顶层属性，非实体）
    if (!sceneData.skyModel.empty()) {
        auto ref = findFirstRef(sceneData.skyModel);
        if (!ref.stem.empty()) {
            nlohmann::json sb;
            sb["geometry"] = ref.stem;
            sb["material"] = ref.matKey;
            scene["skybox"] = sb;
            std::cout << "[map]   Skybox: " << ref.stem << "\n";
        }
    }

    // E) Hit 碰撞体实体（从 SPT LoadHitXFile 引用）
    if (!sceneData.hitModel.empty()) {
        std::string hitStem = fs::path(sceneData.hitModel).stem().string();
        // 查找所有匹配的 hit mesh（如 Hit_0, Hit_1, map00hit, map01Hit 等）
        for (const auto &[meshKey, meshPath] : allMeshDeps.items()) {
            std::string ml = meshKey;
            std::transform(ml.begin(), ml.end(), ml.begin(), ::tolower);
            std::string hsl = hitStem;
            std::transform(hsl.begin(), hsl.end(), hsl.begin(), ::tolower);
            if (ml.find(hsl) != std::string::npos || ml.find("hit") != std::string::npos) {
                // 找到 hit mesh，查对应的材质
                std::string matKey = meshKey + "_mat0";
                if (allMaterials.contains(matKey)) {
                    addEntity(meshKey, 0, 0, 0, meshKey, matKey, true, false);
                    std::cout << "[map]   Hit entity: " << meshKey << "\n";
                }
            }
        }
    }

    // ---- 6. 写 scene.json ----
    std::string scenePath = (fs::path(outDir) / (mapName + ".scene.json")).string();
    std::ofstream sceneFile(scenePath);
    if (!sceneFile) {
        std::cerr << "[map] Failed to write scene.json\n";
        return 1;
    }
    sceneFile << scene.dump(2);

    // 输出 MPD 解析结果用于比对
    std::string mpdTxtPath = (fs::path(outDir) / (mapName + ".mpd.txt")).string();
    mpdData.WriteText(mpdTxtPath);
    std::cout << "[map]   MPD debug: " << mpdTxtPath << " (" << mpdData.TileCount() << " tiles)\n";

    std::cout << "\n[map] Done: " << xSuccess << " .x files, " << matCount << " materials, " << entityIdx
              << " entities";
    if (xErrors > 0)
        std::cout << ", " << xErrors << " ERRORS";
    std::cout << "\n";
    std::cout << "[map] Output: " << scenePath << "\n";
    return xErrors > 0 ? 1 : 0;
}

// ==========================================================================
// 命令：x2mapanalysis — 解析合并 map.x + 各 tile .x，提取正确 tile 位置
// ==========================================================================

static int CommandMapAnalysis(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool x2mapanalysis <combined.map.x> <tiles_dir> [output.txt]\n";
        return 1;
    }
    std::string combinedPath = args[0];
    std::string tilesDir = args[1];
    std::string outputPath = args.size() > 2 ? args[2] : "";

    // 1. 解析合并 map.x
    AssetTool::XFileParser combinedParser;
    if (!combinedParser.ParseFile(combinedPath)) {
        std::cerr << "[x2mapanalysis] Error: " << combinedParser.GetError() << "\n";
        return 1;
    }
    auto cMeshes = combinedParser.GetMeshes();
    if (cMeshes.empty()) {
        std::cerr << "[x2mapanalysis] No meshes\n";
        return 1;
    }
    size_t mainIdx = 0;
    for (size_t i = 0; i < cMeshes.size(); ++i)
        if (cMeshes[i].VertexCount() > cMeshes[mainIdx].VertexCount())
            mainIdx = i;
    auto &cm = cMeshes[mainIdx];
    cm.ComputeBounds();
    std::cout << "[x2mapanalysis] Combined: " << cm.VertexCount() << " verts, bounds: " << cm.boundsMin[0] << ","
              << cm.boundsMin[2] << " ~ " << cm.boundsMax[0] << "," << cm.boundsMax[2] << "\n";

    // 2. 扫描 tiles 目录中的 .x 文件
    std::vector<std::string> tileFiles;
    for (const auto &entry : fs::recursive_directory_iterator(tilesDir)) {
        if (!entry.is_regular_file())
            continue;
        std::string ext = entry.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext == ".x")
            tileFiles.push_back(entry.path().string());
    }
    std::cout << "[x2mapanalysis] Found " << tileFiles.size() << " .x files\n";

    // 3. 解析每个 tile 获取局部包围盒和顶点数
    struct TileInfo {
        std::string name;
        float bmin[3], bmax[3], dims[3];
        size_t verts;
    };
    std::vector<TileInfo> infos;
    for (const auto &tf : tileFiles) {
        AssetTool::XFileParser p;
        if (!p.ParseFile(tf))
            continue;
        auto ms = p.GetMeshes();
        if (ms.empty())
            continue;
        size_t bi = 0;
        for (size_t i = 0; i < ms.size(); ++i)
            if (ms[i].VertexCount() > ms[bi].VertexCount())
                bi = i;
        ms[bi].ComputeBounds();
        TileInfo ti;
        ti.name = fs::path(tf).stem().string();
        ti.verts = ms[bi].VertexCount();
        for (int d = 0; d < 3; ++d) {
            ti.bmin[d] = ms[bi].boundsMin[d];
            ti.bmax[d] = ms[bi].boundsMax[d];
            ti.dims[d] = ti.bmax[d] - ti.bmin[d];
        }
        infos.push_back(ti);
    }
    std::cout << "[x2mapanalysis] Parsed " << infos.size() << " tiles\n";

    // 4. 按 grid 分组合并网格顶点
    const float gridSize = 30.0f;
    float originX = std::floor(cm.boundsMin[0] / gridSize) * gridSize;
    float originZ = std::floor(cm.boundsMin[2] / gridSize) * gridSize;
    struct CellInfo {
        int gx, gz;
        float cx, cz;
        float minX = 1e9f, maxX = -1e9f, minZ = 1e9f, maxZ = -1e9f;
        int count = 0;
    };
    std::map<std::pair<int, int>, CellInfo> cells;
    for (size_t vi = 0; vi + 2 < cm.positions.size(); vi += 3) {
        float px = cm.positions[vi], pz = cm.positions[vi + 2];
        int gx = static_cast<int>(std::floor((px - originX) / gridSize));
        int gz = static_cast<int>(std::floor((pz - originZ) / gridSize));
        auto &c = cells[std::make_pair(gx, gz)];
        c.gx = gx;
        c.gz = gz;
        c.cx = originX + (gx + 0.5f) * gridSize;
        c.cz = originZ + (gz + 0.5f) * gridSize;
        if (px < c.minX)
            c.minX = px;
        if (px > c.maxX)
            c.maxX = px;
        if (pz < c.minZ)
            c.minZ = pz;
        if (pz > c.maxZ)
            c.maxZ = pz;
        c.count++;
    }
    std::cout << "[x2mapanalysis] Found " << cells.size() << " occupied grid cells\n";

    // 5. 匹配每个 grid cell 到 tile 模型
    struct Result {
        std::string tileName;
        float worldX, worldZ;
        float cellMinX, cellMaxX, cellMinZ, cellMaxZ;
        int vertCount;
        float matchScore;
    };
    std::vector<Result> results;
    for (auto &[key, cell] : cells) {
        float cw = cell.maxX - cell.minX, cd = cell.maxZ - cell.minZ;
        float bestScore = 1e9f;
        std::string bestName;
        for (const auto &ti : infos) {
            if (ti.verts == 0)
                continue;
            float vDiff = std::abs(static_cast<float>(ti.verts) - cell.count) / std::max(ti.verts, (size_t)1);
            float wDiff = std::abs(ti.dims[0] - cw) / std::max(ti.dims[0], 0.001f);
            float dDiff = std::abs(ti.dims[2] - cd) / std::max(ti.dims[2], 0.001f);
            float score = vDiff * 0.5f + wDiff * 0.25f + dDiff * 0.25f;
            if (score < bestScore) {
                bestScore = score;
                bestName = ti.name;
            }
        }
        if (bestScore < 0.5f)
            results.push_back(
                {bestName, cell.cx, cell.cz, cell.minX, cell.maxX, cell.minZ, cell.maxZ, cell.count, bestScore});
    }
    std::cout << "[x2mapanalysis] Matched " << results.size() << " tiles (score<0.5)\n";

    // 6. 输出
    std::ostream *out = &std::cout;
    std::ofstream outFile;
    if (!outputPath.empty()) {
        outFile.open(outputPath);
        if (outFile)
            out = &outFile;
    }
    *out << "TileName\tWorldX\tWorldZ\tCellMinX\tCellMaxX\tCellMinZ\tCellMaxZ\tVerts\tScore\n";
    for (const auto &r : results)
        *out << r.tileName << "\t" << r.worldX << "\t" << r.worldZ << "\t" << r.cellMinX << "\t" << r.cellMaxX << "\t"
             << r.cellMinZ << "\t" << r.cellMaxZ << "\t" << r.vertCount << "\t" << r.matchScore << "\n";
    if (!outputPath.empty())
        std::cout << "[x2mapanalysis] Written: " << outputPath << "\n";
    return 0;
}

// ==========================================================================
// CLI map 命令封装：扫描 → 校验 → 构建（批量场景一步到位）
// ==========================================================================

static int CommandMap(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool map <input_map_dir> <output_dir>\n";
        return 1;
    }
    MapScanResult scan;
    if (!ScanMapDirectory(args[0], scan))
        return 1;
    return BuildMapScene(scan, args[1]);
}

// ==========================================================================
// 命令：mpd2scene — MPD 权威解析 → piece 拆解（dxmesh + 材质去重 + 纹理解密）
//                   → SPT 环境合成 → scene.json（符合 Schemas/scene.schema.json）
// 依据 Docs/targets/UKW_PowerUpKit/08_MapScenePipeline.md（2026-08-03 定案）
// ==========================================================================

static int CommandMPD2Scene(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool mpd2scene <map_dir> <out_dir>\n"
                  << "       map_dir: 含 map.mpd + *.x + *.dds + Script.spt（如 map/City）\n"
                  << "       out_dir: 输出 Content/City/{Meshes,Textures,Scenes/City.scene.json}\n";
        return 1;
    }

    AssetTool::MapSceneOptions opts;
    opts.mapDir = args[0];
    opts.outDir = args[1];

    AssetTool::MapSceneConverter converter;
    AssetTool::MapSceneResult result;
    if (!converter.Convert(opts, result)) {
        std::cerr << "[mpd2scene] ERROR: " << result.error << "\n";
        return 1;
    }

    std::cout << "[mpd2scene] pieces: " << result.pieceCount << ", instances: " << result.instanceCount
              << ", materials: " << result.materialCount << ", textures: " << result.textureCount << "\n";
    std::cout << "[mpd2scene] scene: " << result.scenePath << "\n";
    return 0;
}

// ==========================================================================
// 命令：importrobot — 导入机体（合并 .x 部件 + 骨架）
//
// 使用 RobotMerger 核心逻辑（含 Body_d 修正、Ry(180°)、LR 交换）
// ==========================================================================

// ==========================================================================
// 命令：ani2output — 解析 Script.ani 动画源文件，按组输出 HOD 帧 + Tail
// ==========================================================================

static int CommandANI2Output(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool ani2output <Script.ani> <output_dir>\n";
        return 1;
    }

    std::string aniPath = args[0];
    std::string outDir = args[1];

    std::cout << "[ani2output] " << aniPath << " → " << outDir << "\n";

    AssetTool::ANIParser parser;
    if (!parser.ParseFile(aniPath)) {
        std::cerr << "[ani2output] FAILED: " << parser.GetError() << "\n";
        return 1;
    }

    const auto &groups = parser.GetGroups();
    std::cout << "[ani2output] OK — " << groups.size() << " groups\n";
    size_t totalFrames = 0;
    for (const auto &g : groups) {
        totalFrames += g.frames.size();
        std::cout << "  组 " << g.index << ": " << g.frames.size() << " 帧" << (g.tail.script.empty() ? "" : " + Tail")
                  << (g.tail.scriptText.empty() ? "" : " (脚本)") << "\n";
    }
    std::cout << "[ani2output] 总帧数: " << totalFrames << "\n";

    if (!parser.WriteOutput(outDir)) {
        std::cerr << "[ani2output] FAILED: 输出目录写入失败\n";
        return 1;
    }
    std::cout << "[ani2output] DONE → " << outDir << "\n";
    return 0;
}

// ==========================================================================
// 命令：ani2anim — 解析 Script.ani 动画源文件，各组帧数据 → 动画 FBX
//   每个动画组（Tail 标记划分）→ aiAnimation，含全部骨骼 aiNodeAnim 通道
// ==========================================================================

static int CommandANI2Anim(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool ani2anim <Script.ani> <output_dir> [stem]\n";
        return 1;
    }

    std::string aniPath = args[0];
    std::string outDir = args[1];
    std::string stem = (args.size() >= 3) ? args[2] : "Robo";

    std::cout << "[ani2anim] " << aniPath << " → " << outDir << " (stem=" << stem << ")\n";

    auto result = AssetTool::RobotMerger::ExportAnimationsFBX(aniPath, outDir, stem);
    if (!result.success) {
        std::cerr << "[ani2anim] FAILED: " << result.error << "\n";
        return 1;
    }
    std::cout << "[ani2anim] OK — " << result.partCount << " 骨骼通道 → " << result.outputFiles.front() << "\n";
    return 0;
}

// ==========================================================================
// CommandANI2IK — B 方案：FABRIK 离线验证（脚贴地 / 手瞄准）
// 从 ANI 首帧 HOD（= 母版骨架，含部件名/A/B/矩阵）识别 arm/leg 链，
// 用母版驱动链定义（兼容 KD-06 大写 Arm1/Arm2/Arm3 变体），对每条链
// 施加演示目标（leg → 末端 Y 压地；arm → 末端前移），FABRIK 求解后
// 输出报告：求解前后末端位置、误差、迭代数、每骨骼局部矩阵。
// 参考：Docs/targets/UKW_PowerUpKit/02_RobotAndAnimation.md §8.5
// ==========================================================================
static int CommandANI2IK(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool ani2ik <Script.ani> <output_dir> [stem]\n";
        return 1;
    }

    std::string aniPath = args[0];
    std::string outDir = args[1];
    std::string stem = (args.size() >= 3) ? args[2] : "Robo";

    std::cout << "[ani2ik] " << aniPath << " → " << outDir << " (stem=" << stem << ")\n";

    // 1. 解析 ANI，取首帧 HOD 数据（母版骨架：部件名 + A/B + 矩阵）
    AssetTool::ANIParser parser;
    if (!parser.ParseFile(aniPath)) {
        std::cerr << "[ani2ik] FAILED: " << parser.GetError() << "\n";
        return 1;
    }
    const auto &groups = parser.GetGroups();
    if (groups.empty() || groups[0].frames.empty()) {
        std::cerr << "[ani2ik] FAILED: 无动画帧数据\n";
        return 1;
    }
    const auto &frameData = groups[0].frames[0].data;

    // 2. HOD 解析 → 骨架树
    AssetTool::HODParser hodParser;
    if (!hodParser.Parse(frameData.data(), frameData.size())) {
        std::cerr << "[ani2ik] FAILED: HOD 解析失败: " << hodParser.GetError() << "\n";
        return 1;
    }
    const auto &hod = hodParser.GetResult();
    std::cout << "[ani2ik] 骨架 " << hod.BoneCount() << " 骨骼\n";

    // 3. 母版驱动链识别（arm/leg，兼容大小写）
    auto chains = AssetTool::IKSolver::FindChains(hod);
    if (chains.empty()) {
        std::cerr << "[ani2ik] FAILED: 未识别到 arm/leg 链\n";
        return 1;
    }
    std::cout << "[ani2ik] 识别 " << chains.size() << " 条链\n";

    // 4. 逐链求解 + 报告
    std::string reportPath = (fs::path(outDir) / (stem + "_ik_report.txt")).string();
    std::ofstream ofs(reportPath);
    if (!ofs) {
        std::cerr << "[ani2ik] FAILED: 无法写入报告 " << reportPath << "\n";
        return 1;
    }
    ofs << "# " << stem << " IK 离线验证报告（FABRIK 多轴无约束）\n";
    ofs << "# 源: " << aniPath << "\n";
    ofs << "# 初始姿势: " << groups[0].frames[0].name << "\n\n";

    int chainIdx = 0;
    int okCount = 0;
    for (auto &chain : chains) {
        ++chainIdx;
        const auto &last = chain.joints.back();

        // 演示目标：leg → 末端 Y 压到 0（脚贴地）；arm → 末端沿 +X 前移 0.2
        std::string lower;
        for (char c : chain.name)
            lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        float target[3] = {last.position[0], last.position[1], last.position[2]};
        if (lower.find("leg") != std::string::npos)
            target[1] = 0.0f; // 脚贴地
        else
            target[0] += 0.2f; // 手瞄准（前移）

        // FABRIK 求解
        auto res = AssetTool::IKSolver::SolveFABRIK(chain.joints, target);
        AssetTool::IKSolver::ApplyPositionsToLocal(chain, hod);

        ofs << "== 链 " << chainIdx << ": " << chain.name << " (" << chain.joints.size() << " 关节) ==";
        ofs << (res.success ? " [收敛]" : " [未收敛]") << "\n";
        ofs << "  关节: ";
        for (const auto &j : chain.joints)
            ofs << j.name << " ";
        ofs << "\n";
        ofs << "  目标: (" << target[0] << ", " << target[1] << ", " << target[2] << ")\n";
        for (size_t i = 0; i < chain.joints.size(); ++i) {
            const auto &j = chain.joints[i];
            ofs << "    位置[" << i << "] " << j.name << " = (" << j.position[0] << ", " << j.position[1] << ", "
                << j.position[2] << ")\n";
        }
        ofs << "    误差: " << res.error << "  迭代: " << res.iterations << "\n";
        for (size_t i = 0; i < chain.solvedLocalMats.size(); ++i) {
            const auto &m = chain.solvedLocalMats[i];
            ofs << "    局部矩阵[" << i << "] " << chain.joints[i].name << ":";
            for (int k = 0; k < 16; ++k)
                ofs << " " << m.m[k];
            ofs << "\n";
        }
        ofs << "\n";

        std::cout << "  [链 " << chainIdx << "] " << chain.name << (res.success ? " OK" : " 未收敛")
                  << " 误差=" << res.error << "\n";
        if (res.success)
            ++okCount;
    }

    ofs.close();
    std::cout << "[ani2ik] DONE — " << okCount << "/" << chains.size() << " 链收敛 → " << reportPath << "\n";
    return 0;
}

static int CommandImportRobot(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool importrobot <Robo.hod> <output_dir>\n";
        return 1;
    }

    std::string hodPath = args[0];
    std::string outDir = args[1];
    bool lrSwap = true;

    // 解析可选参数
    for (size_t i = 2; i < args.size(); ++i) {
        if (args[i] == "--no-lrswap")
            lrSwap = false;
    }

    std::cout << "[importrobot] " << hodPath << " → " << outDir << "\n";

    AssetTool::RobotMergeOptions opts;
    opts.lrSwap = lrSwap;

    auto result = AssetTool::RobotMerger::Merge(hodPath, outDir, opts);
    if (!result.success) {
        std::cerr << "[importrobot] FAILED: " << result.error << "\n";
        return 1;
    }

    std::cout << "[importrobot] DONE: " << result.partCount << " parts, " << result.vertexCount << " verts, "
              << result.indexCount << " indices\n";
    for (const auto &f : result.outputFiles)
        std::cout << "  → " << f << "\n";
    return 0;
}

// ==========================================================================
// 命令：importani — ANI 母版驱动合并（照搬 GUI 的 MergeFromANI 流程，2026-12-04）
//
// 文档 §2.5 定案的权威来源：解析 Script.ani 母版骨架（部件名 + 层级），
// 绑定矩阵由 **ANI 首帧提取的 HOD** 提供（不依赖同目录 Robo.hod），
// 随后复用 HOD 合并管线输出 .bone / .dxmesh / hod.json / scene.json。
// 与 GUI（AssetToolGUI.cpp 的“导入 ANI”按钮）完全同一条代码路径。
// ==========================================================================
static int CommandImportANI(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool importani <Script.ani> <output_dir> [--no-lrswap]\n";
        return 1;
    }

    std::string aniPath = args[0];
    std::string outDir = args[1];
    bool lrSwap = true; // 与 GUI 一致：LR 交换固定开启（骨骼树正确性优先）

    for (size_t i = 2; i < args.size(); ++i) {
        if (args[i] == "--no-lrswap")
            lrSwap = false;
    }

    std::cout << "[importani] " << aniPath << " → " << outDir << "\n";

    AssetTool::RobotMergeOptions opts;
    opts.lrSwap = lrSwap;

    auto result = AssetTool::RobotMerger::MergeFromANI(aniPath, outDir, opts);
    if (!result.success) {
        std::cerr << "[importani] FAILED: " << result.error << "\n";
        return 1;
    }

    std::cout << "[importani] DONE: " << result.partCount << " parts, " << result.vertexCount << " verts, "
              << result.indexCount << " indices\n";
    for (const auto &f : result.outputFiles)
        std::cout << "  → " << f << "\n";
    return 0;
}

// ==========================================================================
// 命令：fbxs2dxmesh — 最终 FBX（Blender 优化后）→ 引擎资产
//
// 路线定案（2026-08-01）：引擎资产唯一来源 = Blender 优化后的最终 FBX。
// importrobot（.x 直接拼接）退役，本命令替代其产出。
// 输出 .dxmesh + .bone + Materials/*.mat + Textures/* + scene.json
// ==========================================================================
static int CommandFbx2DxMesh(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool fbxs2dxmesh <model.fbx> <output_dir>\n";
        return 1;
    }

    std::string fbxPath = args[0];
    std::string outDir = args[1];

    std::cout << "[fbxs2dxmesh] " << fbxPath << " → " << outDir << "\n";

    AssetTool::FbxConvertOptions opts;
    auto result = AssetTool::FbxMeshConverter::Convert(fbxPath, outDir, opts);
    if (!result.success) {
        std::cerr << "[fbxs2dxmesh] FAILED: " << result.error << "\n";
        return 1;
    }

    std::cout << "[fbxs2dxmesh] DONE: " << result.meshCount << " meshes, " << result.vertexCount << " verts, "
              << result.indexCount << " indices, " << result.boneCount << " bones, " << result.materialKeys.size()
              << " materials\n";
    for (const auto &f : result.outputFiles)
        std::cout << "  → " << f << "\n";
    return 0;
}

static int CommandAnim2Clip(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        std::cerr << "Usage: AssetTool anim2clip <model_anim.fbx> <output_dir> [--clip name] [--noloop]\n";
        return 1;
    }

    std::string fbxPath = args[0];
    std::string outDir = args[1];

    AssetTool::AnimClipOptions opts;
    for (size_t i = 2; i < args.size(); ++i) {
        if (args[i] == "--clip" && i + 1 < args.size())
            opts.clipFilter.push_back(args[++i]);
        else if (args[i] == "--noloop")
            opts.loop = false;
    }

    std::cout << "[anim2clip] " << fbxPath << " → " << outDir << "\n";

    auto result = AssetTool::AnimClipConverter::Convert(fbxPath, outDir, opts);
    if (!result.success) {
        std::cerr << "[anim2clip] FAILED: " << result.error << "\n";
        return 1;
    }

    std::cout << "[anim2clip] DONE: " << result.clipCount << " clips, " << result.channelCount << " channels, "
              << result.totalKeyframes << " keyframes\n";
    for (const auto &f : result.outputFiles)
        std::cout << "  → " << f << "\n";
    return 0;
}

// ==========================================================================
// 命令：verifyfbx — 验证 FBX 文件（用 assimp 重新导入并打印结构）
// ==========================================================================

static void DumpAINode(const aiNode *node, int depth) {
    for (int i = 0; i < depth; ++i)
        std::cout << "  ";
    std::cout << "Node: " << (node->mName.length ? node->mName.C_Str() : "(unnamed)");
    if (node->mNumMeshes > 0)
        std::cout << " [meshes: " << node->mNumMeshes << "]";
    std::cout << "\n";
    for (unsigned int i = 0; i < node->mNumChildren; ++i)
        DumpAINode(node->mChildren[i], depth + 1);
}

static int CommandVerifyFBX(const std::vector<std::string> &args) {
    if (args.empty()) {
        std::cerr << "Usage: AssetTool verifyfbx <file.fbx>\n";
        return 1;
    }
    std::string path = args[0];
    std::cout << "[verifyfbx] Opening: " << path << "\n";

    Assimp::Importer importer;
    const aiScene *scene = importer.ReadFile(path, aiProcess_Triangulate | aiProcess_GenNormals);
    if (!scene) {
        std::cerr << "[verifyfbx] FAILED: " << importer.GetErrorString() << "\n";
        return 1;
    }

    std::cout << "[verifyfbx] OK — " << scene->mNumMeshes << " meshes, " << scene->mNumMaterials << " materials, "
              << scene->mNumAnimations << " animations\n";

    unsigned int totalVerts = 0, totalFaces = 0;
    for (unsigned int mi = 0; mi < scene->mNumMeshes; ++mi) {
        const aiMesh *m = scene->mMeshes[mi];
        std::cout << "  Mesh[" << mi << "] \"" << (m->mName.length ? m->mName.C_Str() : "?")
                  << "\": " << m->mNumVertices << " verts, " << m->mNumFaces << " faces"
                  << (m->HasNormals() ? ", normals" : "") << (m->HasTextureCoords(0) ? ", UV" : "")
                  << (m->mNumBones > 0 ? (", " + std::to_string(m->mNumBones) + " bones") : "") << "\n";
        totalVerts += m->mNumVertices;
        totalFaces += m->mNumFaces;
        for (unsigned int bi = 0; bi < m->mNumBones; ++bi) {
            const aiBone *b = m->mBones[bi];
            std::cout << "    Bone[" << bi << "] \"" << b->mName.C_Str() << "\": " << b->mNumWeights << " weights\n";
        }
    }
    std::cout << "[verifyfbx] Total: " << totalVerts << " verts, " << totalFaces << " faces\n";
    std::cout << "[verifyfbx] Node hierarchy:\n";
    if (scene->mRootNode)
        DumpAINode(scene->mRootNode, 0);
    return 0;
}

// ==========================================================================
// 主入口
// ==========================================================================

static void PrintUsage(const char *progName) {
    std::cout << "AssetTool — UKW PowerUp Kit Asset Converter\n\n";
    std::cout << "Usage:\n";
    std::cout << "  " << progName << " x2mesh <input.x> <output.dxmesh>\n";
    std::cout << "      Convert .x mesh to .dxmesh format\n\n";
    std::cout << "  " << progName << " x2scene <input.x> <output.scene.json>\n";
    std::cout << "      Generate scene JSON with embedded materials\n\n";
    std::cout << "  " << progName << " hod2json <input.hod> <output.json>\n";
    std::cout << "      Parse .hod skeleton tree to JSON\n\n";
    std::cout << "  " << progName << " hod2txt <input.hod> <output.txt>\n";
    std::cout << "      Parse .hod skeleton tree to readable text\n\n";
    std::cout << "  " << progName << " mpd2txt <input.mpd> <output.txt> [asset_dir]\n";
    std::cout << "      Parse .mpd map tile data to readable text\n";
    std::cout << "      asset_dir: optional, filter names against actual .x files\n\n";
    std::cout << "  " << progName << " mpd2x <input.mpd> <asset_dir> <output.x>\n";
    std::cout << "      Stitch map: parse MPD (authoritative structure) → load piece .x →\n";
    std::cout << "      transform by object matrix → merge into one .x file (DE check)\n\n";
    std::cout << "  " << progName << " spt2json <Script.spt> <scene.json>\n";
    std::cout << "      Parse scene script to JSON format\n\n";
    std::cout << "  " << progName << " decrypt <input> <output> [key_hex]\n";
    std::cout << "      XOR decrypt a file (default key: 0x0B7E7759)\n\n";
    std::cout << "  " << progName << " png2dds <input.png|jpg> <output.dds> [flags]\n";
    std::cout << "      Convert texture to DDS (DX10 header + full mip chain; no DirectXTex needed)\n";
    std::cout << "      flags: --mips|--no-mips --srgb|--linear|--auto-srgb --flip-green --pack-mr\n";
    std::cout << "      auto-srgb: *_basecolor/_albedo/_diffuse -> sRGB; _gl normal -> flip G\n\n";
    std::cout << "  " << progName << " png2dds-dir <in_dir> <out_dir> [flags]\n";
    std::cout << "      Batch convert a directory tree (keeps relative layout)\n\n";
    std::cout << "  " << progName << " png2dds-watch <in_dir> <out_dir> [--interval <ms>] [flags]\n";
    std::cout << "      Watch a directory: newly dropped png/jpg converted automatically\n\n";
    std::cout << "  " << progName << " dds-srgb <file|dir> [--dry-run] [--include-all] [--revert]\n";
    std::cout << "      Header-only patch: tag color textures as _SRGB (no recompression);\n";
    std::cout << "      also fixes dwMipMapCount==0 by inferring the real mip count.\n";
    std::cout << "      Skips data textures (*_normal/_nrm/_mr/_ao/_occ/_disp/_height/_spec/_mask)\n\n";
    std::cout << "  " << progName << " ddsdecrypt <input.dds> <output.dds> [key_hex]\n";
    std::cout << "      XOR decrypt DDS texture (default key: 0x0B7E7759)\n\n";
    std::cout << "  " << progName << " batch <input_dir> <output_dir>\n";
    std::cout << "      Batch convert all assets in a directory\n\n";
    std::cout << "  " << progName << " importrobot <Robo.hod> <output_dir> [--no-lrswap]\n";
    std::cout << "  " << progName << " importani <Script.ani> <output_dir> [--no-lrswap]   (ANI 母版驱动，含首帧 HOD 绑定)\n";
    std::cout << "      Import robot: merge .x parts + skeleton → .dxmesh + .bone + hod.json + scene.json\n";
    std::cout << "        --no-lrswap  disable LR bone swap\n\n";
    std::cout << "  " << progName << " fbxs2dxmesh <model.fbx> <output_dir>\n";
    std::cout << "      Blender 优化后 FBX → 引擎资产（路线定案：FBX 唯一来源）\n";
    std::cout << "      Output: .dxmesh + .bone + Materials/*.mat + Textures/* + scene.json\n\n";
    std::cout << "  " << progName << " anim2clip <model_anim.fbx> <output_dir> [--clip name] [--noloop]\n";
    std::cout << "      动画 FBX → .anim 剪辑（每个 AnimStack 一个剪辑，含通道键帧）\n";
    std::cout << "      --clip name  只导出匹配的剪辑（可多次）；缺省全部\n";
    std::cout << "      --noloop     剪辑默认 loop=true，此选项置 false\n\n";
    std::cout << "  " << progName << " ani2output <Script.ani> <output_dir>\n";
    std::cout << "      Parse animation source: split by Tail marker into groups, each with HOD frames + Tail\n";
    std::cout << "  " << progName << " ani2anim <Script.ani> <output_dir> [stem]\n";
    std::cout << "      Export animation FBX: each group (Tail-marked) → aiAnimation with bone channels\n";
    std::cout << "  " << progName << " ani2ik <Script.ani> <output_dir> [stem]\n";
    std::cout << "      FABRIK offline validation (B plan): identify arm/leg chains from master skeleton,\n";
    std::cout << "      solve foot-ground / hand-aim demo targets, write {stem}_ik_report.txt\n\n";
    std::cout << "  " << progName << " map <input_map_dir> <output_dir>\n";
    std::cout << "      Map pipeline: scan all .x + parse MPD/SPT → complete scene.json\n\n";
    std::cout << "  " << progName << " mpd2scene <map_dir> <out_dir>\n";
    std::cout << "      MPD 权威管线: piece 拆解（dxmesh+材质去重+纹理解密）+ SPT 环境 → scene.json\n";
    std::cout << "  " << progName << " x2mapanalysis <combined.map.x> <tiles_dir> [output.txt]\n";
    std::cout << "      Analyze combined map.x against individual tiles to extract tile positions\n\n";
    std::cout << "  " << progName << " verifyfbx <file.fbx>\n";
    std::cout << "      Verify FBX file: re-import with assimp and print scene structure\n\n";
    std::cout << "Examples:\n";
    std::cout << "  " << progName << " x2mesh Body.x Body.dxmesh\n";
    std::cout << "  " << progName << " hod2json Robo.hod Robo_skeleton.json\n";
    std::cout << "  " << progName << " batch D:/APP/UKW/Robo/ ./output/\n";
}

int main(int argc, char *argv[]) {
    if (argc < 2) {
        PrintUsage(argv[0]);
        return 0;
    }

    std::string command = argv[1];
    std::vector<std::string> args;
    for (int i = 2; i < argc; ++i)
        args.push_back(argv[i]);

    if (command == "x2mesh") {
        return CommandX2Mesh(args);
    } else if (command == "x2scene") {
        return CommandX2Scene(args);
    } else if (command == "hod2json") {
        return CommandHOD2JSON(args);
    } else if (command == "hod2txt") {
        return CommandHOD2Txt(args);
    } else if (command == "mpd2txt") {
        return CommandMPD2Txt(args);
    } else if (command == "mpd2x") {
        return CommandMPD2X(args);
    } else if (command == "spt2json") {
        return CommandSPT2JSON(args);
    } else if (command == "decrypt") {
        return CommandDecrypt(args);
    } else if (command == "png2dds") {
        return CommandPNG2DDS(args);
    } else if (command == "png2dds-dir") {
        return CommandPNG2DDSDir(args);
    } else if (command == "png2dds-watch") {
        return CommandPNG2DDSWatch(args);
    } else if (command == "dds-srgb") {
        return CommandDDSSrgb(args);
    } else if (command == "ddsdecrypt") {
        return CommandDDSDecrypt(args);
    } else if (command == "batch") {
        return CommandBatch(args);
    } else if (command == "importrobot") {
        return CommandImportRobot(args);
    } else if (command == "importani") {
        return CommandImportANI(args);
    } else if (command == "fbxs2dxmesh") {
        return CommandFbx2DxMesh(args);
    } else if (command == "anim2clip") {
        return CommandAnim2Clip(args);
    } else if (command == "ani2output") {
        return CommandANI2Output(args);
    } else if (command == "ani2anim") {
        return CommandANI2Anim(args);
    } else if (command == "ani2ik") {
        return CommandANI2IK(args);
    } else if (command == "map") {
        return CommandMap(args);
    } else if (command == "mpd2scene") {
        return CommandMPD2Scene(args);
    } else if (command == "x2mapanalysis") {
        return CommandMapAnalysis(args);
    } else if (command == "verifyfbx") {
        return CommandVerifyFBX(args);
    } else {
        std::cerr << "Unknown command: " << command << "\n\n";
        PrintUsage(argv[0]);
        return 1;
    }
}
