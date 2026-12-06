#pragma once

#include "Asset/Definitions/Material/MaterialDesc.h"
#include "Asset/Definitions/Metadata.h"
#include "Resource/Skeleton/SkeletonData.h"
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace DX12Engine::Resource {

// ============================================================================
// 角色描述 v4 —— 复合资产 loader 的输出模型
//
// 形态：**平表 + 下标**（规则 #35）
//   ① 平表：meshes / skeletons / materials / clips
//   ② 结构：parts[] 只存下标与结构信息，不存路径
//   ③ 引用已**展开内联**：CPU 可解析资产（材质 / 骨架 / 剪辑）在解析期即调用各自的
//      值解析函数展开成值，输出模型里不再存在"待加载"的悬空引用；
//      GPU 二进制资产（.dxmesh）保持路径 —— 它只能经 AssetManager 异步上传成句柄。
//
// 语义边界：
//   - 无句柄、无 GPU 类型、无播放状态、无实体位置（可跨线程拷贝、可后台产出）。
//   - 全部路径均已归一化为**虚拟绝对路径**（/Content/...）。
//   - 格式规范见 Docs/architecture/assets/CharacterAsset.md §三。
// ============================================================================

// 材质来源（诊断用；两种形态展开后都是值，区别只在记录来源）
enum class CharacterMaterialOrigin : uint8_t {
    Inline = 0, // 内联定义（写在 .character 里）
    MatFile = 1 // 来自 .mat 文件（已在解析期展开内联）
};

// 材质表项：**已展开的值**，不再保留"路径 / 内联"二选一
struct CharacterMaterial {
    CharacterMaterialOrigin origin = CharacterMaterialOrigin::Inline;
    std::string sourcePath; // origin == MatFile 时为该 .mat 的虚拟绝对路径（诊断/缓存键）
    MaterialDesc desc;      // 展开后的材质值（纹理槽内已归一化为虚拟绝对路径）
};

// 部件级锚点（L1）：父坐标系 = 部件自身
struct CharacterAnchor {
    std::string name;
    float position[3] = {0.0f, 0.0f, 0.0f};
    float rotation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float scale[3] = {1.0f, 1.0f, 1.0f};
};

// 部件：结构信息（下标 + 挂接），不含任何资产路径
struct CharacterPart {
    std::string name;
    uint32_t mesh = 0;                  // → meshes[]
    std::vector<uint32_t> materialSlots; // → materials[]（数组顺序 = 子网格槽位顺序）
    std::vector<CharacterAnchor> anchors;
    std::string parent; // 父部件名（必须指向更靠前的部件）
    std::string socket; // 锚点名或骨骼名（与 parent 互斥）
    std::string group;  // 互斥变体组
    uint32_t variant = 0;
    bool castsShadow = true;
    bool receivesShadow = true;

    bool IsRoot() const { return parent.empty() && socket.empty(); }
};

// 剪辑表项：**已展开的值**（通道已按骨架 BoneNames 对齐）
struct CharacterClip {
    std::string name;       // clips 键（权威剪辑名）
    std::string sourcePath; // .anim 的虚拟绝对路径（诊断/缓存键）
    AnimationClip clip;     // 展开内联的剪辑值
};

// 角色描述（loader 产物 → 编排器输入）
struct CharacterDescription {
    std::string sourcePath; // .character 的虚拟绝对路径
    std::string name;       // 角色名（缺省 = 文件名去扩展名）
    Metadata metadata;      // 资产元数据（.character 的 metadata 块；缺省全默认值）

    // ① 平表：GPU 资产保持路径（二进制，走 AssetManager 异步上传）
    std::vector<std::string> meshes;

    // ② 平表：骨架路径表 + 被引用那条已展开内联
    std::vector<std::string> skeletons;
    uint32_t skeletonIndex = 0xFFFFFFFFu; // 0xFFFFFFFF = 非蒙皮角色
    SkeletonData skeleton;                // 展开内联的骨架（含 Sockets 锚点表）

    // ③ 平表：材质（全部已展开为值）
    std::vector<CharacterMaterial> materials;

    // ④ 结构
    std::vector<CharacterPart> parts;

    // ⑤ 剪辑（全部已展开为值）
    std::vector<CharacterClip> clips;
    std::string defaultClip;

    // ── 查询辅助 ──
    bool IsSkinned() const { return skeletonIndex != 0xFFFFFFFFu; }

    const CharacterPart *FindPart(const std::string &partName) const {
        for (const auto &p : parts)
            if (p.name == partName)
                return &p;
        return nullptr;
    }

    const CharacterClip *FindClip(const std::string &clipName) const {
        for (const auto &c : clips)
            if (c.name == clipName)
                return &c;
        return nullptr;
    }

    const CharacterPart *RootPart() const { return parts.empty() ? nullptr : &parts.front(); }
};

} // namespace DX12Engine::Resource
