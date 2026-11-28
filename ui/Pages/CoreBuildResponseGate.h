#pragma once

#include "core/CCGSLDownloadApi.h"
#include <string>

namespace ccgsl::ui {

// Sampled on the UI thread when a queued response is delivered, not when its
// network request completes. selectedVersion is the real picker value;
// requestedVersion is the value StartCoreDownload uses for record/route context.
struct CoreBuildResponseView {
    bool dialogOpen = false;
    std::string source;
    std::string core;
    std::string selectedVersion;
    std::string requestedVersion;
};

inline bool shouldApplyCoreBuildResponse(const CoreBuildResponseView& view,
                                         const std::string& responseSource,
                                         const ccgsl::CoreTarget& target)
{
    if (!view.dialogOpen || (responseSource != "CoreYun" && responseSource != "FastMirror")
        || view.core.empty() || view.selectedVersion.empty() || view.requestedVersion.empty()
        || target.coreType.empty() || target.mcVersion.empty()) return false;
    return view.source == responseSource && view.core == target.coreType
        && view.selectedVersion == target.mcVersion && view.requestedVersion == target.mcVersion;
}

// No request ID exists in CoreTarget. Repeated snapshots for the exact same
// source/core/version are valid here; this guard does not claim newest-generation
// ordering for identical targets or identify an older same-target dialog request.

} // namespace ccgsl::ui
