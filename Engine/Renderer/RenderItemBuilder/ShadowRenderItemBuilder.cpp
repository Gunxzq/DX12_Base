#include "ShadowRenderItemBuilder.h"
#include "Logger/Logger.h" // [ShadowFogCull] 节流诊断日志
#include "ECS/Core/Components.h"
#include "ECS/Core/Components/Misc.h" // StaticComponent（静态实体烘焙矩阵 + worldDirty 判定）
#include "Resource/GpuResourceManager.h"
#include "Resource/Geometry/GeometryBase.h"
#include "Resource/Manager/GeometryResourceManager.h"
#include <DirectXMath.h>
#include <algorithm>
#include <cmath>
#include <type_traits>
#include <variant>

using namespace DX12Engine;
using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;
using namespace DX12Engine::ECS;

namespace DX12Engine::Renderer {

ShadowRenderItemBuilder::ShadowRenderItemBuilder(FrameResourceManager *frameResources,
                                                 GeometryResourceManager *geometryManager)
    : m_frameResourceManager(frameResources), m_geometryManager(geometryManager) {}

void ShadowRenderItemBuilder::BuildIndirect() {
    m_cullData.clear();
    m_commands.clear();
    m_instances.clear();
    m_geoToCmd.clear();
    m_entityToInst.clear();
    m_fogCulledCount = 0;

    if (!m_cache || !m_geometryManager)
        return;

    auto &gpuMgr = GpuResourceManager::GetInstance();

    // 规则 24：只消费 "opaque" 桶（投射者必然是不透明实体）。**不做 CPU 侧视锥/距离剔除**：
    // 光源可见而主相机不可见的投射者必须入影（S7 §2.1），可见性交给 GPU 三阶段剔除（光源视口）。
    m_cache->ForEachBucket("opaque", [&](ShaderType, const RenderSlotCache::Bucket &bucket) {
        for (const RenderSlotCache::Entry *entryPtr : bucket) {
            const auto &entry = *entryPtr;
            const auto *meshComp = entry.meshComp;
            const auto *transform = entry.transformComp;
            if (!meshComp || !transform)
                continue;
            // 只有显式声明 castsShadow 的实体进入阴影段（默认 false，见 MeshComponent 注释）
            if (!meshComp->castsShadow)
                continue;

            // ── 包围球（世界半径）——距离剔除 / 阴影盒剔除 / CullData 三处共用 ──
            float localRadius = 0.0f;
            std::visit(
                [&](const auto &b) {
                    using T = std::decay_t<decltype(b)>;
                    if constexpr (std::is_same_v<T, Math::BoundingSphere>) {
                        localRadius = b.radius;
                    } else if constexpr (std::is_same_v<T, Math::BoundingAABB>) {
                        localRadius = b.GetRadius();
                    } else {
                        localRadius = b.ToSphere().radius;
                    }
                },
                meshComp->localBounds);
            const float maxScale = (std::max)(
                {std::abs(transform->scale.x), std::abs(transform->scale.y), std::abs(transform->scale.z)});
            const float boundingRadius = (std::max)(localRadius * maxScale, 1e-3f);

            const float dxCam = transform->position.x - m_cameraPos.x;
            const float dyCam = transform->position.y - m_cameraPos.y;
            const float dzCam = transform->position.z - m_cameraPos.z;
            const float distSq = dxCam * dxCam + dyCam * dyCam + dzCam * dzCam;

            // ── 距离剔除（2026-12-03，与不透明构建器**同口径**）──
            // 起因：不透明构建器内部有 cullDistance 剔除（超距实体不画），而阴影段此前没有 →
            //   远处的实体虽已不可见，却仍被写进阴影图 → 出现"看得到阴影、看不到实体"。
            // 口径必须逐字一致：有效距离 = cullDistance × maxScale（GetEffectiveCullDistance），
            //   基准点 = 主相机位置（m_cameraPos，由 EditorBuilderUpload 每帧挂载）。
            // 注：不做视锥剔除属于**有意为之**——光源可见、主相机不可见的投射者必须入影（S7 §2.1）。
            if (transform->cullDistance > 0.0f) {
                const float effCull = transform->GetEffectiveCullDistance();
                if (effCull > 0.0f && distSq > effCull * effCull)
                    continue;
            }

            // ── 阴影盒半径剔除（2026-12-03）──
            //   盒已改为**跟随相机 + 小半宽**（默认 60）：盒外的投射体对最终画面没有贡献，
            //   画进影子图只是浪费带宽/填充率。这里是保守的球-盒近似：盒的半对角线 =
            //   halfRange·√3，加实体自身包围半径，再留 20% 余量（宁可多画不可漏影）。
            if (m_shadowCullRadius > 0.0f) {
                const float boxR = (m_shadowCullRadius * 1.7320508f + boundingRadius) * 1.2f;
                if (distSq > boxR * boxR)
                    continue;
            }

            // ── 雾距离裁剪（2026-12-03）──
            //   解析雾把 maxViewDistance 之外的物体完全遮蔽 → 它们对最终画面（含阴影）都没有贡献。
            //   **只对显式声明了可见距离的实体生效**（与不透明构建器同一口径）：没有 cullDistance 的
            //   连续几何（地形/map 块/程序化地面）不参与，否则升高度时会把自己的阴影剔成空洞。
            if (m_maxViewDistance > 0.0f && transform->cullDistance > 0.0f) {
                const float fogCut = m_maxViewDistance + boundingRadius;
                if (distSq > fogCut * fogCut) {
                    ++m_fogCulledCount;
                    continue;
                }
            }

            // ── LOD（与不透明构建器同口径；阴影与本体 LOD 不一致会造成嵌合误差）──
            GeometryHandle geoHandle;
            if (m_lodSystem && meshComp->lodMeshHandle.IsValid()) {
                const auto *lodMesh = m_lodSystem->GetLODMesh(meshComp->lodMeshHandle);
                if (lodMesh)
                    geoHandle = PickLOD(*lodMesh, transform->position, m_cameraPos, m_lodSystem->GetLODConfig());
            }
            if (!geoHandle.IsValid())
                continue;

            // GeometryHandle::index 是 22 位**位域**（GpuHandlePool），无法绑定到 emplace 的转发引用
            // （error C2664：非常量引用只能绑定到左值）→ 先落到局部变量再用。
            const uint32_t geoKey = geoHandle.index;

            // ── 每实体一条实例：同实体的多材质槽（桶里多个 Entry）只取第一条 ──
            const uint64_t dedupKey =
                (static_cast<uint64_t>(static_cast<uint32_t>(entry.entity)) << 32) | static_cast<uint64_t>(geoKey);
            if (m_entityToInst.find(dedupKey) != m_entityToInst.end())
                continue;

            // ── 世界矩阵（静态实体用烘焙矩阵；注意必须判 worldDirty，否则读到未烘焙的垃圾矩阵）──
            const bool entityStatic = (entry.staticComp != nullptr) && !entry.staticComp->worldDirty;
            DirectX::XMMATRIX world;
            if (entityStatic)
                world = DirectX::XMLoadFloat4x4(&entry.staticComp->cachedWorld);
            else
                world = transform->GetMatrix();

            // ── 命令：每【几何】一条，整索引区间（阴影无材质语义 → 不按子网格切段）──
            uint32_t cmdIndex = 0;
            auto cmdIt = m_geoToCmd.find(geoKey);
            if (cmdIt != m_geoToCmd.end()) {
                cmdIndex = cmdIt->second;
            } else {
                const GeometryBase *geoBase = m_geometryManager->GetGeometryBase(geoHandle);
                if (!geoBase)
                    continue;
                ID3D12Resource *vb = gpuMgr.GetResource(geoBase->vertexBufferHandle);
                ID3D12Resource *ib = gpuMgr.GetResource(geoBase->indexBufferHandle);
                if (!vb || !ib)
                    continue;

                OpaqueIndirectCommand cmd{};
                cmd.vbView.BufferLocation = vb->GetGPUVirtualAddress();
                cmd.vbView.SizeInBytes = static_cast<UINT>(geoBase->vertexCount * geoBase->vertexStride);
                cmd.vbView.StrideInBytes = geoBase->vertexStride;
                cmd.ibView.BufferLocation = ib->GetGPUVirtualAddress();
                cmd.ibView.SizeInBytes =
                    static_cast<UINT>(geoBase->indexCount * (geoBase->indexFormat == DXGI_FORMAT_R32_UINT ? 4u : 2u));
                cmd.ibView.Format = geoBase->indexFormat;

                cmd.startInst = 0; // 由 CS 阶段三回填（组在紧凑列表中的起点）
                cmd.drawArgs.InstanceCount = 0;                 // 由 CS 阶段一原子累计
                cmd.drawArgs.StartIndexLocation = 0;            // 整区间：不做子网格切段
                cmd.drawArgs.IndexCountPerInstance = geoBase->indexCount; // 整几何索引数
                cmd.drawArgs.BaseVertexLocation = 0;            // dxmesh 索引已绝对化
                cmd.drawArgs.StartInstanceLocation = 0;         // 偏移经 CONSTANT → b5 gStartInstance

                cmdIndex = static_cast<uint32_t>(m_commands.size());
                m_commands.push_back(cmd);
                m_geoToCmd.emplace(geoKey, cmdIndex);
            }

            // ── 实例数据（深度-only：材质索引无意义，置 0）──
            InstanceData inst{};
            DirectX::XMStoreFloat4x4(&inst.World, world);
            DirectX::XMStoreFloat4x4(&inst.WorldInvTranspose,
                                     DirectX::XMMatrixTranspose(DirectX::XMMatrixInverse(nullptr, world)));
            inst.MaterialIndex = 0u;
            inst.ReceiveShadow = 0u; // 阴影 pass 不采样阴影
            inst.ProbeIndex = 0xFFFFFFFFu;
            inst.pad0 = 0u;
            inst.BillboardParams = {0.0f, 0.0f, 0.0f, 0.0f};

            const uint32_t instIndex = static_cast<uint32_t>(m_instances.size());
            m_instances.push_back(inst);
            m_entityToInst.emplace(dedupKey, instIndex);

            // ── 剔除输入（球包围 + 世界 AABB；包围球/半径已在上面统一算好）──
            DirectX::XMFLOAT3 center;
            DirectX::XMStoreFloat3(&center, world.r[3]);

            CullingLayer::CullData cd{};
            cd.worldPos = {center.x, center.y, center.z, 1.0f};
            cd.viewMask = 0;
            cd.flags = CullingLayer::kCullFlagCastsShadow; // 本段内全是投射者（CS 光源视口过滤=bit0 语义）
            cd.groupId = cmdIndex;
            cd.srcSlot = instIndex; // 段内序号（FrameSync 合并时加全局前缀）
            cd.aabbMin = {center.x - boundingRadius, center.y - boundingRadius, center.z - boundingRadius, 1.0f};
            cd.aabbMax = {center.x + boundingRadius, center.y + boundingRadius, center.z + boundingRadius,
                          boundingRadius};
            m_cullData.push_back(cd);
        }
    });

    // 可观测性（节流 120 帧）：阴影段的规模与"被雾距离/阴影盒裁掉"的数量，
    //   与不透明段命令数对照即可看出雾距离截断带来的实际收益。
    static uint32_t s_shadowBuildDiag = 0;
    if ((++s_shadowBuildDiag % 120) == 1) {
        Logger::Logger::GetInstance()->Info(
            "[ShadowFogCull] casters={} commands={} culldata={} | fogDist={:.1f} fogCulled={} shadowBoxR={:.1f}",
            m_instances.size(), m_commands.size(), m_cullData.size(), m_maxViewDistance, m_fogCulledCount,
            m_shadowCullRadius);
    }
}

} // namespace DX12Engine::Renderer
