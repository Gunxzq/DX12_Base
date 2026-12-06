#pragma once

#include "Asset/IO/Loader/AnimLoader.h"
#include "BackgroundExecutor.h"
#include "Resource/Manager/AnimationManager.h"
#include "Resource/Struct/ClipHandle.h"
#include <string>
#include <vector>

namespace DX12Engine::Async {

// ========================================================================
// AnimationLoadTask — 从 .anim 动画剪辑资产（JSON）异步加载
//
// 数据流：
//   cpuWork (后台线程): 读取文件 → 解析 JSON → 填充 AnimationClip（按骨骼名匹配）
//   onComplete (主线程): 注册到 AnimationManager
// 无需 gpuWork（纯 CPU 任务，onComplete 通过 DeferToMainThread 延后到主线程）
//
// 注意：boneNames 在任务创建时（主线程）从 SkeletonManager 拷贝一份值传递，
// 后台线程只读该拷贝，不触碰非线程安全的 Manager。
// ========================================================================

struct AnimationLoadResult {
    Resource::ClipHandle handle;
};

class AnimationLoadTask {
public:
    static LoadTask Create(const std::string &filePath, Resource::AnimationManager *animMgr,
                           const std::vector<std::string> &boneNames,
                           std::shared_ptr<AnimationLoadResult> outResult = nullptr) {
        LoadTask task;
        task.name = "AnimationLoad:" + filePath;

        auto clip = std::make_shared<Resource::AnimationClip>();
        auto result = outResult ? outResult : std::make_shared<AnimationLoadResult>();
        auto path = std::make_shared<std::string>(filePath);
        auto names = std::make_shared<std::vector<std::string>>(boneNames);

        // cpuWork（后台线程）：只做文件读取 + JSON 解析（不调非线程安全的 Manager）
        task.cpuWork = [clip, path, names]() {
            std::string parseError;
            if (!Resource::ParseAnimationFile(*path, *clip, *names, parseError)) {
                OutputDebugStringA(
                    ("[AnimationLoadTask] FAILED to parse: " + *path + " | " + parseError + "\n").c_str());
            }
        };

        // onComplete（主线程，通过 BackgroundExecutor::DeferToMainThread 延后执行）
        task.onComplete = [clip, animMgr, result](bool success) {
            if (!success || !animMgr || clip->BoneAnimations.empty())
                return;

            result->handle = animMgr->RegisterClip(*clip);

            char buf[256];
            sprintf_s(buf, "[AnimationLoadTask] RegisterClip done: handle=%s\n",
                      result->handle.IsValid() ? "valid" : "INVALID");
            OutputDebugStringA(buf);
        };

        return task;
    }
};

} // namespace DX12Engine::Async
