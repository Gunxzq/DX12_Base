#pragma once

// ============================================================================
// SceneConstructData — **场景构建产物**（2026-12-05 明确化）
//
// 用户定案（本轮）：
//   ① 所有编排器完成后发的事件名称**完全相同**（`GeneratorTaskCompleteEvent`），只是负载不同；
//      消费方从负载里的身份字段（genType / taskId）判断"这是不是我要处理的"。
//      → 身份与编码留在 `Scene/ConstructIdentity.h`（机制层），不在本文件重复。
//   ② `SceneWorldConstructData` 这个"通用契约里的场景可选段"取消 —— 场景就该有**自己完整的一份**，
//      不再出现"通用段 + `std::optional<场景段>`"的双层结构。
//   ③ 角色有自己的 `CharacterConstructData`（`Scene/CharacterConstructData.h`），两者**互不引用**。
//   ④ 预览侧本次不动。
//
// 所以本结构只为场景服务：`.scene` / `.scene.json` 是全仓唯一带这些语义的输入
//   （天空盒 / 水系 / 块划分 / 空间索引 / 场景文件路径 / 编辑器导出记账）。
//
// 产物生命周期：编排器主线程产出 → 存 SharedDataStore（key = MakeConstructKey(genType, taskId)）
//   → 发事件 → 消费方（场景编辑器 / Game 端场景管理）取走后装配成 ECS 实体 → 此后无运行时价值
//   （渲染管线不读它，渲染只读装配后的 ECS 组件与资源管理器句柄）。
// ============================================================================

#include "Asset/IO/Loader/SceneDescription.h" // EntityDesc / SceneEnvironment / SkyboxDesc / EnvironmentDesc / WaterBlockDesc / BlockConfigDesc / WorldConfigDesc / SceneDependencies / MaterialDesc
#include "Renderer/Material/MaterialHandle.h" // MaterialHandle（matMap 的值）
#include "Resource/Core/GpuHandlePool.h"      // GpuResourceHandle（天空盒纹理句柄）
#include "Resource/Struct/GeometryHandle.h"   // GeometryHandle（geoMap 的值、天空盒几何句柄）
#include "Scene/ConstructIdentity.h"          // IntegrationTarget / MakeConstructKey / GENERATOR_TYPE_SCENE_CONSTRUCTOR
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Scene {

struct SceneConstructData {
    // --------------------------------------------------------------------
    // 身份（消费方据此判断"是否由我处理" + 取产物）
    // --------------------------------------------------------------------
    std::string sceneName; ///< 场景名（消费端日志 / Tab 匹配）

    uint32_t genType = GENERATOR_TYPE_SCENE_CONSTRUCTOR; ///< 产出方身份（事件 payload 高位）
    uint32_t taskId = 0;                                 ///< 本次构建票号（事件 payload 低位）

    /// 归属会话（0 = 非会话构建，如默认场景 / Game 端世界）
    uint64_t ownerSessionId = 0;

    // --------------------------------------------------------------------
    // 装配输入（编排器准备，消费方装配成 ECS）
    // --------------------------------------------------------------------
    std::vector<Resource::EntityDesc> entities;
    std::unordered_map<std::string, Resource::GeometryHandle> geoMap; ///< 几何 key → 句柄
    std::unordered_map<std::string, Resource::MaterialHandle> matMap; ///< 材质 key → 句柄

    /// 场景环境（静态实体烘焙 precomputed / entityMotionPolicy 也在这里，装配侧消费）
    Resource::SceneEnvironment sceneEnvironment;

    // --------------------------------------------------------------------
    // 场景环境落地（全局 Manager / SceneManager 消费）
    // --------------------------------------------------------------------
    std::optional<Resource::SkyboxDesc> skybox;           ///< → SkyboxManager / SceneManager
    std::optional<Resource::EnvironmentDesc> environment; ///< 环境光等 → SceneManager

    /// 天空盒 GPU 资源句柄（Tab 切换 / 会话重建时复用；无天空盒时为空句柄）
    Resource::GpuResourceHandle skyboxTextureHandle;
    Resource::GeometryHandle skyboxGeometryHandle;

    // --------------------------------------------------------------------
    // 水系（邻接 Sea 合并 —— 程序化水面四边形）
    // --------------------------------------------------------------------
    std::vector<Resource::WaterBlockDesc> waterBlocks;

    // --------------------------------------------------------------------
    // 剔除配置（场景级）
    // --------------------------------------------------------------------
    /// 块划分配置（UE World Partition 模式：JSON 显式配置或加载时按实体世界范围推导）
    std::optional<Resource::BlockConfigDesc> blockConfig;
    /// 空间索引世界范围（OctreeSystem：JSON 显式配置或加载时按实体 worldBounds 推导）
    std::optional<Resource::WorldConfigDesc> worldConfig;

    /// 原始场景文件路径（消费端按它匹配已打开的场景 Tab）
    std::string sceneFilePath;

    Resource::SceneDependencies originalDependencies;
    std::unordered_map<std::string, Resource::MaterialDesc> originalMaterials;
    std::string baseURL;
};

} // namespace DX12Engine::Scene
