#pragma once

#include "ECS/Core/Registry.h"
#include "Renderer/Core/LODSystem.h"
#include "Renderer/World/Runtime/CullingLayer/CullData.h"
#include "Renderer/World/Runtime/CullingLayer/CullingUtil.h"
#include "Renderer/FrameResources/FrameResourceTypes.h" // InstanceData（统一实例结构）
#include "Renderer/PipelineLayer/RenderSlotCache.h"           // 桶消费（规则 24）
#include "Renderer/RenderItemBuilder/OpaqueRenderItemBuilder.h" // OpaqueIndirectCommand（56B 间接命令）
#include <cstdint>
#include <d3d12.h>
#include <unordered_map>
#include <vector>

namespace DX12Engine::Resource {
class GeometryResourceManager;
class MaterialManager;
} // namespace DX12Engine::Resource

namespace DX12Engine::Renderer {

class FrameResourceManager;

// ============================================================================
// ShadowRenderItemBuilder — 阴影投射者的独立渲染项构建器（2026-12-03 恢复）
//
// 为什么需要独立构建器（而不是复用 OpaqueRenderItemBuilder 的 CullData/命令流）：
//   不透明构建器按【材质子网格区间】切命令（BatchKey 含 startIndex/indexCount），因为主渲染
//   需要按材质切 PSO/材质段；而阴影是**深度-only，无材质语义**，按子网格切开是纯开销，
//   且历史上已踩过坑（`Docs/bugs/BugFix_ShadowMap_SubMeshSplit_StaticArgs.md`：
//   "建筑物本体的阴影和建筑物顶部的阴影割裂分离"）。
//   因此本构建器每【几何】只产出一条**整索引区间**命令（startIndex=0 / indexCount=mesh 总索引），
//   实例每实体一条（同实体多材质槽去重），作为独立段追加进全局 CullData / 命令缓冲。
//
// 与多构建器的关系（S7 通行准则：输入共享、输出每视口独立）：
//   - 本构建器的产物作为**追加段**进入 EditorFrameAccumFlatten 的合并缓冲；
//   - 段内命令索引（CullData.groupId）不变，全局命令索引由批次段表 [seg] 换算（CS 阶段一）；
//   - 源实例段：本段实例在 FrameSync 合并时排在 opaque / billboard 之后，
//     CullData.srcSlot 加全局前缀；
//   - 阴影 pass 按段表区间消费**本段命令**（不再吃不透明构建器的子网格切段）。
//
// 剔除语义：**不做 CPU 侧视锥/距离剔除**——光源视锥可见而主相机不可见的投射者必须入影
//   （S7 §2.1 关键正确性）；可见性完全交给 GPU 三阶段剔除（光源视口 view1）。
// ============================================================================
class ShadowRenderItemBuilder {
public:
    ShadowRenderItemBuilder(FrameResourceManager *frameResources, Resource::GeometryResourceManager *geometryManager);

    /// 材质槽桶缓存（规则 24：只消费 "opaque" 桶——投射者 ∈ 不透明实体）
    void SetRenderSlotCache(RenderSlotCache *cache) { m_cache = cache; }
    /// LOD 选择（与不透明构建器同口径，避免阴影与本体 LOD 不一致导致的嵌合误差）
    void SetLODSystem(const LODSystem *system) { m_lodSystem = system; }
    void SetCameraPos(const DirectX::XMFLOAT3 &pos) { m_cameraPos = pos; }
    /// 阴影正交盒半宽（世界单位，来自 LightManager::GetShadowDistance）。
    /// 2026-12-03：盒改为跟随相机且很小（默认 60）→ 盒外投射体对画面无贡献，
    ///   构建期按「盒对角半径 + 实体包围半径」剔除，避免把远处几何画进影子图。
    void SetShadowCullRadius(float halfRange) { m_shadowCullRadius = halfRange; }
    /// 雾的最大可见距离（m，0 = 禁用）：雾完全遮蔽的远处投射体不必进阴影图。
    /// 与解析雾的 falloff 同源（FogManager::GetMaxViewDistance），"雾吞掉多远，阴影视锥就收到多远"。
    void SetMaxViewDistance(float distance) { m_maxViewDistance = distance; }
    /// 上帧被雾距离裁掉的投射体数量（可观测：与进入阴影段的实例数对照即可看出收益）
    uint32_t GetFogCulledCount() const { return m_fogCulledCount; }

    /// 本构建器命令在全局命令缓冲中的段起始偏移（FrameSync 拼段表后回填）
    void SetGlobalCommandOffset(uint32_t offset) { m_globalCommandOffset = offset; }
    uint32_t GetGlobalCommandOffset() const { return m_globalCommandOffset; }

    const std::vector<CullingLayer::CullData> &GetCullData() const { return m_cullData; }
    const std::vector<OpaqueIndirectCommand> &GetCommands() const { return m_commands; }
    const std::vector<InstanceData> &GetInstances() const { return m_instances; }

    /// 每帧构建（PreRender 阶段，Worker 线程）
    void BuildIndirect();

    const char *GetName() const { return "ShadowRenderItemBuilder"; }

private:
    FrameResourceManager *m_frameResourceManager = nullptr;
    Resource::GeometryResourceManager *m_geometryManager = nullptr;

    RenderSlotCache *m_cache = nullptr;
    const LODSystem *m_lodSystem = nullptr;
    DirectX::XMFLOAT3 m_cameraPos = {};
    float m_shadowCullRadius = 0.0f; // 0 = 不做阴影盒剔除（半宽由 EditorBuilderUpload 每帧挂载）
    float m_maxViewDistance = 0.0f;  // 0 = 不做雾距离裁剪（取自 FogManager::GetMaxViewDistance）
    uint32_t m_fogCulledCount = 0;   // 上次构建被雾距离裁掉的投射体数（可观测）

    // ── 间接绘制产物（作为独立段追加）──
    std::vector<CullingLayer::CullData> m_cullData; // CS 剔除输入（groupId = 段内命令索引）
    std::vector<OpaqueIndirectCommand> m_commands;  // 每几何一条（整索引区间）
    std::vector<InstanceData> m_instances;          // 源实例段（每实体一条）

    // 跨帧复用容量的索引表（避免每帧重新分配；clear 不释放 bucket）
    std::unordered_map<uint32_t, uint32_t> m_geoToCmd;     // geometry.index → 段内命令索引
    std::unordered_map<uint64_t, uint32_t> m_entityToInst; // (entity|geometry) → 段内实例序号（去重）

    uint32_t m_globalCommandOffset = 0;
};

} // namespace DX12Engine::Renderer
