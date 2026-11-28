#pragma once

// CoreYun builds can contain a server distribution plus dependency files, or
// packages for different operating systems. A Windows card must not silently
// expose files[0]. Keep this decision independent of HTTP/WinUI for fixture tests.
#include "nlohmann/json.hpp"

#include <cstddef>
#include <initializer_list>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace ccgsl {

enum class CoreYunFileSelectionStatus {
    Selected,
    InvalidMetadata,
    NoWindowsCore,
    ConflictingPlatform,
    AmbiguousCore,
    MissingQuiltDistribution,
    MissingSpongeDistribution,
};

struct CoreYunFileSelection {
    CoreYunFileSelectionStatus status = CoreYunFileSelectionStatus::InvalidMetadata;
    std::size_t index = (std::numeric_limits<std::size_t>::max)();
    nlohmann::json file = nullptr;
    bool ok() const { return status == CoreYunFileSelectionStatus::Selected; }
};

inline const char* coreYunFileSelectionMessage(CoreYunFileSelectionStatus status)
{
    switch (status) {
    case CoreYunFileSelectionStatus::NoWindowsCore:
        return "此构建没有可识别的 Windows 核心文件，请换一个构建。";
    case CoreYunFileSelectionStatus::ConflictingPlatform:
        return "镜像文件的平台标记不一致，请换一个构建或联系镜像维护者。";
    case CoreYunFileSelectionStatus::AmbiguousCore:
        return "此构建包含多个可用核心，暂不能自动选择，请换一个构建或联系镜像维护者。";
    case CoreYunFileSelectionStatus::MissingQuiltDistribution:
        return "此 Quilt 构建缺少可识别的完整核心包，请换一个构建或联系镜像维护者。";
    case CoreYunFileSelectionStatus::MissingSpongeDistribution:
        return "此 Sponge 构建缺少与类型和版本对应的主文件，请换一个构建或联系镜像维护者。";
    case CoreYunFileSelectionStatus::InvalidMetadata:
        return "镜像核心文件信息不完整，请刷新后重试或换一个构建。";
    case CoreYunFileSelectionStatus::Selected:
    default:
        return "";
    }
}

namespace coreYunFileSelectionDetail {

inline std::string text(const nlohmann::json& object, const char* key)
{
    if (!object.is_object()) return {};
    const auto found = object.find(key);
    return found != object.end() && found->is_string() ? found->get<std::string>() : std::string();
}

inline std::string lowerAscii(std::string value)
{
    for (char& c : value) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return value;
}

inline bool endsWith(const std::string& value, const char* suffix)
{
    const std::string ending(suffix);
    return value.size() >= ending.size() && value.compare(value.size() - ending.size(), ending.size(), ending) == 0;
}

inline bool asciiWord(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

inline bool hasWord(const std::string& lower, const char* word)
{
    const std::string needle(word);
    for (std::size_t at = lower.find(needle); at != std::string::npos; at = lower.find(needle, at + 1)) {
        const std::size_t end = at + needle.size();
        if ((at == 0 || !asciiWord(lower[at - 1])) && (end == lower.size() || !asciiWord(lower[end]))) return true;
    }
    return false;
}

struct PlatformHints {
    bool windows = false;
    bool other = false;
    bool otherArchitecture = false;
};

inline void addPlatformHints(PlatformHints& hints, const std::string& text)
{
    const std::string lower = lowerAscii(text);
    for (const char* word : {"windows", "win", "win32", "win64"})
        hints.windows = hints.windows || hasWord(lower, word);
    for (const char* word : {"linux", "unix", "macos", "osx", "darwin", "android", "freebsd"})
        hints.other = hints.other || hasWord(lower, word);
    for (const char* word : {"arm64", "aarch64"})
        hints.otherArchitecture = hints.otherArchitecture || hasWord(lower, word);
}

inline bool addDeclaredPlatformHints(PlatformHints& hints, const nlohmann::json& object)
{
    for (const char* key : {"platform", "os", "arch"}) {
        const auto found = object.find(key);
        if (found == object.end() || found->is_null()) continue;
        if (!found->is_string()) return false;
        const std::string value = lowerAscii(found->get<std::string>());
        if (value.empty()) continue;
        PlatformHints declared;
        addPlatformHints(declared, value);
        const bool neutral = value == "any" || value == "all" || value == "universal"
            || value == "portable" || value == "java" || value == "jvm";
        const bool x64OrX86 = value == "x64" || value == "amd64" || value == "x86_64"
            || value == "x86" || value == "i386" || value == "i686";
        if (!declared.windows && !declared.other && !declared.otherArchitecture
            && !neutral && !(std::string(key) == "arch" && x64OrX86)) return false;
        hints.windows = hints.windows || declared.windows;
        hints.other = hints.other || declared.other;
        hints.otherArchitecture = hints.otherArchitecture || declared.otherArchitecture;
    }
    return true;
}

inline bool baseName(const std::string& value)
{
    if (value.empty() || value == "." || value == "..") return false;
    for (unsigned char c : value)
        if (c < 0x20 || c == 0x7f || c == '/' || c == '\\' || c == ':') return false;
    return value.back() != '.' && value.back() != ' ';
}

inline bool artifactName(const std::string& file)
{
    const std::string lower = lowerAscii(file);
    if (!baseName(file) || endsWith(lower, "-sources.jar") || endsWith(lower, "-javadoc.jar")
        || endsWith(lower, "-tests.jar")) return false;
    for (const char* ending : {".jar", ".zip", ".exe", ".bat", ".cmd", ".phar"})
        if (endsWith(lower, ending)) return true;
    return false;
}

inline bool fileComponent(const std::string& value)
{
    if (value.empty() || value.size() > 128 || value == "." || value == "..") return false;
    for (char c : value)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
              || c == '.' || c == '_' || c == '-')) return false;
    return true;
}

inline bool spongeFamily(const std::string& type)
{
    return type == "sponge" || type == "spongevanilla" || type == "spongeforge" || type == "spongeneo";
}

inline bool spongeMainFile(const std::string& name, const std::string& type,
                          const std::string& mc, const std::string& build)
{
    if (!fileComponent(mc) || !fileComponent(build)) return false;
    const std::string context = build.compare(0, mc.size() + 1, mc + "-") == 0
        ? build : mc + "-" + build;
    // SpongeVanilla is a server wrapper; SpongeForge/Neo are loader mods.
    // Choosing their published main file does not make those mods standalone
    // servers or install the required Forge/NeoForge environment.
    for (const char* family : {"spongevanilla", "spongeforge", "spongeneo"}) {
        if (type != "sponge" && type != family) continue;
        const std::string prefix = std::string(family) + "-" + context;
        if (name == prefix + ".jar" || name == prefix + "-universal.jar") return true;
    }
    return false;
}

inline bool spongeVanillaDependency(const std::string& name, const std::string& mc)
{
    // Only interpreted under an explicit Sponge type and exact main-file
    // contract. The same filenames remain valid cores for ordinary Vanilla.
    return name == "minecraft.jar" || name == "minecraft_server." + mc + ".jar";
}

} // namespace coreYunFileSelectionDetail

inline CoreYunFileSelection selectCoreYunWindowsCoreFile(
    const nlohmann::json& build, const std::string& type, const std::string& gameVersion)
{
    using namespace coreYunFileSelectionDetail;
    CoreYunFileSelection result;
    if (!build.is_object()) return result;
    const auto found = build.find("files");
    if (found == build.end() || !found->is_array() || found->empty()) return result;

    const std::string lowerType = lowerAscii(type);
    const bool quilt = lowerType == "quilt";
    const bool sponge = spongeFamily(lowerType);
    const std::string buildLabel = text(build, "build").empty() ? text(build, "folder") : text(build, "build");
    std::string quiltFile;
    if (quilt) {
        const std::string label = text(build, "build").empty() ? text(build, "folder") : text(build, "build");
        // Actual CoreYun Quilt metadata lists minecraft.jar (Vanilla dependency)
        // before quilt-<MC>-<loader>.zip. Only the exact distribution contract is
        // evidence of the requested loader; neither array position nor .jar wins.
        if (!fileComponent(gameVersion) || !fileComponent(label)) {
            result.status = CoreYunFileSelectionStatus::MissingQuiltDistribution;
            return result;
        }
        quiltFile = lowerAscii("quilt-" + gameVersion + "-" + label + ".zip");
    }
    std::vector<std::size_t> candidates;
    bool sawConflict = false;
    bool sawInvalidPlatform = false;
    for (std::size_t i = 0; i < found->size(); ++i) {
        const auto& file = (*found)[i];
        const std::string name = text(file, "file");
        if (!artifactName(name) || text(file, "url").empty()) continue;
        if (quilt && lowerAscii(name) != quiltFile) continue;
        PlatformHints hints;
        if (!addDeclaredPlatformHints(hints, build) || !addDeclaredPlatformHints(hints, file)) {
            sawInvalidPlatform = true;
            continue;
        }
        // BDS publishes two builds named Windows版/Linux版 with otherwise
        // identical ZIP filenames. Endstone instead marks its individual files.
        const std::string label = lowerAscii(text(build, "build"));
        if (label == "windows版" || label == "linux版" || label == "windows"
            || label == "linux" || label == "macos" || label == "darwin")
            addPlatformHints(hints, label);
        addPlatformHints(hints, text(file, "kind"));
        addPlatformHints(hints, name);
        if (hints.windows && hints.other) { sawConflict = true; continue; }
        if (hints.other || hints.otherArchitecture) continue;
        candidates.push_back(i);
    }
    if (sponge && !sawConflict && !sawInvalidPlatform) {
        std::vector<std::size_t> mainFiles;
        bool unknownPrimary = false;
        for (std::size_t index : candidates) {
            const std::string name = lowerAscii(text((*found)[index], "file"));
            if (spongeMainFile(name, lowerType, lowerAscii(gameVersion), lowerAscii(buildLabel))) {
                mainFiles.push_back(index);
            } else if (!spongeVanillaDependency(name, lowerAscii(gameVersion))) {
                unknownPrimary = true;
            }
        }
        if (unknownPrimary) {
            result.status = mainFiles.empty() ? CoreYunFileSelectionStatus::MissingSpongeDistribution
                                             : CoreYunFileSelectionStatus::AmbiguousCore;
            return result;
        }
        candidates = std::move(mainFiles);
    }
    if (sawConflict) {
        result.status = CoreYunFileSelectionStatus::ConflictingPlatform;
    } else if (sawInvalidPlatform) {
        result.status = CoreYunFileSelectionStatus::InvalidMetadata;
    } else if (candidates.size() > 1) {
        result.status = CoreYunFileSelectionStatus::AmbiguousCore;
    } else if (candidates.empty()) {
        result.status = quilt ? CoreYunFileSelectionStatus::MissingQuiltDistribution
            : sponge ? CoreYunFileSelectionStatus::MissingSpongeDistribution
                     : CoreYunFileSelectionStatus::NoWindowsCore;
    } else {
        result.status = CoreYunFileSelectionStatus::Selected;
        result.index = candidates.front();
        result.file = (*found)[result.index];
    }
    return result;
}

} // namespace ccgsl
