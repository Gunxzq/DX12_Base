#pragma once

#include "Asset/IO/Loader/SkeletonLoader.h"
#include "BackgroundExecutor.h"
#include "Resource/Manager/SkeletonManager.h"
#include "Resource/Struct/SkeletonHandle.h"
#include <string>

namespace DX12Engine::Async {

// ========================================================================
// SkeletonLoadTask — 从 .bone 骨架资产（JSON）异步加载
//
// 数据流：
//   cpuWork (后台线程): 读取文件 → 解析 JSON → 填充 SkeletonData
//   onComplete (主线程): 注册到 SkeletonManager
// 无需 gpuWork（纯 CPU 任务，onComplete 通过 DeferToMainThread 延后到主线程）
// ========================================================================

struct SkeletonLoadResult {
    Resource::SkeletonHandle handle;
};

class SkeletonLoadTask {
public:
    static LoadTask Create(const std::string &filePath, Resource::SkeletonManager *skeletonMgr,
                           std::shared_ptr<SkeletonLoadResult> outResult = nullptr) {
        LoadTask task;
        task.name = "SkeletonLoad:" + filePath;

        auto data = std::make_shared<Resource::SkeletonData>();
        auto result = outResult ? outResult : std::make_shared<SkeletonLoadResult>();
        auto path = std::make_shared<std::string>(filePath);

        // cpuWork（后台线程）：只做文件读取 + JSON 解析（不调非线程安全的 Manager）
        task.cpuWork = [data, path]() {
            std::string parseError;
            if (!Resource::ParseSkeletonFile(*path, *data, parseError)) {
                OutputDebugStringA(
                    ("[SkeletonLoadTask] FAILED to parse: " + *path + " | " + parseError + "\n").c_str());
            }
        };

        // onComplete（主线程，通过 BackgroundExecutor::DeferToMainThread 延后执行）
        task.onComplete = [data, skeletonMgr, result](bool success) {
            if (!success || !skeletonMgr || !data->IsValid())
                return;

            result->handle = skeletonMgr->RegisterSkeleton(*data);

            char buf[256];
            sprintf_s(buf, "[SkeletonLoadTask] RegisterSkeleton done: handle=%s\n",
                      result->handle.IsValid() ? "valid" : "INVALID");
            OutputDebugStringA(buf);
        };

        return task;
    }
};

} // namespace DX12Engine::Async
