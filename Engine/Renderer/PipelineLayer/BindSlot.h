// BindSlot.h
#pragma once

#include <cstdint>
#include <d3d12.h>

namespace DX12Engine::Renderer {

// ========================================================================
// 绑定槽位强类型 enum + BindValue/BindList — 静态描述/动态绑定分离的数据结构
//
// 设计来源：RendererDataDriven.md §2.2（静态描述/动态绑定分离）、§2.4（绑定类型）、
//           §4.2（渲染项自包含）、§8（绑定槽位强类型 enum）
//
// 语义说明：
//   - BindSlot 是【语义槽位】（跨渲染器统一），不是物理根参数索引
//   - 不同渲染器对同一语义槽位可能映射到不同物理索引
//     （如 passConstants：Opaque=0、Billboard=1、Sky=1；instanceBuffer：Opaque=3、Skinned=4）
//   - 各渲染器根签名创建时声明自己的【语义→物理索引】映射，绑定列表按语义填写
// ========================================================================

// ── 语义槽位（跨渲染器统一命名） ──
enum class BindSlot : uint8_t {
    PassConstants,    // pass 级 CBV（相机/光照公共常量）
    LightConstants,   // 光源 CBV（阴影/光照/公告牌）
    MaterialBuffer,   // 材质数据 DescriptorTable（materialBufferSRV）
    TextureHeap,      // 纹理堆起点 DescriptorTable（textureHeapStart）
    InstanceBuffer,   // InstanceData RootSRV（t12,space1）
    InstanceStart,    // 实例起始偏移 Constants32（b4——2026-08-23 方案 B：命令签名 CONSTANT 参数
                      // 每命令设置 StartInstanceLocation → VS gInstanceData[gStartInstance + instanceID]；
                      // 由 ExecuteIndirect 自动设置，无需 ApplyBindList 手动绑定）
    AppendBuffer,     // L2c 存活实例索引 RootSRV（gAppendBuffer，t13,space1；L2c 变体消费）
    CullParamsL2c,    // L2c 桶参数 CBV（gL2cEnabled/gBucketBase，b4；间接索引开关 + 桶偏移）
    BoneBuffer,       // 骨骼矩阵 RootSRV（Skinned）
    BillboardTexture, // 公告牌纹理 DescriptorTable
    // ── LightingRenderer 后处理输入（DescriptorTable 序列） ──
    GBufferAlbedo,
    GBufferNormal,
    GBufferMaterial,
    GBufferWorldPos,
    GBufferEmissive,
    SsaoSRV,
    EnvMapSRV,
    CubemapArraySRV,
    ShadowDataSRV,
    ShadowMapSRV,
    // ── 特殊 ──
    ObjectCB,  // 天空盒/探针 object CBV
    CaptureCB, // 反射探针 capture CBV
    LineCB,    // 线框调试 CBV

    Count
};

// ── 绑定类型（对应 D3D12 根参数形态，§2.4） ──
enum class BindType : uint8_t {
    CBV,             // SetGraphicsRootConstantBufferView（gpuAddr）
    DescriptorTable, // SetGraphicsRootDescriptorTable（gpuHandle）
    RootSRV,         // SetGraphicsRootShaderResourceView（gpuAddr）
    RootUAV,         // SetGraphicsRootUnorderedAccessView（gpuAddr）
    Constants32,     // SetGraphicsRoot32BitConstants（consts[4]）
};

// ── 单条动态绑定值（每帧，§2.2 BindValue） ──
struct BindValue {
    BindType type = BindType::CBV;
    BindSlot slot = BindSlot::PassConstants;
    union {
        D3D12_GPU_VIRTUAL_ADDRESS gpuAddr = 0; // CBV / RootSRV / RootUAV
        D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle; // DescriptorTable
        uint32_t consts[4];                    // Constants32
    };

    // 工厂方法（按语义槽位 + 类型创建）
    static BindValue CBV(BindSlot s, D3D12_GPU_VIRTUAL_ADDRESS addr) {
        BindValue v;
        v.type = BindType::CBV;
        v.slot = s;
        v.gpuAddr = addr;
        return v;
    }
    static BindValue Table(BindSlot s, D3D12_GPU_DESCRIPTOR_HANDLE h) {
        BindValue v;
        v.type = BindType::DescriptorTable;
        v.slot = s;
        v.gpuHandle = h;
        return v;
    }
    static BindValue SRV(BindSlot s, D3D12_GPU_VIRTUAL_ADDRESS addr) {
        BindValue v;
        v.type = BindType::RootSRV;
        v.slot = s;
        v.gpuAddr = addr;
        return v;
    }
};

// ── 动态绑定列表（§2.2 passBinds / itemBinds） ──
// 固定容量内联（§3.4：system 中不能内存分配，内联 16 槽位足够，超限由调用方扩展外部缓冲）
struct BindList {
    static constexpr uint32_t kInlineCapacity = 16;

    BindValue values[kInlineCapacity];
    uint32_t count = 0;

    void Add(const BindValue &v) {
        if (count < kInlineCapacity)
            values[count++] = v;
    }
    void Clear() { count = 0; }
    bool Empty() const { return count == 0; }
    uint32_t Size() const { return count; }
    const BindValue *Data() const { return values; }
};

// ── 静态根参数描述（§2.2 RootParamDesc，PSO/根签名初始化时一次消费） ──
struct RootParamDesc {
    BindType type = BindType::CBV;
    BindSlot slot = BindSlot::PassConstants;
    uint32_t physicalIndex = 0;    // 语义槽位 → 物理根参数索引（SetGraphicsRoot* 用的 slot）
    uint32_t numConstants = 0;     // Constants32 数量
    D3D12_SHADER_VISIBILITY visibility = D3D12_SHADER_VISIBILITY_ALL;
    // 着色器绑定位（根签名构建用，§2.2a 数据驱动）
    uint32_t reg = 0;              // 寄存器号（CBV 的 b#、SRV 的 t#）
    uint32_t space = 0;            // 寄存器空间（space#）
    int32_t rangeCount = 1;        // DescriptorTable 的 range 数量（-1 = UINT_MAX 无界）
};

} // namespace DX12Engine::Renderer
