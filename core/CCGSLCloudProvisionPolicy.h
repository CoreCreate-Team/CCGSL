#pragma once

// Portable policy for cloud restore. Package metadata selects a known product
// and an exact version; it never supplies an executable command or a URL.
#include <algorithm>
#include <cctype>
#include <functional>
#include <iterator>
#include <regex>
#include <string>
#include <vector>
#include "nlohmann/json.hpp"
#include "CCGSLForgeIdentity.h"
#include "CCGSLCloudInit.h"
#include "CCGSLCoreMirrors.h"

namespace ccgsl::cloud {

struct CloudProvisionRequest {
    std::string serverType;
    std::string minecraftVersion;
    std::string coreVersion;
    std::string coreBuild;
    std::string coreFileName;
    std::string coreSha256;
    long long coreBytes = 0;
    int javaMajor = 0;
    std::string artifactKind = "runtime-jar";
    std::string sourceArtifactFileName;
    std::string sourceArtifactSha256;
    long long sourceArtifactBytes = 0;
};

struct CloudProvisionArtifact {
    std::string fileName;
    std::string url;
    std::string sha1;
    std::string sha256;
    long long bytes = 0;
    bool sameOriginalFile = false;
    bool sameSourceArtifact = false;
};

inline std::string provisionLower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

inline bool provisionVersionToken(const std::string& s)
{
    if (s.empty() || s.size() > 100 || s == "." || s == "..") return false;
    for (const unsigned char c : s) {
        if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_' || c == '+')) return false;
    }
    const auto low = provisionLower(s);
    return low != "latest" && low != "recommended" && low != "stable";
}

inline bool provisionBaseName(const std::string& s)
{
    if (s.empty() || s.size() > 180 || s.front() == '.' || s.back() == '.' || s.back() == ' ')
        return false;
    for (const unsigned char c : s) {
        if (c < 32 || c == 127 || c == '/' || c == '\\' || c == ':' || c == '"'
            || c == '<' || c == '>' || c == '|' || c == '*' || c == '?') return false;
    }
    const auto low = provisionLower(s);
    const auto dot = low.find('.');
    const auto stem = low.substr(0, dot);
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") return false;
    if (stem.size() == 4 && (stem.substr(0, 3) == "com" || stem.substr(0, 3) == "lpt")
        && stem[3] >= '1' && stem[3] <= '9') return false;
    return true;
}

inline bool provisionBuildToken(const std::string& s)
{
    if (provisionVersionToken(s)) return true;
    return cloudInitSafeHashBuild(s);
}

inline bool provisionHex(const std::string& value, size_t length)
{
    return value.size() == length && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return std::isxdigit(c) != 0;
    });
}

inline std::string provisionType(std::string type)
{
    type = provisionLower(type);
    if (type == "minecraft" || type == "mojang") type = "vanilla";
    return type;
}

inline bool provisionKnownType(const std::string& type)
{
    static const std::vector<std::string> known{
        "vanilla", "paper", "purpur", "spigot", "pufferfish", "leaves", "leaf", "folia", "canvas",
        "forge", "neoforge", "fabric", "quilt", "mohist", "arclight", "aspaper"
    };
    return std::find(known.begin(), known.end(), provisionType(type)) != known.end();
}

// Fixed TLS origins only. Paths and temporary signed queries come from these
// services, never from the archive. Userinfo, ports and fragments are rejected.
inline bool trustedProvisionUrl(const std::string& url, bool fabricService = false)
{
    if (url.rfind("https://", 0) != 0 || url.size() > 8192) return false;
    const auto end = url.find_first_of("/?#", 8);
    const auto host = provisionLower(url.substr(8, end == std::string::npos ? end : end - 8));
    if (host.empty() || host.find_first_of("@:\\") != std::string::npos
        || url.find('#') != std::string::npos) return false;
    for (const unsigned char c : url) if (c <= 32 || c == 127) return false;
    if (host == kCoreMirrorsHost || host == "coreyun.net" || (host.size() > 12
        && host.compare(host.size() - 12, 12, ".coreyun.net") == 0)) return true;
    return fabricService && (host == "meta.fabricmc.net" || host == "maven.fabricmc.net");
}

inline bool provisionExactRuntimeFamily(const std::string& type)
{
    const auto normalized = provisionType(type);
    return normalized == "mohist" || normalized == "arclight" || normalized == "aspaper"
        || normalized == "leaf";
}

inline bool validateProvisionRequest(const CloudProvisionRequest& r, std::string& error)
{
    error.clear();
    if (!provisionKnownType(r.serverType)) error = "请先选择服务器核心类型";
    else if (!provisionVersionToken(r.minecraftVersion)) error = "请先选择 Minecraft 版本";
    else if (!r.coreVersion.empty() && !provisionVersionToken(r.coreVersion)) error = "核心版本无效";
    else if (!r.coreBuild.empty() && !provisionBuildToken(r.coreBuild)) error = "核心构建号无效";
    else if (!r.coreFileName.empty() && !provisionBaseName(r.coreFileName)) error = "核心文件名无效";
    else if (!r.coreSha256.empty() && !provisionHex(r.coreSha256, 64)) error = "核心校验信息无效";
    else if (r.coreBytes < 0 || r.coreBytes > 8LL * 1024 * 1024 * 1024) error = "核心大小无效";
    else if (r.javaMajor != 0 && (r.javaMajor < 8 || r.javaMajor > 30)) error = "Java 版本无效";
    else if (r.artifactKind != "runtime-jar" && r.artifactKind != "installer"
             && r.artifactKind != "generated-launcher" && r.artifactKind != "preinstalled")
        error = "核心重建方式无效";
    else if ((!r.sourceArtifactFileName.empty() && !provisionBaseName(r.sourceArtifactFileName))
             || (!r.sourceArtifactSha256.empty() && !provisionHex(r.sourceArtifactSha256, 64))
             || r.sourceArtifactBytes < 0 || r.sourceArtifactBytes > 8LL * 1024 * 1024 * 1024)
        error = "核心来源校验信息无效";
    else if (r.sourceArtifactFileName.empty() && (!r.sourceArtifactSha256.empty() || r.sourceArtifactBytes != 0))
        error = "核心来源文件名缺失";
    else if (provisionType(r.serverType) != "forge" && provisionType(r.serverType) != "neoforge"
             && provisionType(r.serverType) != "fabric" && provisionType(r.serverType) != "quilt"
             && r.artifactKind != "runtime-jar")
        error = "该核心不支持此重建方式";
    else if (provisionExactRuntimeFamily(r.serverType)
             && (r.coreFileName.empty() || !provisionHex(r.coreSha256, 64) || r.coreBytes <= 0))
        error = "该核心缺少原文件校验信息，无法确认同一版本";
    else if ((provisionType(r.serverType) == "forge" || provisionType(r.serverType) == "neoforge"
              || provisionType(r.serverType) == "fabric" || provisionType(r.serverType) == "quilt")
             && r.coreVersion.empty() && !provisionVersionToken(r.coreBuild))
        error = "未识别到加载器版本，请检查核心版本信息";
    else if (provisionType(r.serverType) != "vanilla" && r.coreBuild.empty()
             && r.coreVersion.empty() && (r.coreFileName.empty() || r.coreSha256.empty()))
        error = "请先选择核心构建版本";
    return error.empty();
}

inline bool chooseProvisionArtifact(const nlohmann::json& catalog,
                                    const CloudProvisionRequest& r,
                                    CloudProvisionArtifact& out, std::string& error)
{
    out = {};
    if (!validateProvisionRequest(r, error)) return false;
    if (!catalog.is_object() || !catalog.contains("builds") || !catalog["builds"].is_array()) {
        error = "暂时无法读取镜像版本列表";
        return false;
    }
    const std::string wanted = r.coreBuild.empty() ? r.coreVersion : r.coreBuild;
    const std::string preferredFile = r.sourceArtifactFileName.empty() ? r.coreFileName : r.sourceArtifactFileName;
    std::vector<CloudProvisionArtifact> choices;
    size_t matchingBuilds = 0;
    for (const auto& build : catalog["builds"]) {
        if (!build.is_object()) continue;
        const auto b = build.value("build", nlohmann::json());
        const std::string token = b.is_string() ? b.get<std::string>()
            : b.is_number_integer() ? std::to_string(b.get<long long>()) : std::string();
        if (!wanted.empty() && token != wanted) continue;
        // Vanilla is pinned by its exact MC directory, but still refuse an
        // ambiguous catalog rather than selecting its first/latest build.
        if (wanted.empty() && provisionType(r.serverType) == "vanilla"
            && catalog["builds"].size() != 1) continue;
        if (!build.contains("files") || !build["files"].is_array()) continue;
        const auto before = choices.size();
        for (const auto& f : build["files"]) {
            if (!f.is_object()) continue;
            const auto str = [&](const char* k) {
                return f.contains(k) && f[k].is_string() ? f[k].get<std::string>() : std::string();
            };
            CloudProvisionArtifact a;
            a.fileName = str("file"); a.url = str("url");
            if (wanted.empty() && provisionType(r.serverType) != "vanilla"
                && provisionLower(a.fileName) != provisionLower(preferredFile)) continue;
            if (!provisionBaseName(a.fileName) || !trustedProvisionUrl(a.url)) continue;
            const auto low = provisionLower(a.fileName);
            const bool jar = low.size() >= 4 && low.substr(low.size() - 4) == ".jar";
            const bool zip = low.size() >= 4 && low.substr(low.size() - 4) == ".zip";
            if (!jar && !zip) continue;
            if (zip && provisionType(r.serverType) != "forge" && provisionType(r.serverType) != "neoforge"
                && provisionType(r.serverType) != "quilt")
                continue;
            if (f.contains("size") && f["size"].is_number_integer()) a.bytes = f["size"].get<long long>();
            if (a.bytes <= 0 || a.bytes > 8LL * 1024 * 1024 * 1024) continue;
            a.sha1 = provisionLower(str("sha1"));
            a.sha256 = provisionLower(str("sha256"));
            if ((!a.sha1.empty() && !provisionHex(a.sha1, 40))
                || (!a.sha256.empty() && !provisionHex(a.sha256, 64))) continue;
            // These hybrid/Paper derivatives are copied runtime jars, not
            // loader installers. Catalog identity must agree with the actual
            // source bytes before a download is even considered.
            if (provisionExactRuntimeFamily(r.serverType)
                && (a.sha256.empty() || a.sha256 != provisionLower(r.coreSha256)
                    || a.bytes != r.coreBytes)) continue;
            a.sameOriginalFile = provisionLower(a.fileName) == provisionLower(r.coreFileName);
            a.sameSourceArtifact = !r.sourceArtifactFileName.empty()
                && provisionLower(a.fileName) == provisionLower(r.sourceArtifactFileName);
            choices.push_back(a);
        }
        if (choices.size() > before) ++matchingBuilds;
    }
    if (matchingBuilds != 1 || choices.empty()) {
        error = "镜像中未找到原核心版本，请手动选择";
        return false;
    }
    const auto exact = std::find_if(choices.begin(), choices.end(), [](const auto& a) {
        return a.sameOriginalFile || a.sameSourceArtifact;
    });
    if (std::count_if(choices.begin(), choices.end(), [](const auto& a) { return a.sameOriginalFile || a.sameSourceArtifact; }) > 1) {
        error = "原核心文件存在多个下载项，请手动选择";
        return false;
    }
    if (exact != choices.end()) out = *exact;
    else if (choices.size() == 1) out = choices.front();
    else {
        error = "原核心版本有多个文件，请手动选择";
        return false;
    }
    if (!r.sourceArtifactFileName.empty() && !out.sameSourceArtifact) {
        error = "镜像中未找到原安装文件，请手动选择";
        return false;
    }
    if (out.sameSourceArtifact && r.sourceArtifactBytes > 0 && out.bytes != r.sourceArtifactBytes) {
        error = "原安装文件大小不一致";
        return false;
    }
    if (r.artifactKind == "runtime-jar" && out.sameOriginalFile && r.coreBytes > 0 && out.bytes != r.coreBytes) {
        error = "镜像核心与备份记录大小不一致";
        return false;
    }
    return true;
}

inline std::string cloudJavaRuntimeLeaf(int major, const std::string& nonce)
{
    if (major < 8 || major > 30 || !provisionVersionToken(nonce)) return {};
    return "cloud-jdk-" + std::to_string(major) + "-" + nonce;
}

inline bool provisionJavaMajorMatches(int wanted, int actual)
{
    return wanted >= 8 && wanted <= 30 && actual == wanted;
}

struct CloudJavaRootCandidate {
    std::string relativeRoot; // Empty = extraction root, otherwise one child.
    bool hasCompiler = false;
};

inline bool chooseCloudJavaRoot(const std::vector<CloudJavaRootCandidate>& roots,
                                std::string& selected)
{
    selected.clear();
    if (roots.empty()) return false;
    std::vector<std::string> seen;
    for (const auto& root : roots) {
        if ((!root.relativeRoot.empty() && !provisionBaseName(root.relativeRoot))
            || std::find(seen.begin(), seen.end(), provisionLower(root.relativeRoot)) != seen.end())
            return false;
        seen.push_back(provisionLower(root.relativeRoot));
    }
    if (roots.size() == 1) { selected = roots.front().relativeRoot; return true; }
    const auto outer = std::find_if(roots.begin(), roots.end(), [](const auto& root) {
        return root.relativeRoot.empty() && root.hasCompiler;
    });
    if (outer == roots.end()) return false;
    // A full JDK8 includes its own JRE. This precise parent/child layout is
    // one installation, unlike two independent JDKs or an unrelated runtime.
    for (const auto& root : roots) {
        if (&root == &*outer) continue;
        if (provisionLower(root.relativeRoot) != "jre" || root.hasCompiler) return false;
    }
    return true;
}

inline bool cloudMayReuseRuntime(const std::string& type, bool coreVerified,
                                 bool dependencyInventoryVerified)
{
    if (!coreVerified) return false;
    const auto normalized = provisionType(type);
    if (normalized == "forge" || normalized == "neoforge" || normalized == "fabric" || normalized == "quilt")
        return dependencyInventoryVerified;
    return true;
}

inline std::string provisionLoaderVersion(const CloudProvisionRequest& request)
{
    auto version = request.coreVersion.empty() ? request.coreBuild : request.coreVersion;
    const auto type = provisionType(request.serverType);
    if (type == "forge" || type == "neoforge")
        return normalizeForgeLoaderVersion(version, request.minecraftVersion, type == "neoforge");
    const auto prefix = request.minecraftVersion + "-";
    if (version.rfind(prefix, 0) == 0) version.erase(0, prefix.size());
    return version;
}

inline std::string provisionLaunchOption(const std::string& text, const char* option)
{
    std::smatch match;
    const std::regex pattern(std::string(R"((?:^|\s))") + option + R"((?:\s+|=)["']?([A-Za-z0-9._+\-]+))");
    return std::regex_search(text, match, pattern) ? match[1].str() : std::string();
}

// Identity options are scalar declarations. Preserve the legacy missing-option
// fallback, but never silently choose the first duplicate or a partial token.
inline bool provisionUniqueLaunchOption(const std::string& text, const char* option,
                                        std::string& value)
{
    value.clear();
    const std::regex marker(std::string(R"((?:^|\s))") + option + R"((?=\s|=|$))");
    const auto begin = std::sregex_iterator(text.begin(), text.end(), marker);
    if (begin == std::sregex_iterator()) return true;
    if (std::distance(begin, std::sregex_iterator()) != 1) return false;
    const std::regex scalar(std::string(R"((?:^|\s))") + option
        + R"((?:\s+|=)(?:"[A-Za-z0-9._+\-]+"|'[A-Za-z0-9._+\-]+'|[A-Za-z0-9._+\-]+)(?=\s|$))");
    if (!std::regex_search(text, scalar)) return false;
    value = provisionLaunchOption(text, option);
    return !value.empty();
}

inline bool validateForgeEnvironmentIdentity(const CloudProvisionRequest& request,
                                             std::string argsPath, const std::string& argsText,
                                             std::string& error)
{
    const auto type = provisionType(request.serverType);
    const auto loader = provisionLoaderVersion(request);
    if (!provisionVersionToken(request.minecraftVersion) || !provisionVersionToken(loader)
        || argsText.empty() || argsText.size() > 128 * 1024
        || argsText.find('\0') != std::string::npos) {
        error = "核心版本信息不完整"; return false;
    }
    std::replace(argsPath.begin(), argsPath.end(), '\\', '/');
    const auto classic = "libraries/net/minecraftforge/forge/" + request.minecraftVersion + "-" + loader + "/win_args.txt";
    const auto neo = "libraries/net/neoforged/neoforge/" + loader + "/win_args.txt";
    const auto earlyNeo = "libraries/net/neoforged/forge/" + request.minecraftVersion + "-" + loader + "/win_args.txt";
    if ((type == "forge" && argsPath != classic)
        || (type == "neoforge" && argsPath != neo && argsPath != earlyNeo)
        || (type != "forge" && type != "neoforge")) {
        error = "镜像核心版本与备份记录不一致"; return false;
    }
    std::string declaredMc, declaredLoader;
    if (!provisionUniqueLaunchOption(argsText, R"(--fml\.mcVersion)", declaredMc)
        || !provisionUniqueLaunchOption(argsText, type == "neoforge"
            ? R"(--fml\.neoForgeVersion)" : R"(--fml\.forgeVersion)", declaredLoader)) {
        error = "核心启动参数中的版本声明无效"; return false;
    }
    if (type == "neoforge") {
        std::string legacyLoader;
        if (!provisionUniqueLaunchOption(argsText, R"(--fml\.forgeVersion)", legacyLoader)
            || (!declaredLoader.empty() && !legacyLoader.empty() && declaredLoader != legacyLoader)) {
            error = "核心启动参数中的版本声明无效"; return false;
        }
        if (declaredLoader.empty()) declaredLoader = legacyLoader;
    }
    if ((!declaredMc.empty() && declaredMc != request.minecraftVersion)
        || (!declaredLoader.empty() && declaredLoader != loader)) {
        error = "核心启动参数中的版本不一致"; return false;
    }
    // The modern NeoForge directory only carries its loader version. Require
    // an explicit MC identity there; a family name alone is not proof.
    if (type == "neoforge" && argsPath == neo && declaredMc != request.minecraftVersion) {
        error = "无法核对 NeoForge 的 Minecraft 版本"; return false;
    }
    return true;
}

inline std::vector<std::string> cloudRuntimeJarReferences(std::string text)
{
    for (const auto* fold : {"\r\n ", "\n "}) {
        size_t pos = 0;
        while ((pos = text.find(fold, pos)) != std::string::npos) text.erase(pos, std::string(fold).size());
    }
    const std::regex path(R"((?:libraries|versions|\.fabric)[/\\][^\s;,"']+\.jar)");
    std::vector<std::string> paths;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), path); it != std::sregex_iterator(); ++it) {
        auto name = it->str(); std::replace(name.begin(), name.end(), '\\', '/');
        if (std::find(paths.begin(), paths.end(), name) == paths.end()) paths.push_back(name);
    }
    return paths;
}

inline bool cloudEnvironmentEntry(const std::string& relative);

inline bool validateRuntimeJarReferences(const std::string& launchText,
                                         const std::function<long long(const std::string&)>& sizeOf,
                                         std::string& error)
{
    const auto paths = cloudRuntimeJarReferences(launchText);
    if (paths.empty()) { error = "核心依赖清单不完整"; return false; }
    for (const auto& path : paths) {
        if (!cloudEnvironmentEntry(path) || !sizeOf || sizeOf(path) <= 0) {
            error = "核心依赖未下载完整"; return false;
        }
    }
    return true;
}

inline bool chooseForgeArgsRuntimeAnchor(const CloudProvisionRequest& request,
                                          const std::string& argsPath,
                                          const std::string& argsText,
                                          const std::function<long long(const std::string&)>& sizeOf,
                                          std::string& relativeJar, std::string& coreFile,
                                          std::string& error)
{
    relativeJar.clear(); coreFile.clear();
    if (!validateForgeEnvironmentIdentity(request, argsPath, argsText, error)
        || !validateRuntimeJarReferences(argsText, sizeOf, error)) return false;
    const auto loader = provisionLoaderVersion(request);
    const auto version = request.minecraftVersion + "-" + loader;
    std::vector<std::string> allowed;
    if (provisionType(request.serverType) == "forge") {
        allowed = {
            "libraries/net/minecraftforge/forge/" + version + "/forge-" + version + "-universal.jar",
            "libraries/net/minecraftforge/fmlloader/" + version + "/fmlloader-" + version + ".jar"
        };
    } else {
        allowed = {
            "libraries/net/neoforged/neoforge/" + loader + "/neoforge-" + loader + "-universal.jar",
            "libraries/net/neoforged/forge/" + version + "/forge-" + version + "-universal.jar"
        };
    }
    const auto references = cloudRuntimeJarReferences(argsText);
    std::vector<std::string> matches;
    for (const auto& path : allowed) {
        if (std::find(references.begin(), references.end(), path) != references.end()) matches.push_back(path);
    }
    if (matches.size() != 1) { error = "核心安装结果不明确"; return false; }
    relativeJar = matches.front();
    coreFile = relativeJar.substr(relativeJar.find_last_of('/') + 1);
    if (!provisionBaseName(coreFile)) { error = "核心文件名无效"; return false; }
    return true;
}

inline std::vector<std::string> cloudFabricLaunchArguments(const std::string& coreName,
                                                          bool legacyBootstrap)
{
    if (!provisionBaseName(coreName)) return {};
    std::vector<std::string> args{"-jar", coreName};
    if (legacyBootstrap) args.push_back("server");
    args.push_back("nogui");
    return args;
}

// Merge generated runtime files only, never worlds, mods, user configuration,
// EULA or launch scripts produced by an installer.
inline bool cloudEnvironmentEntry(const std::string& relative)
{
    if (relative.empty() || relative.front() == '/' || relative.find('\\') != std::string::npos
        || relative.find(':') != std::string::npos) return false;
    size_t start = 0;
    while (start < relative.size()) {
        const auto end = relative.find('/', start);
        const auto part = relative.substr(start, end == std::string::npos ? end : end - start);
        if (part.empty() || part == "." || part == "..") return false;
        start = end == std::string::npos ? relative.size() : end + 1;
    }
    const auto low = provisionLower(relative);
    if (relative == "quilt-server-launcher.properties") return true;
    if (low.rfind("libraries/", 0) == 0 || low.rfind("versions/", 0) == 0
        || low.rfind(".fabric/", 0) == 0) return true;
    return low.find('/') == std::string::npos && low.size() > 4
        && low.substr(low.size() - 4) == ".jar" && provisionBaseName(relative);
}

inline std::vector<std::string> fabricProvisionArguments(const std::string& java,
                                                        const std::string& installer,
                                                        const std::string& target,
                                                        const std::string& mc,
                                                        const std::string& loader)
{
    if (java.empty() || installer.empty() || target.empty() || !provisionVersionToken(mc)
        || !provisionVersionToken(loader)) return {};
    // This is the Fabric *installer*, not the ServerLauncher. It only creates
    // files. The vanilla server.jar is supplied by the CoreYun mirror.
    return {java, "-jar", installer, "server", "-mcversion", mc, "-loader", loader,
            "-dir", target};
}

} // namespace ccgsl::cloud
