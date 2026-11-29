#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>
#include <utility>

namespace ccgsl {

struct AddonInstallRequest {
    std::string source, projectId, slug, title;
    std::string gameVersion, loader, versionId;
    int cfLoader = 0;
    std::filesystem::path directory;
};

struct AddonInstallFile {
    std::string source, projectId, versionId, title, url, fileName, sha1;
    std::filesystem::path directory;
    std::uint64_t size = 0;
    bool installed = false;
    bool dependency = false;
    std::string sha256;
};

struct AddonInstallPlan {
    std::vector<AddonInstallFile> files;
    std::string error;
};

// On a background MTA thread, return installable version IDs and labels, sorted like automatic selection.
std::vector<std::pair<std::string, std::string>> listAddonVersions(
    const AddonInstallRequest& request, bool mirror, const std::function<bool()>& cancelled);

// Call on a background MTA thread. Installed files carry their actual local names.
AddonInstallPlan resolveAddonInstallPlan(const std::vector<AddonInstallRequest>& roots,
                                        bool mirror, const std::function<bool()>& cancelled);
} // namespace ccgsl
