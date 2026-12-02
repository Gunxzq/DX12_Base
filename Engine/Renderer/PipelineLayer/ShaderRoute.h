// ShaderRoute.h
#pragma once

#include <cstdint>
#include <string>

namespace DX12Engine::Renderer {

// ── 材质着色器类型（路由键） ──
enum class ShaderType : uint8_t {
    Unknown = 0,   // 未识别（fallback：按默认渲染路径）
    PBR,           // "PBR/Standard"
    PBR_ClearCoat, // "PBR/ClearCoat"
    NPR,           // "NPR/..."（预留）
    Skinned,       // "Skinned/..."（蒙皮，几何条件 requireSkinned 同时校验）
    Transparent,   // "Transparent/..."（透明，预留）
    Water,         // "Water/..."（预留）
    Billboard,     // "Billboard/..."（公告牌：VS 展开实例四边形，独立渲染器 billboard）
    Count
};

ShaderType ParseShaderType(const std::string &shader);

// ── 材质路由（shaderType → 渲染路径） ──
struct MaterialRoute {
    ShaderType shaderType;       // 路由键
    const char *renderer;        // 目标渲染器名（RendererRegistry 键：opaque/skinned/...）
    bool requireSkinned;         // 几何条件（硬）：要求 DxMeshFlag_Skinned（§2.6）
    const char *fallbackVariant; // 默认 PSO 变体（如 "gbuffer"），数据化后消费
};

const MaterialRoute *FindMaterialRoute(ShaderType type);

// ========================================================================
// 实现（header-only，避免新增 cpp 牵动 CMake）
// ========================================================================

inline ShaderType ParseShaderType(const std::string &shader) {
    // 大小写不敏感前缀匹配（system 中不能内存分配，避免 substr/tolower 临时对象）
    auto matchesHead = [&shader](const char *head) {
        size_t i = 0;
        for (; head[i] != '\0' && i < shader.size(); ++i) {
            char c = shader[i];
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c + 32);
            if (c != head[i])
                return false;
        }
        // head 已耗尽：要求剩余字符为空或以 '/' 分隔（避免 "pbrx" 误匹配 "pbr"）
        return head[i] == '\0' && (i == shader.size() || shader[i] == '/');
    };

    if (matchesHead("pbr"))
        return ShaderType::PBR;
    if (matchesHead("npr"))
        return ShaderType::NPR;
    if (matchesHead("skinned"))
        return ShaderType::Skinned;
    if (matchesHead("transparent"))
        return ShaderType::Transparent;
    if (matchesHead("water"))
        return ShaderType::Water;
    if (matchesHead("billboard"))
        return ShaderType::Billboard;
    return ShaderType::Unknown;
}

inline const MaterialRoute *FindMaterialRoute(ShaderType type) {
    static const MaterialRoute kRoutes[] = {
        {ShaderType::PBR, "opaque", false, "gbuffer"},
        {ShaderType::PBR_ClearCoat, "opaque", false, "gbuffer"},
        {ShaderType::NPR, "opaque", false, "gbuffer"}, // 预留：后续独立 NPR 变体
        {ShaderType::Skinned, "skinned", true, "gbuffer"},
        {ShaderType::Transparent, "transparent", false, nullptr}, // 预留：TransparentRenderer
        {ShaderType::Water, "water", false, nullptr},             // 预留：WaterRenderer
        {ShaderType::Billboard, "billboard", false, nullptr},     // BillboardRenderer（VS 展开实例四边形）
    };
    for (const auto &r : kRoutes) {
        if (r.shaderType == type)
            return &r;
    }
    return nullptr;
}

} // namespace DX12Engine::Renderer
