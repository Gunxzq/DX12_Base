#include "TextureConverter.h"
#include "XORCipher.h"
#define STB_IMAGE_IMPLEMENTATION
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stb_image.h>
#include <vector>

namespace fs = std::filesystem;

namespace AssetTool {

// ========================================================================
// DDS 文件格式（DX10 扩展头）
//
// 为什么用 DX10 头而不是掩码头：sRGB 无法用 bitmask 表达
// （引擎 `DDSUtils.cpp:283` 注释明确"DX10 extended header"），
// 而 DX10 头里 dxgiFormat 直接就是 R8G8B8A8_UNORM / _SRGB。
// ========================================================================

#pragma pack(push, 1)

struct DDSPixelFormat {
    uint32_t size = 32;
    uint32_t flags = 0x00000004; // DDPF_FOURCC
    uint32_t fourCC = 0x30315844; // 'DX10'
    uint32_t rgbBitCount = 0;
    uint32_t rBitMask = 0;
    uint32_t gBitMask = 0;
    uint32_t bBitMask = 0;
    uint32_t aBitMask = 0;
};

struct DDSHeader {
    uint32_t magic = 0x20534444;  // "DDS "
    uint32_t size = 124;          // sizeof(DDSHeader) - 4
    uint32_t flags = 0x0002100F;  // CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT|MIPMAPCOUNT
    uint32_t height = 0;
    uint32_t width = 0;
    uint32_t pitchOrLinearSize = 0;
    uint32_t depth = 0;
    uint32_t mipMapCount = 1;
    uint32_t reserved1[11] = {};
    DDSPixelFormat pixelFormat;
    uint32_t caps = 0x00401008; // TEXTURE(0x1000)|COMPLEX(0x8)|MIPMAP(0x400000)
    uint32_t caps2 = 0;
    uint32_t caps3 = 0;
    uint32_t caps4 = 0;
    uint32_t reserved2 = 0;
};
static_assert(sizeof(DDSHeader) == 128, "DDSHeader must be 128 bytes");

struct DDSHeaderDX10 {
    uint32_t dxgiFormat = 28;        // DXGI_FORMAT_R8G8B8A8_UNORM
    uint32_t resourceDimension = 3;  // D3D11_RESOURCE_DIMENSION_TEXTURE2D
    uint32_t miscFlag = 0;
    uint32_t arraySize = 1;
    uint32_t miscFlags2 = 0;
};

#pragma pack(pop)

static constexpr uint32_t kDxgiR8G8B8A8Unorm = 28;
static constexpr uint32_t kDxgiR8G8B8A8UnormSrgb = 29;

// ========================================================================
// 小工具
// ========================================================================

static std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(::tolower(c)); });
    return s;
}

bool IsSrgbByName(const std::string &fileName) {
    const std::string n = ToLower(fileName);
    // 只有"固有色类"贴图需要 sRGB 解码；法线/粗糙度/AO/高度一律线性
    return n.find("_basecolor") != std::string::npos || n.find("_albedo") != std::string::npos ||
           n.find("_diffuse") != std::string::npos || n.find("_basecolor.") != std::string::npos;
}

static bool IsGlNormalName(const std::string &fileName) {
    const std::string n = ToLower(fileName);
    return n.find("_gl") != std::string::npos && n.find("normal") != std::string::npos;
}

// ========================================================================
// mip 生成（RGBA8 盒式降采样）
// ========================================================================

static std::vector<std::vector<uint8_t>> BuildMipChain(const std::vector<uint8_t> &base, uint32_t w, uint32_t h,
                                                       uint32_t maxMips, uint32_t *outCount) {
    std::vector<std::vector<uint8_t>> mips;
    mips.push_back(base); // mip0 是原图

    uint32_t cw = w, ch = h;
    while (cw > 1 || ch > 1) {
        if (maxMips > 0 && mips.size() >= maxMips)
            break;

        const uint32_t nw = (cw > 1) ? (cw >> 1) : 1;
        const uint32_t nh = (ch > 1) ? (ch >> 1) : 1;
        std::vector<uint8_t> dst(static_cast<size_t>(nw) * nh * 4);
        const std::vector<uint8_t> &src = mips.back();

        for (uint32_t y = 0; y < nh; ++y) {
            for (uint32_t x = 0; x < nw; ++x) {
                uint32_t acc[4] = {0, 0, 0, 0};
                uint32_t cnt = 0;
                for (uint32_t dy = 0; dy < 2; ++dy) {
                    for (uint32_t dx = 0; dx < 2; ++dx) {
                        const uint32_t sx = (std::min)(x * 2 + dx, cw - 1);
                        const uint32_t sy = (std::min)(y * 2 + dy, ch - 1);
                        const uint8_t *p = &src[(static_cast<size_t>(sy) * cw + sx) * 4];
                        for (int c = 0; c < 4; ++c)
                            acc[c] += p[c];
                        ++cnt;
                    }
                }
                uint8_t *d = &dst[(static_cast<size_t>(y) * nw + x) * 4];
                for (int c = 0; c < 4; ++c)
                    d[c] = static_cast<uint8_t>(acc[c] / cnt);
            }
        }

        mips.push_back(std::move(dst));
        cw = nw;
        ch = nh;
    }

    if (outCount)
        *outCount = static_cast<uint32_t>(mips.size());
    return mips;
}

// ========================================================================
// DDS 写出（DX10 头 + 完整 mip 链）
// ========================================================================

static bool WriteDDS(const std::string &outputPath, uint32_t width, uint32_t height,
                     const std::vector<std::vector<uint8_t>> &mips, bool srgb) {
    DDSHeader header;
    header.width = width;
    header.height = height;
    header.pitchOrLinearSize = width * 4; // 未压缩：每行字节数
    header.mipMapCount = static_cast<uint32_t>(mips.size());
    if (mips.size() <= 1) {
        header.flags = 0x0001100F;     // 去掉 MIPMAPCOUNT
        header.caps = 0x00001000;      // 仅 TEXTURE
    }

    DDSHeaderDX10 dx10;
    dx10.dxgiFormat = srgb ? kDxgiR8G8B8A8UnormSrgb : kDxgiR8G8B8A8Unorm;
    dx10.resourceDimension = 3; // TEXTURE2D
    dx10.arraySize = 1;

    std::ofstream ofs(outputPath, std::ios::binary);
    if (!ofs)
        return false;

    ofs.write(reinterpret_cast<const char *>(&header), sizeof(header));
    ofs.write(reinterpret_cast<const char *>(&dx10), sizeof(dx10));
    for (const auto &mip : mips)
        ofs.write(reinterpret_cast<const char *>(mip.data()), static_cast<std::streamsize>(mip.size()));

    return ofs.good();
}

// ========================================================================
// 转换主流程
// ========================================================================

TextureConvertResult ConvertTextureToDDS(const std::string &inputPath, const std::string &outputPath,
                                         const TextureConvertOptions &options) {
    TextureConvertResult result;

    int width = 0, height = 0, channels = 0;
    unsigned char *data = stbi_load(inputPath.c_str(), &width, &height, &channels, 4);
    if (!data) {
        result.error = "Failed to load image: ";
        result.error += stbi_failure_reason();
        return result;
    }
    if (width <= 0 || height <= 0) {
        stbi_image_free(data);
        result.error = "Invalid image dimensions";
        return result;
    }

    std::vector<uint8_t> pixels(data, data + static_cast<size_t>(width) * height * 4);
    stbi_image_free(data);

    const fs::path inPath(inputPath);
    const std::string fileName = inPath.filename().string();

    // ── 通道处理 ──
    if (options.packMetallicRoughness) {
        // R=metallic（这批素材是非金属 → 0）、G=roughness（取源灰度）、B=0、A=255
        for (size_t i = 0; i < pixels.size(); i += 4) {
            const uint8_t rough = pixels[i];
            pixels[i + 0] = 0;
            pixels[i + 1] = rough;
            pixels[i + 2] = 0;
            pixels[i + 3] = 255;
        }
    }

    const bool flipG = options.flipGreen || (options.flipGreenAuto && IsGlNormalName(fileName));
    if (flipG) {
        // OpenGL（+Y 向上）→ D3D（+Y 向下）
        for (size_t i = 0; i < pixels.size(); i += 4)
            pixels[i + 1] = static_cast<uint8_t>(255 - pixels[i + 1]);
    }

    // ── sRGB 判定 ──
    bool srgb = false;
    switch (options.srgb) {
    case TextureConvertOptions::SrgbMode::ForceSrgb:
        srgb = true;
        break;
    case TextureConvertOptions::SrgbMode::ForceLinear:
        srgb = false;
        break;
    case TextureConvertOptions::SrgbMode::Auto:
    default:
        srgb = IsSrgbByName(fileName);
        break;
    }

    // ── mip 链 ──
    uint32_t mipCount = 1;
    std::vector<std::vector<uint8_t>> mips;
    if (options.generateMips) {
        mips = BuildMipChain(pixels, static_cast<uint32_t>(width), static_cast<uint32_t>(height), options.maxMips,
                             &mipCount);
    } else {
        mips.push_back(std::move(pixels));
        mipCount = 1;
    }

    std::error_code ec;
    if (const auto parent = fs::path(outputPath).parent_path(); !parent.empty())
        fs::create_directories(parent, ec);

    if (!WriteDDS(outputPath, static_cast<uint32_t>(width), static_cast<uint32_t>(height), mips, srgb)) {
        result.error = "Failed to write DDS file";
        return result;
    }

    result.success = true;
    result.width = static_cast<uint32_t>(width);
    result.height = static_cast<uint32_t>(height);
    result.mipCount = mipCount;
    result.srgb = srgb;
    return result;
}

TextureConvertResult ConvertPNGToDDS(const std::string &inputPath, const std::string &outputPath) {
    return ConvertTextureToDDS(inputPath, outputPath, TextureConvertOptions{});
}

int BatchConvertTextures(const std::string &inputDir, const std::string &outputDir,
                         const TextureConvertOptions &options, std::string *outError) {
    fs::path inPath(inputDir);
    if (!fs::is_directory(inPath)) {
        if (outError)
            *outError = "Input directory does not exist";
        return 0;
    }

    int successCount = 0;
    for (const auto &entry : fs::recursive_directory_iterator(inPath)) {
        if (!entry.is_regular_file())
            continue;
        const std::string ext = ToLower(entry.path().extension().string());
        if (ext != ".png" && ext != ".jpg" && ext != ".jpeg")
            continue;

        const fs::path rel = fs::relative(entry.path(), inPath);
        fs::path outPath = fs::path(outputDir) / rel;
        outPath.replace_extension(".dds");

        auto r = ConvertTextureToDDS(entry.path().string(), outPath.string(), options);
        if (r.success)
            ++successCount;
        else if (outError)
            *outError = r.error;
    }

    return successCount;
}

int BatchConvertPNGToDDS(const std::string &inputDir, const std::string &outputDir, std::string *outError) {
    return BatchConvertTextures(inputDir, outputDir, TextureConvertOptions{}, outError);
}

// ========================================================================
// DDS XOR 解密
// ========================================================================

TextureConvertResult DecryptDDS(const std::string &filePath, const std::string &outputPath, uint32_t xorKey) {
    TextureConvertResult result;

    // 读取文件
    std::ifstream ifs(filePath, std::ios::binary | std::ios::ate);
    if (!ifs) {
        result.error = "Cannot open file";
        return result;
    }
    size_t size = static_cast<size_t>(ifs.tellg());
    ifs.seekg(0);
    std::vector<uint8_t> data(size);
    ifs.read(reinterpret_cast<char *>(data.data()), size);
    if (!ifs) {
        result.error = "Cannot read file";
        return result;
    }

    // XOR 解密（4 字节块）
    XORCipher cipher(xorKey);
    cipher.DecryptBuffer(data.data(), data.size());

    // 验证 DDS 魔数
    if (data.size() < 4 || std::memcmp(data.data(), "DDS ", 4) != 0) {
        result.error = "Decryption failed: invalid DDS magic after XOR";
        return result;
    }

    // 写入输出
    fs::path outPath(outputPath);
    std::error_code ec;
    fs::create_directories(outPath.parent_path(), ec);

    std::ofstream ofs(outputPath, std::ios::binary);
    if (!ofs) {
        result.error = "Cannot write output file";
        return result;
    }
    ofs.write(reinterpret_cast<const char *>(data.data()), data.size());

    result.success = true;
    return result;
}

TextureConvertResult DecryptOrCopyDDS(const std::string &inputPath, const std::string &outputPath, uint32_t xorKey) {
    TextureConvertResult result;

    // 先检查是否已经是标准的 DDS 文件
    {
        std::ifstream ifs(inputPath, std::ios::binary);
        if (ifs) {
            char magic[4];
            ifs.read(magic, 4);
            if (ifs.gcount() == 4 && std::memcmp(magic, "DDS ", 4) == 0) {
                // 已经是标准 DDS，直接复制
                ifs.close();
                std::error_code ec;
                fs::copy(inputPath, outputPath, fs::copy_options::overwrite_existing, ec);
                if (!ec) {
                    result.success = true;
                    return result;
                }
                result.error = "Copy failed";
                return result;
            }
        }
    }

    // 不是标准 DDS，尝试 XOR 解密
    return DecryptDDS(inputPath, outputPath, xorKey);
}

} // namespace AssetTool
