#pragma once

// ============================================================================
// CharacterConstructData — **角色构建产物**（2026-12-05 新增）
//
// 用户定案：**关心装配的对象自行处理自己的装配**，传递的数据结构也只有自己那一份 ——
//   角色不借用场景的产物结构。事件仍是同一个 `GeneratorTaskCompleteEvent`，
//   消费方（`CharacterEditor::OnConstructReady`）按 `genType` / `taskId` 判断是否由自己处理。
//
// 与场景产物的关系：**零依赖**。两者只共用 `Scene/ConstructIdentity.h` 里的机制
//   （genType / IntegrationTarget / payload 与 key 编码），不共用结构、不互相 include。
//
// 刻意**不含**场景专属段（角色不产生、也不需要）：
//   天空盒 / 水系 waterBlocks / 块划分 blockConfig / 世界范围 worldConfig /
//   场景文件路径 sceneFilePath / 编辑器导出记账 originalDependencies·originalMaterials·baseURL。
//   角色是"往既有世界追加一个实体"，写进这些字段等于把场景语义塞给角色。
//
// 产物生命周期：编排器主线程产出 → 存 SharedDataStore → 发事件 → 角色编辑器取走装配 → 失效。
// ============================================================================

#include "Asset/IO/Loader/SceneDescription.h" // EntityDesc（资产模型；**非**场景描述本体）
#include "Renderer/Material/MaterialHandle.h" // MaterialHandle（matMap 的值）
#include "Resource/Struct/GeometryHandle.h"   // GeometryHandle（geoMap 的值）
#include "Scene/CharacterDescription.h"       // CharacterEnvironment（角色自己的环境）
#include "Scene/ConstructIdentity.h"          // IntegrationTarget / MakeConstructKey
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Scene {

struct CharacterConstructData {
    // --------------------------------------------------------------------
    // 身份（消费方据此判断"是否由我处理" + 取产物）
    // --------------------------------------------------------------------
    /// 角色名（`.character` 的实体名；消费端日志用）
    std::string name;

    /// 产出方身份：由 `CharacterTaskOrchestrator` 写入 `GENERATOR_TYPE_CHARACTER_CONSTRUCTOR`
    ///   （该常量留在角色编排器头里；本文件不引用它，避免数据头依赖编排器头）
    uint32_t genType = 0;
    uint32_t taskId = 0; ///< 本次构建票号（事件 payload 低位）

    /// 归属会话（非 0 → 实体落在该会话自己的 World）
    uint64_t ownerSessionId = 0;

    // --------------------------------------------------------------------
    // 装配输入（编排器准备，消费方装配成 ECS）
    // --------------------------------------------------------------------
    std::vector<Resource::EntityDesc> entities;                       ///< 角色通常只有 1 个实体
    std::unordered_map<std::string, Resource::GeometryHandle> geoMap; ///< 几何 key → 句柄
    std::unordered_map<std::string, Resource::MaterialHandle> matMap; ///< 材质 key → 句柄

    /// 角色自带的构建环境（只有环境光；合成侧 `EnsureDefaultAmbient` 已兜底）
    ///   装配侧把它交给装配/环境写入，**不**写全局渲染状态（雾/天气/HDR 归场景）
    CharacterEnvironment environment;
};

} // namespace DX12Engine::Scene
