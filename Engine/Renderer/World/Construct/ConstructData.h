#pragma once

#include "Asset/Definitions/SceneDescription.h"
#include "ConstructIdentity.h"
#include "Resource/Core/GpuHandlePool.h"
#include "Resource/Struct/ClipHandle.h"
#include "Resource/Struct/GeometryHandle.h"
#include "Resource/Struct/MaterialHandle.h"
#include "Resource/Struct/SkeletonHandle.h"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// ConstructData 为编排器的中间结果（产物）
//
// 原则（规则 #35）：产物只承载**装配输入**——句柄 + 结构信息，不承载描述路径、
//   不承载 GPU 资源生命周期管理、不承载播放状态。装配器拿到它就能直接写组件。

namespace DX12Engine::World {

struct WorldEnvironmentData {
    std::vector<float> ambientLight;         // [r, g, b, a]；空 = 未提供
    Resource::FogDesc fog;                   // fog.density < 0 = 未提供
    Resource::WeatherDesc weather;           // weather.wetness < 0 = 未提供
    Resource::HdrDesc hdr;                   // hdr.exposure < 0 = 未提供
    Resource::AutoExposureDesc autoExposure; // autoExposure.key < 0 = 未提供
    Resource::BloomDesc bloom;               // bloom.intensity < 0 = 未提供

    // 天空盒：句柄即描述（程序化几何/纹理都在句柄里）；false = 本次不覆盖天空盒
    bool skyboxProvided = false;
    Resource::GpuResourceHandle skyboxTextureHandle;
    Resource::GeometryHandle skyboxGeometryHandle;
    float skyboxIntensity = -1.0f; // < 0 = 用管理器默认

    bool HasAmbient() const { return !ambientLight.empty(); }
    bool HasFog() const { return fog.density >= 0.0f; }
    bool HasWeather() const { return weather.wetness >= 0.0f; }
    bool HasHdr() const { return hdr.exposure >= 0.0f; }
    bool HasAutoExposure() const { return autoExposure.key >= 0.0f; }
    bool HasBloom() const { return bloom.intensity >= 0.0f; }
    /// 句柄有效 = 有天空盒可设；provided 但句柄无效 = 显式要求清空
    bool HasSkybox() const { return skyboxProvided && skyboxTextureHandle.IsValid() && skyboxGeometryHandle.IsValid(); }
    bool AnyProvided() const {
        return HasAmbient() || HasFog() || HasWeather() || HasHdr() || HasAutoExposure() || HasBloom() ||
               skyboxProvided;
    }
};

/// 引擎默认值：**全部字段有效**（无来源时的全量兜底，如角色预览；不含天空盒）
inline WorldEnvironmentData MakeDefaultEnvironment() {
    WorldEnvironmentData env;
    env.ambientLight = {0.25f, 0.25f, 0.35f, 1.0f};
    // 其余字段默认构造即是引擎默认值（density/exposure/key/intensity 均 >= 0 → 有效）
    return env;
}

/// 覆盖源模板：**全部字段无效**（只填需要覆盖的字段）
inline WorldEnvironmentData MakeOverrideEnvironment() {
    WorldEnvironmentData env;
    env.fog.density = -1.0f;
    env.weather.wetness = -1.0f;
    env.hdr.exposure = -1.0f;
    env.autoExposure.key = -1.0f;
    env.bloom.intensity = -1.0f;
    env.skyboxIntensity = -1.0f;
    return env;
}

/// 资产描述层（`Resource::SceneEnvironment`）→ 内存模型：参数部分直接搬运；
///   天空盒句柄需要资源解析 → 由编排器设置 `skyboxProvided` / 两个句柄，这里不设。
inline WorldEnvironmentData FromSceneEnvironment(const Resource::SceneEnvironment &src) {
    WorldEnvironmentData env;
    env.ambientLight = src.ambientLight;
    env.fog = src.fog;
    env.weather = src.weather;
    env.hdr = src.hdr;
    env.autoExposure = src.autoExposure;
    env.bloom = src.bloom;
    return env;
}

/// 内存模型 → 资产描述层（导出/回写用；天空盒描述需调用方按句柄自行补）
inline Resource::SceneEnvironment ToSceneEnvironment(const WorldEnvironmentData &env) {
    Resource::SceneEnvironment desc;
    desc.ambientLight = env.ambientLight;
    desc.fog = env.fog;
    desc.weather = env.weather;
    desc.hdr = env.hdr;
    desc.autoExposure = env.autoExposure;
    desc.bloom = env.bloom;
    // 提供掩码（2026-12-06）：从哨兵反推"这一块是否真的有来源"。
    //   会话环境里未提供的块保持哨兵（density/wetness/exposure/key/intensity < 0），
    //   这里据此置位 → `SceneEnvironment::to_json` 才不会把引擎默认值写成文件配置。
    desc.ambientProvided = env.HasAmbient();
    desc.fogProvided = env.HasFog();
    desc.weatherProvided = env.HasWeather();
    desc.hdrProvided = env.HasHdr();
    desc.autoExposureProvided = env.HasAutoExposure();
    desc.bloomProvided = env.HasBloom();
    return desc;
}

/// 覆盖合并：`src` 有效的字段覆盖 `dst`，无效的保留 `dst` 现值
inline void MergeEnvironment(WorldEnvironmentData &dst, const WorldEnvironmentData &src) {
    if (src.HasAmbient())
        dst.ambientLight = src.ambientLight;
    if (src.HasFog())
        dst.fog = src.fog;
    if (src.HasWeather())
        dst.weather = src.weather;
    if (src.HasHdr())
        dst.hdr = src.hdr;
    if (src.HasAutoExposure())
        dst.autoExposure = src.autoExposure;
    if (src.HasBloom())
        dst.bloom = src.bloom;
    if (src.skyboxProvided) {
        dst.skyboxProvided = true;
        dst.skyboxTextureHandle = src.skyboxTextureHandle;
        dst.skyboxGeometryHandle = src.skyboxGeometryHandle;
        dst.skyboxIntensity = src.skyboxIntensity;
    }
}

} // namespace DX12Engine::World

// ========================================================================
// 构建产物（编排器输出；命名空间 = Construct）
// ========================================================================

namespace DX12Engine::Construct {

// ========================================================================
// 单个部件的装配输入（→ 一个实体）
//
//   一个部件 = 一份几何 + 一组按槽位排列的材质 + 挂接关系。
//   字段与 ECS 组件逐项对应，装配器不做任何查表/解析：
//     mesh            → MeshComponent.lodMeshHandle
//     materialSlots   → RenderSlotComponent.slots[i].material（下标 = 槽位 = 子网格）
//     castsShadow     → MeshComponent.castsShadow      （必须显式写，组件缺省 false）
//     receivesShadow  → MeshComponent.receivesShadow
//     parentPart      → RelationshipComponent{kind=Parent, target=父实体 persistentId}
//     socket          → RelationshipComponent{kind=Socket} + SocketAttachmentComponent
// ========================================================================
struct CharacterPartConstructData {
    std::string name; // 部件名（→ 实体显示名 / 锚定诊断）

    Resource::GeometryHandle mesh;                       // 几何句柄（原子资产）
    std::vector<Resource::MaterialHandle> materialSlots; // 槽位 i → 子网格 i 的材质句柄

    bool castsShadow = true;
    bool receivesShadow = true;

    int32_t parentPart = -1; // 父部件下标（-1 = 根部件）；保证 < 自身下标
    std::string socket;      // 挂骨骼的锚点名或骨骼名（与 parentPart 互斥）

    // 互斥变体组（运行时换装/断肢切换用；装配本身忽略）
    std::string group;
    uint32_t variant = 0;
};

// ========================================================================
// 角色装配产物（编排器输出）
//
//   部件数组 + 一份骨架 + 一个初始剪辑 + 实例变换 = 足够构建全部 ECS 组件：
//     根部件实体：Transform / Name / Mesh / RenderSlot /（有骨架时）Skinned
//     其余部件：  Mesh / RenderSlot / Relationship(+SocketAttachment) /（有骨架时）Skinned
//   运行期**没有**角色专属结构：断肢/换装 = 实体增删，材质替换 = 换 RenderSlot.material。
// ========================================================================
struct CharacterConstructData {
    ConstructIdentity id; // 路由身份：name / genType / taskId / ownerSessionId

    // ── 骨架与动画（全角色一份）──
    Resource::SkeletonHandle skeleton; // → SkinnedComponent.skeletonHandle（无效 = 非蒙皮角色）
    std::string initialClipName;       // → SkinnedComponent.currentClip（可空）
    Resource::ClipHandle initialClip;  // → SkinnedComponent.clip（无效 = 无动画）

    // ── 部件（parts[0] 为根部件，按解析顺序排列，父必先于子）──
    std::vector<CharacterPartConstructData> parts;

    // 注：实例位姿（TransformComponent）由调用方/场景决定，不进产物 —— 产物只承载资产派生数据。

    bool IsValid() const { return !parts.empty() && parts.front().mesh.IsValid(); }
    bool IsSkinned() const { return skeleton.IsValid(); }
};

// 场景数据
struct SceneConstructData {
    ConstructIdentity id;

    std::vector<Resource::EntityDesc> entities;
    std::unordered_map<std::string, Resource::GeometryHandle> geoMap; ///< 几何 key → 句柄
    std::unordered_map<std::string, Resource::MaterialHandle> matMap; ///< 材质 key → 句柄

    /// 静态实体烘焙数据（save 时重算；无则运行时逐实体计算兜底）
    std::optional<Resource::PrecomputedStaticData> precomputed;

    /// 场景动静比例：未设置 StaticComponent 的实体按此默认分配（默认 "static"）
    std::string entityMotionPolicy = "static";

    // 水系（邻接 Sea 合并 —— 程序化水面四边形）
    std::vector<Resource::WaterBlockDesc> waterBlocks;

    /// 块划分配置（UE World Partition 模式：JSON 显式配置或加载时按实体世界范围推导）
    std::optional<Resource::BlockConfigDesc> blockConfig;
    /// 空间索引世界范围（OctreeSystem：JSON 显式配置或加载时按实体 worldBounds 推导）
    std::optional<Resource::WorldConfigDesc> worldConfig;
};

} // namespace DX12Engine::Construct
