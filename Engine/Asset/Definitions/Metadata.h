#pragma once

#include <cstdint>
#include <string>

// ============================================================================
// Metadata — 所有资产共用的元数据块（在序列化定义中）
//
// 设计要点：
//   - **轻量 POD 头**：只依赖 <cstdint>/<string>，让骨架 / 剪辑等资源头可以直接包含，
//     不必被迫拉入 nlohmann（json 适配器见 SerializationTypes.h）。
//   - 每个资产文件都应带一个 `metadata` 块；缺键一律保留默认值（规则 31 容错），
//     但结构体字段是**必备部分**，不因旧文件缺失而消失。
//   - 字段语义：
//       version      资产**内容**版本（可选；各格式的**格式**版本仍写顶层 `version`）
//       name         资产显示名（可与文件名不同）
//       description  说明
//       hash         内容 hash（工具链填充，加载时可为空）
//       baseURL      容器内引用路径的虚拟目录前缀（解析规则见 Core/Vfs.h）
//       source       源文件路径（工具链回填，如 FBX/x 文件）
//       sourceFormat 源格式标识（如 hod / ani / fbx / gltf）
// ============================================================================

namespace DX12Engine::Resource {

struct Metadata {
    uint32_t version = 1;
    std::string name;
    std::string description;
    std::string hash;
    std::string baseURL;
    std::string source;
    std::string sourceFormat;
};

} // namespace DX12Engine::Resource
