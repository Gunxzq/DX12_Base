#pragma once

#include "Command/CommandManager.h"
#include "Common/Common.h"
#include "Common/d3dUtil.h"
#include "D3D12FeatureChecker.h"
#include "SwapChainManager.h"
#include <cmath>
#include <cstdint>
#include <memory>
#include <wrl/client.h>

// 前向声明
class GameTimer;

namespace DX12Engine::Resource {
class DescriptorHeapCollection;
} // namespace DX12Engine::Resource

namespace DX12Engine {
namespace Renderer {

// ========================================================================
// D3D12DeviceContext - D3D12 核心上下文
// 负责初始化和管理 D3D12 的核心资源：
//   - ID3D12CommandQueue
//   - 命令列表和命令分配器
//   - Fence 同步
//
// 委托 SwapChainManager 管理：
//   - IDXGISwapChain
//   - 描述符堆 (RTV/DSV)
//   - 后台缓冲区和深度模板缓冲区
// ========================================================================

class D3D12DeviceContext {
public:
    // ── 配置参数 ──
    struct InitParams {
        HWND hwnd = nullptr;         // 窗口句柄（必须提供）
        uint32_t clientWidth = 1280; // 客户端宽度
        uint32_t clientHeight = 720; // 客户端高度
        DXGI_FORMAT backBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        DXGI_FORMAT depthStencilFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        bool enableDebugLayer = false;                              // 是否启用调试层
        bool enableGPUBasedValidation = false;                      // 是否启用 GBV 调试层（会显著影响性能）
        bool enable4xMsaa = false;                                  // 是否启用 4x MSAA
        D3D_FEATURE_LEVEL minFeatureLevel = D3D_FEATURE_LEVEL_11_0; // 最低功能级别
        int adapterIndex = -1;                                      // 适配器索引，-1 表示自动选择最佳适配器
        bool enableVsync = true;                                    // 是否启用垂直同步
        uint32_t swapChainBufferCount = 2;                          // 交换链缓冲区数量

        // ── TAA（2026-12-02）──
        float taaBlendWeight = 0.10f;  // 当前帧权重（0.05~0.25）
        float taaSharpen = 0.30f;      // 细节恢复强度（0 = 关闭）
        float taaVarianceGamma = 1.0f; // YCoCg 方差裁剪系数
        float taaNormalTol = 0.90f;    // 法线点积阈值（P2 失配剔除）
    };

public:
    D3D12DeviceContext() = default;
    ~D3D12DeviceContext();

    // 禁止拷贝和移动
    D3D12DeviceContext(const D3D12DeviceContext &) = delete;
    D3D12DeviceContext &operator=(const D3D12DeviceContext &) = delete;
    D3D12DeviceContext(D3D12DeviceContext &&) = delete;
    D3D12DeviceContext &operator=(D3D12DeviceContext &&) = delete;

    // ── 初始化 ──

    /**
     * @brief 初始化 D3D12 设备上下文
     * @param params 初始化参数
     * @return bool 是否成功
     */
    bool Initialize(const InitParams &params);

    /**
     * @brief 销毁并清理资源
     */
    void Shutdown();

    // ── 窗口消息处理 ──

    /**
     * @brief 处理窗口大小改变
     * @param width 新宽度
     * @param height 新高度
     */
    void OnResize(uint32_t width, uint32_t height);

    // ── 命令执行 ──

    /**
     * @brief 开始新的命令列表
     * @return ID3D12GraphicsCommandList* 命令列表指针
     */
    ID3D12GraphicsCommandList *BeginFrame();

    /**
     * @brief 提交并执行当前帧的命令列表
     */
    void EndFrame();

    /**
     * @brief 等待 GPU 完成所有命令（默认等待 Graphics 队列）
     */
    void FlushCommandQueue();

    /**
     * @brief 等待 GPU 完成指定类型队列的所有命令
     * @param type 队列类型 (DIRECT / COMPUTE / COPY)
     */
    void FlushCommandQueue(D3D12_COMMAND_LIST_TYPE type);

    // ── 描述符访问 ──
    ID3D12CommandQueue *GetCommandQueue() const;

    // Get子模块
    SwapChainManager &GetSwapChainManager() { return m_swapChainManager; }
    ID3D12Device *GetDevice() const { return md3dDevice; }

    D3D12_CPU_DESCRIPTOR_HANDLE GetCurrentBackBufferView() const {
        return m_swapChainManager.GetCurrentBackBufferView();
    }
    D3D12_CPU_DESCRIPTOR_HANDLE GetDepthStencilView() const { return m_swapChainManager.GetDepthStencilView(); }

    // 深度缓冲采样 SRV（供后处理 Pass 使用）
    void InitDepthSRV(); // 初始化时显式调用
    D3D12_GPU_DESCRIPTOR_HANDLE GetDepthSRV() const { return m_depthSRV; }
    void RebuildDepthSRV(); // Resize 时重建（释放旧槽位 + 创建新 SRV）
    void SetDescriptorHeapCollection(Resource::DescriptorHeapCollection *heaps) { m_descriptorHeaps = heaps; }
    /// 2026-12-02：只读访问（渲染器需要为自己的回退描述符分配槽位，如 null cubemap array SRV）
    Resource::DescriptorHeapCollection *GetDescriptorHeapCollection() const { return m_descriptorHeaps; }

    UINT GetRtvDescriptorSize() const { return m_swapChainManager.GetRtvDescriptorSize(); }
    UINT GetDsvDescriptorSize() const { return m_swapChainManager.GetDsvDescriptorSize(); }
    UINT GetCbvSrvUavDescriptorSize() const { return mCbvSrvUavDescriptorSize; }

    // ── 视口和裁剪矩形 ──
    const D3D12_VIEWPORT &GetViewport() const { return mViewport; }
    const D3D12_RECT &GetScissorRect() const { return mScissorRect; }

    // ── 格式查询 ──
    DXGI_FORMAT GetBackBufferFormat() const { return mBackBufferFormat; }
    DXGI_FORMAT GetDepthStencilFormat() const { return mDepthStencilFormat; }

    // ── TAA（2026-12-02）──
    float GetTaaBlendWeight() const { return mTaaBlendWeight; }
    float GetTaaSharpen() const { return mTaaSharpen; }
    float GetTaaVarianceGamma() const { return mTaaVarianceGamma; }
    float GetTaaNormalTol() const { return mTaaNormalTol; }
    // ── 运行时可调（2026-12-02 渲染参数面板）：TAA 由面板推给本类 ──
    void SetTaaBlendWeight(float v) { mTaaBlendWeight = v; }
    void SetTaaSharpen(float v) { mTaaSharpen = v; }
    void SetTaaVarianceGamma(float v) { mTaaVarianceGamma = v; }
    void SetTaaNormalTol(float v) { mTaaNormalTol = v; }

    /// sceneColor（离屏渲染目标）格式：锁死后**恒为** R16G16B16A16_FLOAT（TAA/Bloom/SSR 的地基）。
    /// 所有写 sceneColor 的 PSO 必须以它作为 RTV[0]。
    DXGI_FORMAT GetSceneColorFormat() const { return DXGI_FORMAT_R16G16B16A16_FLOAT; }
    float GetAspectRatio() const { return static_cast<float>(mClientWidth) / static_cast<float>(mClientHeight); }

    // ── MSAA ──
    bool Is4xMsaaEnabled() const { return m4xMsaaState; }
    UINT Get4xMsaaQuality() const { return m4xMsaaQuality; }

    CommandManager &GetCommandManager() { return m_commandManager; }
    const CommandManager &GetCommandManager() const { return m_commandManager; }

private:
    // ── 内部初始化 ──

    void UpdateViewportAndScissorRect();

    // ── 成员变量 ──

    InitParams mParams;

    // 功能检测器（内部管理设备和工厂）
    std::unique_ptr<D3D12FeatureChecker> m_featureChecker;

    // 设备指针由 D3D12FeatureChecker 管理，这里只持有裸指针
    ID3D12Device *md3dDevice = nullptr;

    // 交换链管理器
    SwapChainManager m_swapChainManager;

    D3D12_VIEWPORT mViewport;
    D3D12_RECT mScissorRect;

    UINT mCbvSrvUavDescriptorSize = 0;

    bool m4xMsaaState = false;
    UINT m4xMsaaQuality = 0;
    UINT mClientWidth = 0;
    UINT mClientHeight = 0;
    DXGI_FORMAT mBackBufferFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT mDepthStencilFormat = DXGI_FORMAT_UNKNOWN;

    // TAA（2026-12-02 已锁死，无开关）
    float mTaaBlendWeight = 0.10f;
    float mTaaSharpen = 0.30f;
    float mTaaVarianceGamma = 1.0f;
    float mTaaNormalTol = 0.90f;

    // ── 命令管理器 ──
    CommandManager m_commandManager;

    // ── 深度缓冲 SRV（惰性创建，供 SSAO 使用）──
    uint32_t m_depthSrvSlot = UINT32_MAX;
    D3D12_GPU_DESCRIPTOR_HANDLE m_depthSRV = {};
    Resource::DescriptorHeapCollection *m_descriptorHeaps = nullptr;
};

} // namespace Renderer
} // namespace DX12Engine