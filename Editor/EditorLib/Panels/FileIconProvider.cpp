#include "FileIconProvider.h"
#include <cctype>
#include <cstdint>

// ========================================================================
// 扩展名 → 图标种类（**编辑器本地枚举**，2026-12-06）
//   为什么不再用 CORE 的 AssetType：AssetType 只是"后缀 → 分类"的展示标签，
//   不参与任何分派（分派靠 loader 注册表的后缀键），作为 CORE 概念会限制灵活性 →
//   已按定案从 CORE 舍弃。图标是编辑器 UI 需求，在编辑器里自持一份即可：
//   新增资产类型时只改这里，不动引擎头文件。
// ========================================================================
namespace {

enum class FileIconKind : uint8_t {
    Unknown = 0,
    Texture,
    Mesh,
    Material,
    Skeleton,
    Animation,
    Character,
    Scene,
    Terrain,
};

FileIconKind ExtensionToIconKind(const std::string &ext) {
    // 统一转小写比较
    std::string lower;
    lower.reserve(ext.size());
    for (char c : ext)
        lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    if (lower == ".dds" || lower == ".png" || lower == ".jpg" || lower == ".jpeg")
        return FileIconKind::Texture;
    if (lower == ".dxmesh" || lower == ".obj")
        return FileIconKind::Mesh;
    if (lower == ".material")
        return FileIconKind::Material;
    if (lower == ".bone")
        return FileIconKind::Skeleton;
    if (lower == ".anim")
        return FileIconKind::Animation;
    if (lower == ".character")
        return FileIconKind::Character;
    if (lower == ".scene")
        return FileIconKind::Scene;

    // 未知扩展名 → 走 default
    return FileIconKind::Unknown;
}

} // namespace

// ========================================================================
// 文件类型 → 颜色 + 图标
// ========================================================================
FileIconInfo GetFileIconInfo(const std::string &extension, bool isDirectory) {
    // 目录单独处理（不是资产类型）
    if (isDirectory) {
        return {IM_COL32(80, 70, 40, 220),
                "\xee\xb0\x97", // \uec17 文件夹图标
                "\xee\xb0\x97"};
    }

    switch (ExtensionToIconKind(extension)) {
    case FileIconKind::Texture:
        return {IM_COL32(60, 100, 80, 200),
                nullptr, // 预留缩略图
                "T"};

    case FileIconKind::Mesh:
        return {IM_COL32(80, 80, 120, 200),
                nullptr, // 预留缩略图
                "M"};

    case FileIconKind::Material:
        return {IM_COL32(100, 60, 80, 200), // 紫褐色
                "\xee\xae\x91",             // \ueb91 通用文件图标
                "\xee\xae\x91"};

    case FileIconKind::Scene:
        return {IM_COL32(120, 100, 40, 200), // 金色
                "\xee\xae\x91",              // \ueb91 通用文件图标
                "\xee\xae\x91"};

    case FileIconKind::Skeleton:
        return {IM_COL32(100, 90, 130, 200), // 青紫色（骨骼）
                "\xee\xae\x91",              // \ueb91 通用文件图标
                "S"};

    case FileIconKind::Animation:
        return {IM_COL32(140, 90, 50, 200), // 橙褐色（动画）
                "\xee\xae\x91",             // \ueb91 通用文件图标
                "A"};

    case FileIconKind::Character:
        return {IM_COL32(70, 110, 130, 200), // 蓝青色（角色）
                "\xee\xae\x91",              // \ueb91 通用文件图标
                "C"};

    case FileIconKind::Terrain:
        return {IM_COL32(60, 120, 60, 200), // 草绿色
                "\xee\xae\x91",             // \ueb91 通用文件图标
                "\xee\xae\x91"};

    default:
        return {IM_COL32(80, 80, 100, 200),
                "\xee\xae\x91", // \ueb91 通用文件图标
                "\xee\xae\x91"};
    }
}
