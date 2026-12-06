#pragma once

#include "Common/Frustum.h"
#include "ECS/Core/Registry.h"
#include "IRenderItemBuilder.h"
#include "OpaqueRenderItem.h"
#include "Renderer/Core/LODSystem.h"
#include "Renderer/PipelineLayer/RenderSlotCache.h"
#include "TRenderQueue.h"
#include "World/Runtime/CullingLayer/CullData.h"
#include "World/Runtime/CullingLayer/CullingUtil.h"
#include <d3d12.h>

// 前向声明
namespace DX12Engine::Resource {
class GeometryResourceManager;
class MaterialManager;
class TextureManager;
} // namespace DX12Engine::Resource

// 2026-08-21 ECS→实例池同步：WorldController 前向声明（嵌套命名空间类型需先声明命名空间——
// 否则 `class DX12Engine::World::WorldController` 解析失败 C3083/C2039）
namespace DX12Engine::World {
class WorldController;
} // namespace DX12Engine::World

namespace DX12Engine::CullingLayer {
struct CullData;
}

namespace DX12Engine::Renderer {

class FrameResourceManager;

#pragma pack(push, 1)
struct OpaqueIndirectCommand {
    D3D12_VERTEX_BUFFER_VIEW vbView;       // 16B（offset 0）
    D3D12_INDEX_BUFFER_VIEW ibView;        // 16B（offset 16）
    uint32_t startInst;                    // 4B（offset 32——CONSTANT 读值 1 → b4 gStartInstance，唯一偏移通道）
    D3D12_DRAW_INDEXED_ARGUMENTS drawArgs; // 20B（offset 36——Draw 必须最后，CREATECOMMANDSIGNATURE #743）
                                           // 注：pack(1) 下 16+16+4=36，故 drawArgs 起点是 36
};
#pragma pack(pop)

static_assert(sizeof(OpaqueIndirectCommand) == 56,
              "OpaqueIndirectCommand must be 56B (16 VBV + 16 IBV + 4 CONST + 20 DRAW_INDEXED) "
              "for ExecuteIndirect 8B-aligned VBV/IBV (ArgumentBufferOffset = offset × 56B)");

struct OpaqueCullOutputBuffer {
    OpaqueIndirectCommand commands[]; // 微操作数据包（变长，尾部柔性数组；无头部——紧凑）
};

/// 构建 OpaqueIndirectCommand 对应的命令签名描述（渲染器 CreateCommandSignature 时调用）
inline D3D12_COMMAND_SIGNATURE_DESC BuildOpaqueIndirectCommandSignatureDesc() {
    // 2026-11-02 回退说明：本机驱动下 SV_InstanceID **不包含** StartInstanceLocation
    // （Docs/todos/archived/InstanceCulling_L2c_Todo.md §7.4 已有两次实测结论，
    //   本轮"标准模式"再验一次，画面错乱更严重）→ 偏移必须经命令签名 CONSTANT 送进
    //   b4 cbInstanceStart.gStartInstance，由 VS 显式叠加；StartInstanceLocation 保持 0。
    static D3D12_INDIRECT_ARGUMENT_DESC s_argDescs[4] = {};
    s_argDescs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
    s_argDescs[0].VertexBuffer.Slot = 0; // VB slot 0（对齐旧流程 IASetVertexBuffers(0, 1, &vbView)）
    s_argDescs[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW;
    s_argDescs[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    s_argDescs[2].Constant.RootParameterIndex = 4;                  // 根签名 slot 4（InstanceStart Constants32）
    s_argDescs[2].Constant.Num32BitValuesToSet = 1;                 // startInst
    s_argDescs[3].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED; // Draw 必须最后（#743）

    D3D12_COMMAND_SIGNATURE_DESC desc{};
    desc.ByteStride = sizeof(OpaqueIndirectCommand); // 56B（VBV/IBV/CONSTANT/DRAW_INDEXED）
    desc.NumArgumentDescs = 4;
    desc.pArgumentDescs = s_argDescs;
    desc.NodeMask = 0;
    return desc;
}

class OpaqueRenderItemBuilder : public TRenderItemBuilder<TRenderQueue<OpaqueRenderItem>> {
public:
    OpaqueRenderItemBuilder(FrameResourceManager *frameResources, Resource::MaterialManager *materialManager,
                            Resource::TextureManager *textureManager);

    /// 设置视锥体（粗筛后的精确筛选，§4.1d：CulledSet 仅八叉树粗筛，Builder 内部仍需视锥精筛）
    /// 2026-11-02 修复（画面闪烁根因）：此前只保存指针，而调用方传的是 PreRender 阶段 lambda 内的
    /// **栈上局部 Frustum**，lambda 返回后立即析构 → m_frustum 悬垂 → 构建器读到已销毁栈帧的残留，
    /// 平面距离出现 -1e13 ~ -1e22 量级的垃圾值 → 逐实体随机判定可见/不可见 → 闪烁且每次运行不同。
    /// 现改为持有一份副本，指针指向自家成员，调用方无需改动。
    void SetFrustum(const Frustum *frustum) {
        if (frustum) {
            m_frustumStorage = *frustum;
            m_frustum = &m_frustumStorage;
        } else {
            m_frustum = nullptr;
        }
    }
    void SetCameraPos(const DirectX::XMFLOAT3 &pos) { m_cameraPos = pos; }
    /// 雾的最大可见距离（m，0 = 禁用）。2026-12-03：只在 CPU 侧对**显式声明可见距离**
    /// （`transform.cullDistance > 0`）的对象做 `min(cullDistance, 本值)` 收紧；
    /// 没有 cullDistance 的连续几何（地形/map 块/程序化地面/水）**不参与**，避免被雾剔出空洞。
    void SetMaxViewDistance(float distance) { m_maxViewDistance = distance; }
    void SetLODSystem(const LODSystem *system) { m_lodSystem = system; }
    void SetGeometryManager(Resource::GeometryResourceManager *geoMgr) { m_geometryManager = geoMgr; }
    void SetRenderSlotCache(RenderSlotCache *cache) { m_cache = cache; }

    void SetWorldController(DX12Engine::World::WorldController *worldCtl) { m_worldCtl = worldCtl; }

    /// 静态 batch 持久缓冲缓存（跨帧驻留；key = staticKey 见 BuildTyped）

    // 临时批次数据（FrameSync 统一上传用）
    struct PendingBatch {
        std::vector<InstanceData> instances;
        uint32_t queueIndex;
    };
    std::vector<PendingBatch> &GetPendingBatches() { return m_pendingBatches; }
    uint32_t Count(ECS::Registry &registry);

    void BuildTyped(ECS::Registry &registry, TRenderQueue<OpaqueRenderItem> &outQueue) override;
    void BuildOpaqueRenderItemIndirect();

    const std::vector<CullingLayer::CullData> &GetIndirectCullData() const { return m_indirectCullData; }
    const std::vector<OpaqueIndirectCommand> &GetIndirectDrawCommands() const { return m_indirectDrawCommands; }

    // 2026-08-18 无桶流程：全局批次命令偏移（FrameSync 合并时前缀和回填——多构建器并行时本构建器
    // 命令在大缓冲区中的起始命令索引；渲染器 ExecuteIndirect ArgumentBufferOffset = offset × 56B）
    void SetGlobalCommandOffset(uint32_t offset) { m_globalCommandOffset = offset; }
    uint32_t GetGlobalCommandOffset() const { return m_globalCommandOffset; }

private:
    FrameResourceManager *m_frameResourceManager;
    Resource::MaterialManager *m_materialManager;
    Resource::TextureManager *m_textureManager;
    Resource::GeometryResourceManager *m_geometryManager = nullptr;

    Frustum m_frustumStorage{};         // SetFrustum 的持久副本（避免保存调用方栈上地址）
    const Frustum *m_frustum = nullptr; // 指向 m_frustumStorage（或 nullptr）
    const LODSystem *m_lodSystem = nullptr;
    DirectX::XMFLOAT3 m_cameraPos = {};
    float m_maxViewDistance = 0.0f; // 0 = 不做雾距离收紧（来自 FogManager::GetMaxViewDistance）

    std::vector<PendingBatch> m_pendingBatches;
    RenderSlotCache *m_cache = nullptr;                       // §4.1d 分桶缓存（桶 = 渲染器，visible 由 Dispatch 标记）
    DX12Engine::World::WorldController *m_worldCtl = nullptr; // 2026-08-21：实例池槽位同步（WriteInstanceData）
    std::vector<CullingLayer::CullData>
        m_indirectCullData; // 间接剔除输入（2026-08-17：BuildOpaqueRenderItemIndirect 内部维护）
    std::vector<OpaqueIndirectCommand>
        m_indirectDrawCommands; // 间接绘制命令（2026-08-18：同步产出，与 CullData 一一对应）
    // 全局批次命令偏移
    int m_globalCommandOffset = 0;
};

} // namespace DX12Engine::Renderer
