#pragma once

#include "core/CCGSLAddonInstallPlan.h"
#include "core/CCGSLServerManager.h"

namespace ccgsl::ui {

struct ModQueueResult {
    size_t added = 0;
    size_t dependenciesAdded = 0;
    size_t present = 0;
    std::string error;
};

using ModQueueProgress = std::function<void(const std::string& message, size_t done, size_t total)>;

// Called on a worker thread. The requests describe one server and one validated directory per root.
ModQueueResult installModQueue(const std::string& serverName, const ServerInstanceToken& owner,
    const std::filesystem::path& root, const std::vector<AddonInstallRequest>& requests, bool mirror,
    const std::function<bool()>& cancelled, const ModQueueProgress& progress);

} // namespace ccgsl::ui
