#pragma once

#include "CCGSLAddonInstallPlan.h"

namespace ccgsl {

// All downloads have been verified and destinations prepared. Remove byte-identical
// aliases from the publish set and reject overlapping loader IDs before the first move.
std::string checkAddonIdentities(const std::vector<AddonInstallFile>& files,
                                 const std::vector<std::filesystem::path>& staged,
                                 std::vector<bool>& needed, size_t& present,
                                 const std::function<bool()>& cancelled);

} // namespace ccgsl
