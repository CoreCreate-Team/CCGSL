#pragma once

#include <string>
#include "CCGSLCloudProvision.h"

namespace ccgsl::cloud {

enum class CloudRetryPlanSource { None, Memory, Saved };

struct CloudRetryPlanChoice {
    CloudRetryPlanSource source = CloudRetryPlanSource::None;
    CloudInitPlan plan;
    bool available() const { return source != CloudRetryPlanSource::None; }
};

// `savedLoaded` may only mean loadCloudInitForServer(targetServer, ...) succeeded
// for that exact protected serverconfig directory. No package/user-world path is
// accepted here. This pure choice never downloads, probes Java or writes files.
inline CloudRetryPlanChoice selectCloudRetryPlan(const std::string& targetServer,
                                                 const std::string& memoryServer,
                                                 const CloudInitPlan& memory,
                                                 bool savedLoaded,
                                                 const CloudInitPlan& saved)
{
    CloudRetryPlanChoice choice;
    if (targetServer.empty()) return choice;
    std::string reason;
    if (memoryServer == targetServer && canProvisionCloudRestore(memory, reason)) {
        choice.source = CloudRetryPlanSource::Memory;
        choice.plan = memory;
    } else if (savedLoaded && canProvisionCloudRestore(saved, reason)) {
        choice.source = CloudRetryPlanSource::Saved;
        choice.plan = saved;
    }
    return choice;
}

struct CloudRetryOfferFacts {
    bool configWritable = false;
    bool targetDirectoryExists = false;
    bool running = false;
    // A known missing file/dependency or a persisted pending state, not merely
    // failure to prove a loader's complete inventory from a single core JAR.
    bool environmentIncomplete = false;
};

inline bool shouldOfferSavedCloudRetry(const std::string& targetServer,
                                       const CloudRetryOfferFacts& facts,
                                       bool savedLoaded, const CloudInitPlan& saved)
{
    return facts.configWritable && facts.targetDirectoryExists && !facts.running
        && facts.environmentIncomplete
        && selectCloudRetryPlan(targetServer, {}, {}, savedLoaded, saved).available();
}

} // namespace ccgsl::cloud
