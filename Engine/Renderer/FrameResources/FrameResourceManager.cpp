#include "FrameResourceManager.h"
#include "FrameResourceConfig.h"
#include "Logger/Logger.h"
#include "Resource/Core/DescriptorHeapCollection.h"

#include "Common/Common.h"

using namespace DX12Engine::Renderer;
using namespace DX12Engine::Resource;

namespace DX12Engine::Renderer {

namespace {

/// 堆类型的可读名（日志用）
const char *HeapTypeName(D3D12_HEAP_TYPE type) {
    switch (type) {
    case D3D12_HEAP_TYPE_UPLOAD:
        return "UPLOAD";
    case D3D12_HEAP_TYPE_DEFAULT:
        return "DEFAULT";
    case D3D12_HEAP_TYPE_READBACK:
        return "READBACK";
    case D3D12_HEAP_TYPE_CUSTOM:
        return "CUSTOM";
    default:
        return "UNKNOWN";
    }
}

} // namespace

FrameResourceManager::~FrameResourceManager() { Shutdown(); }

void FrameResourceManager::CreatePassCB(ID3D12Device *device) {
    UINT cbSize = (sizeof(PassConstants) + 255) & ~255; // 256 字节对齐

    CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_UPLOAD);
    auto desc = CD3DX12_RESOURCE_DESC::Buffer(cbSize);

    HRESULT hr =
        device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                        nullptr, IID_PPV_ARGS(&m_passCBResource));

    if (FAILED(hr)) {
        return;
    }

    hr = m_passCBResource->Map(0, nullptr, &m_passCBMapped);
    if (FAILED(hr)) {
        m_passCBResource.Reset();
        return;
    }
    m_passCBResource->SetName(L"PassCB");

    m_passCBAddress = m_passCBResource->GetGPUVirtualAddress();
}

FrameResourceManager::RingBufferEntry *FrameResourceManager::FindEntry(const std::string &name) {
    for (auto &entry : m_ringBuffers) {
        if (entry.name == name)
            return &entry;
    }
    return nullptr;
}

void FrameResourceManager::CollectRingBufferStats(std::vector<RingBufferStat> &out) const {
    out.clear();
    out.reserve(m_ringBuffers.size());
    for (const auto &entry : m_ringBuffers) {
        RingBufferStat stat;
        stat.name = entry.name;
        for (const auto &segment : entry.segments) {
            stat.capacity += segment.buffer.GetSize();
            stat.allocated += segment.buffer.GetAllocatedSize();
        }
        out.push_back(std::move(stat));
    }
}

uint64_t FrameResourceManager::GetRingBufferUsageBytes(const std::string &name) const {
    for (const auto &entry : m_ringBuffers) {
        if (entry.name != name)
            continue;
        uint64_t used = 0;
        for (const auto &segment : entry.segments)
            used += segment.buffer.GetAllocatedSize();
        return used;
    }
    return 0;
}

void FrameResourceManager::WarnMissingNameOnce(const std::string &name, const char *reason) const {
    // 同一名字只报一次：GetBufferResource 每帧都会查，缺键时会逐帧刷屏
    if (!m_warnedNames.insert(name).second)
        return;

    // 附带当前已注册的条目名，便于直接和调用点字符串对照（键名是字符串契约，无编译期约束）
    std::string registered;
    registered.reserve(m_ringBuffers.size() * 16);
    for (const auto &entry : m_ringBuffers) {
        if (!registered.empty())
            registered += ", ";
        registered += entry.name;
    }

    Logger::Logger::GetInstance()->Warn("[FrameResourceManager] '{}' —— {}；已注册条目（{} 个）: [{}]", name, reason,
                                        m_ringBuffers.size(), registered);
}

D3D12_GPU_VIRTUAL_ADDRESS FrameResourceManager::AllocateFrom(RingBuffer &buffer, const void *data, uint32_t size,
                                                             uint64_t fence, uint32_t alignment) {
    const D3D12_GPU_VIRTUAL_ADDRESS addr =
        data ? buffer.AllocateUpload(data, size, fence, alignment) : buffer.Allocate(size, fence, alignment);

    // 2026-12-02 资源日志（方向 B 多视口分段：DrawCommandsUAV / CompactInstanceData 等）：
    //   · 成功：**节流**输出（全局每 240 次一条；单次 ≥4MB 必报），带 size/alignment/offset/addr/环占用；
    //   · 失败：由 RingBuffer 侧必报（含环状态），这里不再重复。
    //   offset 是相对环基址的段内偏移，可直接与 RenderDoc 里的资源地址对照。
    const std::wstring &wname = buffer.GetName();
    const std::string name(wname.begin(), wname.end());
    if (addr != 0) {
        static uint64_t s_allocCalls = 0;
        ++s_allocCalls;
        const bool bigAlloc = size >= (4u << 20);
        if (bigAlloc || (s_allocCalls % 240) == 1) {
            const uint32_t offset = static_cast<uint32_t>(addr - buffer.GetGPUAddress());
            Logger::Logger::GetInstance()->Info("[RingBuffer] Allocate 成功: name={} size={} alignment={} offset={} "
                                                "addr=0x{:X} ringSize={} allocated={} "
                                                "fence={}",
                                                name, size, alignment, offset, static_cast<unsigned long long>(addr),
                                                buffer.GetSize(), buffer.GetAllocatedSize(), fence);
        }
    }
    return addr;
}

RingBuffer *FrameResourceManager::CreateSegment(RingBufferEntry &entry, uint32_t size, uint64_t fence) {

    if (!entry.allowExpand) {
        // 2026-12-02 资源日志：不允许扩容导致的分配失败——必报（含请求尺寸与当前总容量）
        uint32_t totalSizeNow = 0;
        for (const auto &seg : entry.segments)
            totalSizeNow += seg.buffer.GetSize();
        Logger::Logger::GetInstance()->Error(
            "[FrameResourceManager] 分配失败（allowExpand=false）: name={} 请求={} B 当前总容量={} B 段数={} fence={}",
            entry.name, size, totalSizeNow, entry.segments.size(), fence);
        return nullptr; // 不允许扩容
    }

    // 增长因子：1.5x 当前总大小（非翻倍——翻倍指数膨胀到 1GB 是本 bug 根因，见 Frame.md 策略 1）
    uint32_t totalSize = 0;

    for (const auto &seg : entry.segments)
        totalSize += seg.buffer.GetSize();

    uint32_t newSize = std::max(static_cast<uint32_t>(totalSize * 1.5f), size);

    if (newSize > entry.maxSize)
        newSize = entry.maxSize; // 硬上限

    if (newSize <= totalSize && totalSize >= entry.maxSize) {
        // 已达硬上限，扩容失败（VS 控制台日志 = OutputDebugStringW，含上传大小）
        wchar_t failMsg[256];
        swprintf_s(
            failMsg,
            L"[ERROR] FrameResourceManager: '%hs' ringbuffer 扩容失败: 已达 %u MB 硬上限 (upload %u B, total %u MB)\n",
            entry.name.c_str(), entry.maxSize / (1024 * 1024), size, totalSize / (1024 * 1024));
        OutputDebugStringW(failMsg);
        // 2026-12-02 资源日志：达到硬上限的扩容失败——必报（请求尺寸 / 当前总容量 / 上限）
        Logger::Logger::GetInstance()->Error(
            "[FrameResourceManager] 扩容失败（已达硬上限）: name={} 请求={} B 当前总={} B 上限={} B 段数={} fence={}",
            entry.name, size, totalSize, entry.maxSize, entry.segments.size(), fence);
        return nullptr; // 已达上限，明确失败而非无限增长
    }

    RingBufferEntry::Segment newSeg;
    std::wstring wname(entry.name.begin(), entry.name.end());
    wname += L"_seg";

    if (!newSeg.buffer.Initialize(m_device, newSize, wname, entry.heapType, entry.flags, entry.initialState)) {
        // 新段创建失败（VS 控制台日志 = OutputDebugStringW，含上传大小）
        wchar_t failMsg[256];
        swprintf_s(
            failMsg,
            L"[ERROR] FrameResourceManager: '%hs' 新段创建失败: buffer.Initialize(%u MB) 返回 false (upload %u B)\n",
            entry.name.c_str(), newSize / (1024 * 1024), size);
        OutputDebugStringW(failMsg);
        // 2026-12-02 资源日志：新段创建失败（显存不足/参数非法）——必报
        Logger::Logger::GetInstance()->Error(
            "[FrameResourceManager] 新段创建失败: name={} 新段={} B 请求={} B 当前总={} B 堆类型={} fence={}",
            entry.name, newSize, size, totalSize, static_cast<int>(entry.heapType), fence);
        return nullptr;
    }

    // 旧段保留在 segments（不销毁——旧段 GPU 地址可能仍被上一帧引用，销毁即悬垂/TDR）。
    // 旧段回收由 BeginFrame 按 fence 延迟执行
    entry.segments.push_back(std::move(newSeg));
    entry.currentSegment = static_cast<uint32_t>(entry.segments.size() - 1);
    entry.segments[entry.currentSegment].lastFence = fence;

    // 2026-12-02 资源日志：扩容成功——必报（旧总容量 → 新段容量、新段基址、段数、请求尺寸）。
    // 旧段保留在 segments 中按 fence 延迟回收，因此"段数"会短暂 >1，属预期。
    Logger::Logger::GetInstance()->Info(
        "[FrameResourceManager] 扩容成功: name={} 旧总={} B → 新段={} B 段数={} 请求={} B base=0x{:X} fence={}",
        entry.name, totalSize, newSize, entry.segments.size(), size,
        static_cast<unsigned long long>(entry.segments[entry.currentSegment].buffer.GetGPUAddress()), fence);

    return &entry.segments[entry.currentSegment].buffer;
}

void FrameResourceManager::Initialize(ID3D12Device *device, DescriptorHeapCollection *descriptorHeaps,
                                      const FrameResourceConfig &config) {
    if (m_initialized) {
        Shutdown();
    }

    m_device = device;

    // 创建 PassCB
    CreatePassCB(device);

    // 按配置创建环形缓冲区（段 0 = 配置初始段）
    for (const auto &rbCfg : config.ringBuffers) {
        auto &entry = m_ringBuffers.emplace_back();
        entry.name = rbCfg.name;
        entry.alignment = rbCfg.alignment;
        entry.allowExpand = rbCfg.allowExpand;
        entry.maxSize = rbCfg.maxSize;
        entry.heapType = ToD3D12HeapType(rbCfg.heapType);
        entry.flags = ToD3D12Flags(rbCfg.flags);
        entry.initialState = ToD3D12State(rbCfg.initialState);

        std::wstring wname(rbCfg.name.begin(), rbCfg.name.end());
        RingBufferEntry::Segment seg;
        seg.buffer.Initialize(device, rbCfg.initialSize, wname, entry.heapType, entry.flags, entry.initialState);
        entry.segments.push_back(std::move(seg));
        entry.currentSegment = 0;

        // L1 诊断（2026-11-01）：帧资源是【配置驱动】的——配置决定有哪些条目，代码用字符串去索引。
        // 两侧没有编译期约束、查找失败又静默返回 0/nullptr，所以把实际加载结果逐条打印出来，
        // 名字失配时可直接与调用点字符串对照（本文件 Allocate / GetBufferResource 的 Warn 会打出反查清单）。
        Logger::Logger::GetInstance()->Info(
            "[FrameResourceManager] ring='{}' heap={} flags=0x{:X} state={} size={}B align={} expand={} max={}B",
            entry.name, HeapTypeName(entry.heapType), static_cast<unsigned>(entry.flags),
            static_cast<unsigned>(entry.initialState), rbCfg.initialSize, rbCfg.alignment, rbCfg.allowExpand,
            rbCfg.maxSize);
    }

    // 配置可能热重载 → 缺失告警去重集合同步重置
    m_warnedNames.clear();
    Logger::Logger::GetInstance()->Info(
        "[FrameResourceManager] 已加载 {} 个 ring buffer 条目（键名契约 = Config/frame_resource.json）",
        m_ringBuffers.size());
    if (m_ringBuffers.empty()) {
        Logger::Logger::GetInstance()->Warn("[FrameResourceManager] 配置为空：此后所有 Allocate / "
                                            "GetBufferResource 都会失败（返回 0 / nullptr）");
    }

    m_passConstants = {};
    UpdatePassConstants();

    m_initialized = true;
}

void FrameResourceManager::Shutdown() {
    if (!m_initialized) {
        return;
    }

    for (auto &entry : m_ringBuffers) {
        // 2026-12-02 资源日志：关停销毁汇总——每条目一条（低频率，带段数与总容量）
        uint32_t totalBytes = 0;
        for (const auto &seg : entry.segments)
            totalBytes += seg.buffer.GetSize();
        Logger::Logger::GetInstance()->Info("[FrameResourceManager] 销毁: name={} 段数={} 总容量={} B", entry.name,
                                            entry.segments.size(), totalBytes);
        for (auto &seg : entry.segments)
            seg.buffer.Shutdown();
    }
    m_ringBuffers.clear();

    if (m_passCBResource) {
        if (m_passCBMapped) {
            m_passCBResource->Unmap(0, nullptr);
            m_passCBMapped = nullptr;
        }
        m_passCBResource.Reset();
    }

    m_device = nullptr;
    m_passCBAddress = 0;
    m_initialized = false;
}

void FrameResourceManager::BeginFrame(uint64_t completedFence, uint64_t nextFence) {
    if (!m_initialized)
        return;

    for (auto &entry : m_ringBuffers) {
        // 1. 每段 Reclaim（环形释放已完成帧空间）
        for (auto &seg : entry.segments)
            seg.buffer.Reclaim(completedFence);

        // 2. 旧段延迟回收：非当前段且 fence 已完成 → 移除（对齐 Frame.md ScheduleOldSegmentReclaim）。
        //    当前段保留（本帧分配用）；新段创建后旧段留在列表，等 GPU 用完（lastFence <= completedFence）才释放，
        //    杜绝扩容销毁 GPU 在用资源（悬垂/TDR）
        if (entry.segments.size() > 1) {
            for (size_t i = 0; i < entry.segments.size();) {
                if (i == entry.currentSegment) {
                    ++i;
                    continue;
                }
                if (entry.segments[i].lastFence <= completedFence) {
                    // 2026-12-02 资源日志：旧段被真正销毁——必报（名称/段容量/fence）。
                    // 这是"扩容后旧段何时真正释放"的唯一证据，长跑时用于确认没有段堆积。
                    Logger::Logger::GetInstance()->Info(
                        "[FrameResourceManager] 段销毁: name={} size={} B lastFence={} completedFence={} 剩余段数={}",
                        entry.name, entry.segments[i].buffer.GetSize(), entry.segments[i].lastFence, completedFence,
                        entry.segments.size() - 1);
                    entry.segments[i].buffer.Shutdown();
                    entry.segments.erase(entry.segments.begin() + i);
                    if (entry.currentSegment > i)
                        --entry.currentSegment;
                } else {
                    ++i;
                }
            }
        }
    }

    m_currentFence = nextFence;
}

D3D12_GPU_VIRTUAL_ADDRESS FrameResourceManager::GetPassCBAddress() const { return m_passCBAddress; }

void FrameResourceManager::UpdatePassConstants() {
    if (!m_initialized || !m_passCBMapped) {
        return;
    }

    memcpy(m_passCBMapped, &m_passConstants, sizeof(PassConstants));
}

D3D12_GPU_VIRTUAL_ADDRESS FrameResourceManager::Allocate(const std::string &name, const void *data, uint32_t size,
                                                         uint32_t alignment) {

    if (!m_initialized)
        return 0;

    RingBufferEntry *entry = FindEntry(name);
    if (!entry) {
        // L1 诊断：此前静默 return 0，配置缺条目/名字拼错时无任何提示，只在下游解引用时崩
        WarnMissingNameOnce(name, "Allocate 失败：配置中没有该条目（名字与 Config/frame_resource.json 不一致）");
        return 0;
    }

    // 显式 alignment 优先（SRV 元素对齐修复：GPUInstanceData=96B 需 96 对齐），否则用条目配置
    const uint32_t align = alignment ? alignment : entry->alignment;

    // 优先当前段（SRV 段偏移依赖单段连续性）；失败 → 新建更大段（旧段保留延迟回收）
    RingBuffer &cur = entry->segments[entry->currentSegment].buffer;

    if (entry->heapType == D3D12_HEAP_TYPE_UPLOAD || entry->heapType == D3D12_HEAP_TYPE_READBACK) {
        D3D12_GPU_VIRTUAL_ADDRESS addr = AllocateFrom(cur, data, size, m_currentFence, align);
        if (addr != 0) {
            entry->segments[entry->currentSegment].lastFence = m_currentFence;
            return addr;
        }
    } else {
        // DEFAULT 堆：不支持 CPU 上传，data 必须为 nullptr
        if (data != nullptr) {
            return 0;
        }
        // 只分配地址，不写入数据
        D3D12_GPU_VIRTUAL_ADDRESS addr = cur.Allocate(size, m_currentFence, align);
        if (addr != 0) {
            entry->segments[entry->currentSegment].lastFence = m_currentFence;
            return addr;
        }
    }

    // 当前段满 → 扩容新建段（1.5x 增长 + 256MB 上限，Frame.md 策略 1）
    RingBuffer *newSeg = CreateSegment(*entry, size, m_currentFence);
    if (!newSeg)
        return 0; // 扩容失败（原因已由 CreateSegment 输出 VS 控制台日志）

    if (entry->heapType == D3D12_HEAP_TYPE_UPLOAD || entry->heapType == D3D12_HEAP_TYPE_READBACK) {
        return AllocateFrom(*newSeg, data, size, m_currentFence, align);
    } else {
        if (data != nullptr) {
            return 0;
        }

        D3D12_GPU_VIRTUAL_ADDRESS newAddr = newSeg->Allocate(size, m_currentFence, align);

        if (newAddr == 0) {
            // 防御性日志：新段大小 >= size，正常不应发生；若发生说明对齐开销超出预算
            wchar_t failMsg[256];
            swprintf_s(failMsg, L"[ERROR] FrameResourceManager: '%hs' 扩容后分配仍失败 (upload %u B, new seg %u MB)\n",
                       entry->name.c_str(), size, newSeg->GetSize() / (1024 * 1024));
            OutputDebugStringW(failMsg);
        }

        if (newAddr != 0) {
            entry->segments[entry->currentSegment].lastFence = m_currentFence;
        }

        return newAddr;
    }
}

void *FrameResourceManager::GetCPUAddress(uint32_t offset) {
    if (!m_initialized) {
        return nullptr;
    }

    // 默认返回第一个 RingBuffer 的 CPU 地址（通常为 ObjectCB）
    if (!m_ringBuffers.empty() && !m_ringBuffers[0].segments.empty()) {
        return m_ringBuffers[0].segments[0].buffer.GetCPUAddress(offset);
    }
    return nullptr;
}

ID3D12Resource *FrameResourceManager::GetBufferResource(const std::string &name) const {
    for (const auto &entry : m_ringBuffers) {
        if (entry.name == name) {
            if (entry.segments.empty()) {
                // 条目存在但还没建段：通常是本帧上游尚未 Allocate 过（首帧/空场景），也可能是初始化失败
                WarnMissingNameOnce(
                    name,
                    "GetBufferResource 失败：条目存在但尚无段（本帧上游尚未 Allocate，或 RingBuffer 初始化失败）");
                return nullptr;
            }
            // 当前段资源（Allocate 固定分配在当前段，SRV 段偏移 = GPU地址 - 当前段基址）
            return entry.segments[entry.currentSegment].buffer.GetResource();
        }
    }
    // L1 诊断：此前静默 return nullptr，与「段未建」的返回值无法区分
    WarnMissingNameOnce(name, "GetBufferResource 失败：配置中没有该条目（名字与 Config/frame_resource.json 不一致）");
    return nullptr;
}

} // namespace DX12Engine::Renderer
