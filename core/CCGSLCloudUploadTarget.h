#pragma once

#include <algorithm>
#include <string>
#include <vector>

namespace ccgsl::cloud {

enum class CloudUploadTargetDecision { None, WaitForScan, SelectOnlyTarget, TargetMissing };

// A navigation request must survive an in-flight scan, even when old cards exist.
inline CloudUploadTargetDecision decideCloudUploadTarget(const std::string& target,
                                                         bool scanInFlight,
                                                         const std::vector<std::string>& names)
{
    if (target.empty()) return CloudUploadTargetDecision::None;
    if (scanInFlight) return CloudUploadTargetDecision::WaitForScan;
    return std::find(names.begin(), names.end(), target) != names.end()
        ? CloudUploadTargetDecision::SelectOnlyTarget : CloudUploadTargetDecision::TargetMissing;
}

} // namespace ccgsl::cloud
