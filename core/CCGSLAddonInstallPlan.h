#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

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

// Call on a background MTA thread. Installed files carry their actual local names.
AddonInstallPlan resolveAddonInstallPlan(const std::vector<AddonInstallRequest>& roots,
                                        bool mirror, const std::function<bool()>& cancelled);
} // namespace ccgsl
