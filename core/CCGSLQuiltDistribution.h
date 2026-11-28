#pragma once

#include "nlohmann/json.hpp"

#include <functional>
#include <atomic>
#include <cstdint>
#include <string>

namespace ccgsl {

struct QuiltDistributionInfo {
    bool recognized = false;
    std::string minecraftVersion;
    std::string loaderVersion;
};

// Inert inspection only. A general modpack is not a Quilt distribution.
QuiltDistributionInfo inspectQuiltDistribution(const std::string& zipPath);

struct PreparedQuiltDistribution {
    bool ok = false;
    std::string error;
    // Static diagnostic categories only: never an exception message or URL.
    std::string errorStage;
    std::int32_t systemError = 0;
    std::string directory;
    QuiltDistributionInfo identity;
    int requiredJavaMajor = 0;
    nlohmann::json serverExtraData = nlohmann::json::object();
};

// Prepares a new private staging directory. No Java process, EULA acceptance,
// server registration or game start. Both artifacts must match CoreYun hashes.
PreparedQuiltDistribution prepareQuiltDistribution(
    const std::string& zipPath,
    const std::function<void(const std::string&)>& status = {},
    const std::atomic<bool>* cancel = nullptr);

} // namespace ccgsl
