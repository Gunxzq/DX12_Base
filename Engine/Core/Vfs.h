#pragma once
#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

// ============================================================================
// Vfs — 虚拟路径 + 只读挂载表（2026-12-05，阶段 1）
//
// 定位（对应 Docs 讨论结论）：路径解析的基准由「容器文件 / 挂载表」决定，
//   引擎不再靠散落的 `contentRoot + "/" + path` 硬拼。本文件只提供**解析原语**，
//   **不接管任何既有调用点**（阶段 1 只新增 + bootstrap 注入一次挂载）。
//
// 三条解析规则（后续写进 Schemas/*.schema.json 的路径字段说明）：
//   1. `ref` 是盘符/UNC 绝对物理路径 → 原样（归一化）；
//   2. `ref` 以 '/' 开头 → 虚拟路径，按挂载表最长前缀匹配 → 物理目录 + 余下部分；
//   3. 其他 → 相对 `base`（容器所在目录；`base` 可为物理绝对目录或虚拟目录）。
// ============================================================================

namespace DX12Engine::Core::Vfs {

namespace Detail {

struct MountPoint {
    std::string VirtualPrefix; // 归一化：无前导 '/'，非空时以 '/' 结尾（"" = 虚拟根）
    std::string PhysicalDir;   // 归一化的物理绝对目录
};

inline std::shared_mutex &MountLock() {
    static std::shared_mutex lock;
    return lock;
}

inline std::vector<MountPoint> &MountTable() {
    static std::vector<MountPoint> table;
    return table;
}

/// 归一化物理路径：优先 canonical（存在则消除 `..`/符号链接），失败降级 lexical；统一正斜杠。
inline std::string NormalizePhysical(const std::string &path) {
    if (path.empty())
        return path;
    std::error_code ec;
    auto canon = std::filesystem::weakly_canonical(std::filesystem::path(path), ec);
    if (!ec && !canon.empty())
        return canon.generic_string();
    return std::filesystem::path(path).lexically_normal().generic_string();
}

/// 归一化虚拟前缀：去掉所有前导 '/'；空串代表虚拟根；非空时补齐结尾 '/'。
inline std::string NormalizePrefix(std::string_view prefix) {
    size_t begin = 0;
    while (begin < prefix.size() && (prefix[begin] == '/' || prefix[begin] == '\\'))
        ++begin;
    std::string out(prefix.substr(begin));
    for (auto &c : out) {
        if (c == '\\')
            c = '/';
    }
    if (!out.empty() && out.back() != '/')
        out.push_back('/');
    return out;
}

/// 调用方须已持有 MountLock（读锁）。最长前缀匹配 → 物理目录 + 余下部分。
inline std::string ResolveVirtualLocked(const std::string &virtualPath) {
    std::string key = virtualPath;
    for (auto &c : key) {
        if (c == '\\')
            c = '/';
    }
    const MountPoint *best = nullptr;
    for (const auto &mp : MountTable()) {
        if (key.compare(0, mp.VirtualPrefix.size(), mp.VirtualPrefix) != 0)
            continue;
        if (!best || mp.VirtualPrefix.size() > best->VirtualPrefix.size())
            best = &mp;
    }
    if (!best) // 未挂载：保持原样（归一化只做词法处理），不擅自拼盘符
        return NormalizePhysical(key);
    const std::string rest = key.substr(best->VirtualPrefix.size());
    return NormalizePhysical((std::filesystem::path(best->PhysicalDir) / rest).string());
}

/// 调用方须已持有 MountLock（读锁）。物理绝对目录 → 虚拟前缀（最长匹配）；未命中返回归一化物理路径。
inline std::string ToVirtualLocked(const std::string &physicalPath) {
    std::string norm = NormalizePhysical(physicalPath);
    const MountPoint *best = nullptr;
    for (const auto &mp : MountTable()) {
        if (mp.PhysicalDir.empty())
            continue;
        std::string root = mp.PhysicalDir;
        if (!root.empty() && root.back() != '/')
            root.push_back('/');
        if (norm.compare(0, root.size(), root) == 0) {
            if (!best || mp.PhysicalDir.size() > best->PhysicalDir.size())
                best = &mp;
        } else if (norm == mp.PhysicalDir) {
            if (!best || mp.PhysicalDir.size() > best->PhysicalDir.size())
                best = &mp;
        }
    }
    if (!best) // 不在任何挂载下（如外部盘符文件）：保留物理绝对路径，避免造出无法回查的虚拟路径
        return norm;
    std::string rest = norm.substr(best->PhysicalDir.size());
    while (!rest.empty() && (rest.front() == '/' || rest.front() == '\\'))
        rest.erase(rest.begin());
    return "/" + best->VirtualPrefix + rest; // VirtualPrefix 非空时自带结尾 '/'
}

} // namespace Detail

/// 注册挂载：`virtualPrefix` → `physicalDir`（bootstrap 注入一次；同前缀重复注册即替换）。
///   `virtualPrefix` 为空串 = 虚拟根（本项目的约定：虚拟根 = 项目根）。
///   物理目录必须非空，否则忽略（0 地址/空路径不得当合法值用，见项目规则 #33）。
inline void Mount(std::string_view virtualPrefix, const std::string &physicalDir) {
    if (physicalDir.empty())
        return;
    Detail::MountPoint mp{Detail::NormalizePrefix(virtualPrefix), Detail::NormalizePhysical(physicalDir)};
    std::unique_lock lock(Detail::MountLock());
    auto &table = Detail::MountTable();
    for (auto &existing : table) {
        if (existing.VirtualPrefix == mp.VirtualPrefix) {
            existing.PhysicalDir = std::move(mp.PhysicalDir);
            return;
        }
    }
    table.push_back(std::move(mp));
}

/// 解析引用 → 归一化绝对物理路径。
///   @param ref  引用串（容器内的相对路径 / 虚拟路径 / 绝对路径）
///   @param base 相对基准：空 = 无从解析（按词法归一后返回）；
///               物理绝对目录 = 直接拼接；其他 = 当作**虚拟目录**，走挂载表
inline std::string Resolve(std::string_view ref, std::string_view base = {}) {
    if (ref.empty())
        return {};

    const std::filesystem::path refPath{std::string(ref)};
    // 规则 1：绝对物理路径（含 UNC）
    if (refPath.is_absolute())
        return Detail::NormalizePhysical(refPath.string());
    // 形如 "C:foo" 的盘符相对形式：不当作虚拟/相对引用，避免被误拼到 base 后面
    if (refPath.has_root_name())
        return Detail::NormalizePhysical(refPath.string());

    // 规则 2：虚拟路径（前导 '/'）。注意 Windows 下 "/x" 的 is_absolute() 为 false，正落此分支
    if (ref.front() == '/' || ref.front() == '\\') {
        const std::string virtualPath{ref.substr(1)};
        std::shared_lock lock(Detail::MountLock());
        return Detail::ResolveVirtualLocked(virtualPath);
    }

    // 规则 3：相对 base
    if (base.empty())
        return Detail::NormalizePhysical(refPath.string());

    const std::filesystem::path basePath{std::string(base)};
    if (basePath.is_absolute())
        return Detail::NormalizePhysical((basePath / refPath).string());

    // base 是虚拟目录
    std::string virtualPath{base};
    if (virtualPath.back() != '/' && virtualPath.back() != '\\')
        virtualPath.push_back('/');
    virtualPath.append(ref);
    std::shared_lock lock(Detail::MountLock());
    return Detail::ResolveVirtualLocked(virtualPath);
}

/// 强制按虚拟路径解析（跳过规则 1/3；诊断与自检用）。
inline std::string ResolveVirtual(std::string_view virtualPath) {
    std::shared_lock lock(Detail::MountLock());
    return Detail::ResolveVirtualLocked(std::string(virtualPath));
}

/// 以**虚拟根**为基准解析：等价旧 `Root + 相对路径` 口径（本项目虚拟根 = 项目根）。
///   与 `Resolve` 的差别只在规则 2 的判定放宽：不带前导 '/' 的相对串也直接进挂载表，
///   因为调用方传的本就是"相对虚拟根"的路径（如 `Content/Textures/x.dds`、`Content/Renderers/a.json`）。
///   绝对/盘符路径仍按物理路径归一化，不会被挂载表改写。
inline std::string ResolveFromRoot(std::string_view path) {
    if (path.empty())
        return {};
    const std::filesystem::path p{std::string(path)};
    if (p.is_absolute() || p.has_root_name())
        return Detail::NormalizePhysical(p.string());
    std::string virtualPath{path};
    if (!virtualPath.empty() && (virtualPath.front() == '/' || virtualPath.front() == '\\'))
        virtualPath.erase(virtualPath.begin());
    std::shared_lock lock(Detail::MountLock());
    return Detail::ResolveVirtualLocked(virtualPath);
}

/// 物理绝对路径 → 虚拟绝对路径（如 `D:/proj/Content/x` → `/Content/x`）。
///   用于"解析器归一化"：资产描述在内存里统一存虚拟绝对形式，既可直接交给下游，
///   也能原样写回资产文件（可移植，不会把本机盘符固化进 JSON）。
///   不在任何挂载下的路径原样返回归一化物理形式 —— 不造无法回查的虚拟路径。
inline std::string ToVirtual(const std::string &physicalPath) {
    if (physicalPath.empty())
        return {};
    std::shared_lock lock(Detail::MountLock());
    return Detail::ToVirtualLocked(physicalPath);
}

/// 解析 + 转虚拟绝对：`Resolve` 的"规范化输出"版本（解析器归一化专用）。
inline std::string ResolveToVirtual(std::string_view ref, std::string_view base = {}) {
    const std::string abs = Resolve(ref, base);
    if (abs.empty())
        return abs;
    return ToVirtual(abs);
}

/// 挂载表快照（仅用于启动日志 / 诊断，形如 `"" -> D:/project/DX12_Base`）。
inline std::string DescribeMounts() {
    std::shared_lock lock(Detail::MountLock());
    std::string out;
    for (const auto &mp : Detail::MountTable()) {
        if (!out.empty())
            out.append(", ");
        out.append("\"").append(mp.VirtualPrefix).append("\" -> ").append(mp.PhysicalDir);
    }
    return out;
}

} // namespace DX12Engine::Core::Vfs
