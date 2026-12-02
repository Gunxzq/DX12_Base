#pragma once
// ========================================================================
// TextureConverter — 纹理转换器
//
// 功能：
//   1. PNG/JPG → DDS（stb_image + 手写 DDS 头，不依赖 DirectXTex）
//      · DX10 扩展头：用 DXGI_FORMAT 直接表达 sRGB / 线性
//      · 可选完整 mip 链（CPU 盒式降采样）
//      · 法线贴图 `_gl` 后缀自动翻 G（OpenGL → D3D 约定）
//      · `--pack-mr`：roughness 灰度 → R=metallic(0) / G=roughness 双通道
//   2. DDS XOR 解密（原始 UKW .dds 使用 XOR 加密）
//
// 依赖说明（2026-12-01）：**不依赖 DirectXTex/Texconv**——解码用 stb_image，
// 编码只产出未压缩 R8G8B8A8（引擎 DDSLoader 已支持：掩码路径 → R8G8B8A8_UNORM；
// DX10 头路径 → 任意非 UNKNOWN 的 dxgiFormat，含 _SRGB）。
// ========================================================================

#include <string>
#include <vector>

namespace AssetTool {

/// 转换结果
struct TextureConvertResult {
    bool success = false;
    std::string error;
    // 转换信息（便于命令行输出/排查）
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t mipCount = 0;
    bool srgb = false;
};

/// 单个纹理的转换选项
struct TextureConvertOptions {
    /// sRGB 判定：Auto = 按文件名（_basecolor/_albedo/_diffuse → sRGB，其余线性）
    enum class SrgbMode { Auto, ForceSrgb, ForceLinear };

    bool generateMips = true;               ///< 生成完整 mip 链（否则 MipLevels=1，远处会闪烁）
    SrgbMode srgb = SrgbMode::Auto;         ///< 输出格式选 _SRGB 还是线性
    bool flipGreen = false;                 ///< 翻转法线 G 通道（OpenGL → D3D）
    bool flipGreenAuto = true;              ///< 文件名含 `_gl` 时自动翻转
    bool packMetallicRoughness = false;     ///< 打包为 MR：R=0（非金属）/G=roughness/B=0/A=255
    uint32_t maxMips = 0;                   ///< 0 = 全链；>0 = 限制层数
};

/// 按文件名推断 sRGB（供 Auto 模式与命令行一致）
bool IsSrgbByName(const std::string &fileName);

/// 转换单个 PNG/JPG 文件为 DDS（默认选项：生成 mip、_basecolor 自动 sRGB、`_gl` 自动翻 G）
TextureConvertResult ConvertPNGToDDS(const std::string &inputPath, const std::string &outputPath);

/// 带选项的转换
TextureConvertResult ConvertTextureToDDS(const std::string &inputPath, const std::string &outputPath,
                                         const TextureConvertOptions &options);

/// 批量转换目录下所有 PNG/JPG（递归，保持相对目录结构）
int BatchConvertPNGToDDS(const std::string &inputDir, const std::string &outputDir, std::string *outError = nullptr);

/// 批量转换（带选项）
int BatchConvertTextures(const std::string &inputDir, const std::string &outputDir,
                         const TextureConvertOptions &options, std::string *outError = nullptr);

/// XOR 解密 .dds 文件（原地解密），验证 DDS 魔数
/// 使用 key 0x0B7E7759（PowerUpKit 默认）
TextureConvertResult DecryptDDS(const std::string &filePath, const std::string &outputPath,
                                uint32_t xorKey = 0x0B7E7759);

/// 尝试解密 .dds，如果魔数已经是 "DDS " 则直接复制
TextureConvertResult DecryptOrCopyDDS(const std::string &inputPath, const std::string &outputPath,
                                      uint32_t xorKey = 0x0B7E7759);

} // namespace AssetTool
