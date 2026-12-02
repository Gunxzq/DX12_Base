#pragma once

#include "Common/d3dUtil.h"
#include "Resource/Core/DescriptorHeapCollection.h"
#include <wrl/client.h>

namespace DX12Engine::Resource {
class DescriptorHeapCollection;
} // namespace DX12Engine::Resource

namespace DX12Engine::Renderer {

// ========================================================================
// WindowFrameResources — 窗口帧资源管理器（引擎 CORE 层）
//
// 集中管理所有依赖窗口尺寸的 GPU 资源（G-buffer、SceneColor、DepthStencil 等），
// 统一处理 resize 时安全重建。
//
// 设计原则：
//   - 直接 CreateCommittedResource，不经过 RenderTargetPool
//   - resize 时阻塞式释放旧资源 + 创建新资源
//   - 描述符槽位通过 DescriptorHeapCollection 直接分配/释放
//   - 资源初始状态为 D3D12_RESOURCE_STATE_COMMON，各 System 使用前自行过渡
//
// 不管理的资源（尺寸无关，走各自管理器/池）：
//   - 阴影贴图（LightManager）
//   - 反射探针（ReflectionProbeManager）
//   - 后处理临时 RT（PostFx 管理器）
//   - 预览 RT（PreviewManager）
// ========================================================================
class WindowFrameResources {
public:
    // G-buffer 数量（单一事实来源——替代散落的魔数 5；remaining_issues.md #64 待做项，2026-08-12 实施）
    // 2026-12-02：5 → 6，新增 Velocity（TAA P3 速度缓冲）
    static constexpr int kGBufferCount = 6;

    // G-buffer 槽位语义（替代 GetGBufferSRV(0..5) 魔数索引；对齐 color.hlsl SV_Target0..5）
    enum class GBufferSlot : int {
        Albedo = 0,   // R8G8B8A8_UNORM
        Normal = 1,   // R16G16B16A16_FLOAT（世界空间法线）
        Material = 2, // R8G8B8A8_UNORM（R=Metallic, G=Roughness, B=AO）
        WorldPos = 3, // R16G16B16A16_FLOAT（绝对世界坐标，w 恒 1.0）
        Emissive = 4, // R11G11B10_FLOAT（自发光 HDR）
        Velocity = 5, // R16G16_FLOAT（**屏幕空间速度**，UV 空间，当前帧 - 上一帧；TAA P3）
    };

    // WorldPos 槽位的使用约束（2026-12-01 记录，勿据此槽位做数据依赖）：
    //   - 内容是「世界矩阵 × 局部顶点位置」的**绝对**世界坐标（color.hlsl:69-70 → :170；
    //     skinned.hlsl:71-73/:178、Terrain.hlsl:343-344/:452 同语义），w 通道恒 1.0（白耗 2B/px）。
    //   - 格式 R16G16B16A16_FLOAT 是**半精度**（10 位尾数），绝对精度随坐标量级线性变差：
    //     [16,32) → ULP 0.0156；[512,1024) → 0.5；[1024,2048) → 1.0。
    //     City 级场景（X≈1309~1752）量化步长约 1 世界单位 → 不足以驱动光照/反射计算。
    //   - 故 Lighting 与 SSR 均**不读**该槽位，一律从深度 + gInvViewProj 重建世界坐标
    //     （lighting.hlsl:95-100、SSR.hlsl:47-51）——重建精度优于半精度存储且省一条 MRT 读取。
    //   - 该槽位当前仅用于世界坐标调试的视觉验证（RenderDoc 观察），不承担运行时数据源职责。
    //     若将来需要逐像素位置数据源，应改为存储**相机相对**坐标（worldPos - cameraPos，
    //     量级通常 < 200，16F ULP 仅 0.03~0.12），而非扩大格式到 R32G32B32A32_FLOAT。

    /// 资源格式描述
    struct Desc {
        DXGI_FORMAT gbufferFormats[kGBufferCount] = {
            DXGI_FORMAT_R8G8B8A8_UNORM,     // albedo
            DXGI_FORMAT_R16G16B16A16_FLOAT, // normal
            DXGI_FORMAT_R8G8B8A8_UNORM,     // material
            DXGI_FORMAT_R16G16B16A16_FLOAT, // worldPos
            DXGI_FORMAT_R11G11B10_FLOAT,    // emissive（自发光，HDR）
            DXGI_FORMAT_R16G16_FLOAT,       // velocity（UV 空间速度；TAA P3，2026-12-02）
        };
        DXGI_FORMAT sceneColorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        DXGI_FORMAT depthFormat = DXGI_FORMAT_D32_FLOAT;
    };

public:
    WindowFrameResources() = default;
    ~WindowFrameResources();

    WindowFrameResources(const WindowFrameResources &) = delete;
    WindowFrameResources &operator=(const WindowFrameResources &) = delete;

    /// 初始化：创建所有窗口尺寸资源
    /// @param device      D3D12 设备
    /// @param heaps       描述符堆集合
    /// @param width       窗口宽度
    /// @param height      窗口高度
    /// @param heapTag     描述符堆标签（Game=Default, Editor=EditorViewport）
    /// @param desc        资源格式描述（可选，默认使用 Desc 的缺省值）
    void Initialize(ID3D12Device *device, Resource::DescriptorHeapCollection *heaps, uint32_t width, uint32_t height,
                    Resource::HeapTag heapTag = Resource::HeapTag::Default, const Desc &desc = Desc{});

    /// Resize：安全重建所有资源
    /// 内部顺序：释放旧资源 → 分配描述符槽位 → 创建新资源
    void OnResize(uint32_t width, uint32_t height);

    /// 销毁所有资源
    void Shutdown();

    bool IsInitialized() const { return m_initialized; }

    // ── G-buffer ──

    int GetGBufferCount() const { return kGBufferCount; }
    ID3D12Resource *GetGBufferResource(int i) const;
    D3D12_CPU_DESCRIPTOR_HANDLE GetGBufferRTV(int i) const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetGBufferSRV(int i) const;

    // ── SceneColor ──

    ID3D12Resource *GetSceneColorResource() const;
    D3D12_CPU_DESCRIPTOR_HANDLE GetSceneColorRTV() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetSceneColorSRV() const;

    // ── 预水场景颜色快照（水面 SSR 反射采样源，2026-08-12） ──
    // 水系统把 SceneColor 当 RTV 绘制输出，若 SSR 直接采样 SceneColor 会读到自己
    // 写入的中间状态（自反馈 → 层层叠叠回响）。快照在画水前从 SceneColor 拷贝一份
    // （此时含本帧场景、不含水），水 SSR 采样快照断开自反馈（规则 10 对称屏障）。
    ID3D12Resource *GetPreWaterSceneColorResource() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetPreWaterSceneColorSRV() const;

    // ── DepthStencil ──

    ID3D12Resource *GetDepthResource() const;
    D3D12_CPU_DESCRIPTOR_HANDLE GetDSV() const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetDepthSRV() const;

    // ── 尺寸 ──

    uint32_t GetWidth() const { return m_width; }
    uint32_t GetHeight() const { return m_height; }

private:
    void AllocateResources(uint32_t width, uint32_t height);
    void FreeResources();

    struct ResourceSlot {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        uint32_t rtvSlot = UINT32_MAX;
        uint32_t srvSlot = UINT32_MAX;
        D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = {};
        D3D12_CPU_DESCRIPTOR_HANDLE srvCpuHandle = {}; // SRV CPU handle（写入用）
        D3D12_GPU_DESCRIPTOR_HANDLE srvHandle = {};    // SRV GPU handle（shader 绑定用）
    };

    struct DepthSlot {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        uint32_t dsvSlot = UINT32_MAX;
        uint32_t srvSlot = UINT32_MAX;
        D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = {};
        D3D12_GPU_DESCRIPTOR_HANDLE srvHandle = {};
    };

    ResourceSlot m_gbuffer[kGBufferCount];
    ResourceSlot m_sceneColor;
    ResourceSlot m_preWaterSceneColor; // 预水场景颜色快照（SSR 采样源；SRV 用，无 RTV）
    DepthSlot m_depthStencil;

    ID3D12Device *m_device = nullptr;
    Resource::DescriptorHeapCollection *m_heaps = nullptr;
    Resource::HeapTag m_heapTag = Resource::HeapTag::Default;
    Desc m_desc;
    uint32_t m_width = 0;
    uint32_t m_height = 0;
    bool m_initialized = false;
};

} // namespace DX12Engine::Renderer
