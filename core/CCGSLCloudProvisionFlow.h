#pragma once

#include <atomic>
#include <functional>
#include <string>

namespace ccgsl::cloud {

// The data restore happens before this transaction. There is deliberately no
// start-server, delete-payload or accept-EULA callback in this interface.
struct CloudEnvironmentSteps {
    std::function<bool()> prepareJava;
    std::function<bool()> prepareCore;
    std::function<bool()> mergeRuntimeFiles;
    std::function<bool()> saveConfig;
};

struct CloudEnvironmentState {
    bool javaPrepared = false;
    bool corePrepared = false;
    bool filesMerged = false;
    bool configWritten = false;
    bool canceled = false;
    bool ready = false;
};

inline bool runCloudEnvironmentSteps(const CloudEnvironmentSteps& steps, bool needsCore,
                                     const std::atomic<bool>* cancel,
                                     CloudEnvironmentState& state, std::string& error)
{
    state = {};
    const auto allowed = [&]() {
        if (cancel && cancel->load()) {
            state.canceled = true;
            error = "已取消环境准备";
            return false;
        }
        return true;
    };
    const auto run = [&](const std::function<bool()>& step) {
        if (!allowed()) return false;
        if (!step || !step()) {
            (void)allowed();
            if (error.empty()) error = "环境准备未完成，请稍后重试";
            return false;
        }
        return allowed();
    };
    if (!run(steps.prepareJava)) return false;
    state.javaPrepared = true;
    if (needsCore) {
        if (!run(steps.prepareCore)) return false;
        state.corePrepared = true;
        if (!run(steps.mergeRuntimeFiles)) return false;
        state.filesMerged = true;
    } else {
        state.corePrepared = true;
    }
    if (!run(steps.saveConfig)) return false;
    state.configWritten = true;
    state.ready = true;
    return true;
}

} // namespace ccgsl::cloud
