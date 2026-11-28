#pragma once

// Shared by installer inspection, installation and cloud restore. Only known,
// anchored product/MC prefixes are normalized; versions are never fuzzy-matched.
#include "CCGSLJsonSafe.h"
#include <algorithm>
#include <cctype>
#include <regex>
#include <string>

namespace ccgsl {

inline std::string normalizeForgeLoaderVersion(std::string version,
                                                const std::string& minecraft,
                                                bool neoForge)
{
    static const std::regex mc(R"(1\.[0-9]+(?:\.[0-9]+)?)");
    if (!std::regex_match(minecraft, mc) || version.empty() || version.size() > 140) return {};
    const auto mcPrefix = minecraft + "-";
    if (version.rfind(mcPrefix, 0) == 0) version.erase(0, mcPrefix.size());
    else if (version.rfind("1.", 0) == 0 && version.find('-') != std::string::npos)
        return {}; // An explicit different Minecraft identity cannot be stripped.
    auto lower = version;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    const std::string family = neoForge ? "neoforge" : "forge";
    if (lower.rfind(family + "-", 0) == 0) version.erase(0, family.size() + 1);
    else if (lower.rfind(family, 0) == 0 && version.size() > family.size()
             && std::isdigit(static_cast<unsigned char>(version[family.size()])))
        version.erase(0, family.size()); // Older Forge versionInfo.id form.
    static const std::regex loader(R"([0-9]+(?:\.[0-9]+)+(?:[-+][A-Za-z0-9._]+)*)");
    return std::regex_match(version, loader) ? version : std::string();
}

struct ForgeInstallerIdentity {
    bool ok = false;
    bool isNeoForge = false;
    std::string mcVersion;
    std::string forgeVersion;
};

inline ForgeInstallerIdentity parseForgeInstallerIdentity(const nlohmann::json& profile)
{
    ForgeInstallerIdentity result;
    const auto version = jsonString(profile, "version");
    const auto versionInfoId = jsonString(jsonObject(profile, "versionInfo"), "id");
    const auto id = jsonString(profile, "id");
    const auto value = !versionInfoId.empty() ? versionInfoId : (!version.empty() ? version : id);
    auto minecraft = jsonString(profile, "minecraft");
    if (minecraft.empty() && value.rfind("1.", 0) == 0) {
        const auto dash = value.find('-');
        if (dash != std::string::npos) minecraft = value.substr(0, dash);
    }
    if (minecraft.empty()) return result;
    auto suffix = value;
    const auto prefix = minecraft + "-";
    if (suffix.rfind(prefix, 0) == 0) suffix.erase(0, prefix.size());
    auto lower = suffix;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    const bool neo = lower.rfind("neoforge", 0) == 0;
    if (!neo && lower.rfind("forge", 0) != 0) return result;
    const auto loader = normalizeForgeLoaderVersion(value, minecraft, neo);
    if (loader.empty()) return result;
    result.ok = true;
    result.isNeoForge = neo;
    result.mcVersion = minecraft;
    result.forgeVersion = loader;
    return result;
}

} // namespace ccgsl
