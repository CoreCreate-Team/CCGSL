#pragma once

// Read a small, known Java launch-script grammar as data. Never invoke cmd,
// expand variables or carry the script/Java path into the cloud recipe.
#include "CCGSLCloudInit.h"

namespace ccgsl::cloud {

struct CloudScriptCapture {
    bool ok = false;
    bool usesPathJava = false;
    bool usesUserJvmArgs = false;
    bool usesFabricServerSubcommand = false;
    std::string javaExecutable; // local capture only, never serialized
    std::string coreFileName;
    nlohmann::json jvmArgs = nlohmann::json::array();
    CloudInitMavenIdentity loader;
};

inline std::string cloudScriptTrim(std::string value)
{
    const auto first = value.find_first_not_of(" \t\r");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r");
    return value.substr(first, last - first + 1);
}

inline bool cloudScriptTokens(const std::string& line, std::vector<std::string>& out)
{
    out.clear();
    bool quote = false;
    std::string token;
    for (unsigned char ch : line) {
        if (ch < 32 && ch != '\t') return false;
        if (ch == '"') {
            if (quote && token.empty()) return false;
            quote = !quote;
            continue;
        }
        if (ch == '%' && quote) return false; // quoted %* is not argument forwarding
        if ((ch == ' ' || ch == '\t') && !quote) {
            if (!token.empty()) { out.push_back(token); token.clear(); }
        } else token.push_back(static_cast<char>(ch));
    }
    if (quote) return false;
    if (!token.empty()) out.push_back(token);
    return out.size() <= 80;
}

inline CloudScriptCapture captureCloudScript(const std::string& script,
                                             const std::string& userJvmArgs)
{
    CloudScriptCapture result;
    if (script.empty() || script.size() > 64 * 1024 || userJvmArgs.size() > 64 * 1024) return result;
    std::vector<std::string> invocation;
    for (std::size_t start = 0; start < script.size();) {
        const auto end = script.find('\n', start);
        auto line = cloudScriptTrim(script.substr(start, end == std::string::npos ? end : end - start));
        start = end == std::string::npos ? script.size() : end + 1;
        if (line.rfind("\xef\xbb\xbf", 0) == 0) line.erase(0, 3);
        const auto low = cloudInitFoldAscii(line);
        if ((low.rfind("rem ", 0) == 0 || low == "rem" || low.rfind("::", 0) == 0)
            && line.find_first_of("%!?&|<>^") != std::string::npos) return {};
        if (line.empty() || low == "@echo off" || low == "echo off" || low == "pause"
            || low.rfind("rem ", 0) == 0 || low == "rem" || low.rfind("::", 0) == 0) continue;
        if (!invocation.empty() || !cloudScriptTokens(line, invocation) || invocation.empty()) return result;
    }
    if (invocation.size() < 2) return result;
    auto executable = invocation.front();
    if (!executable.empty() && executable.front() == '@') executable.erase(0, 1);
    auto normalized = cloudInitFoldAscii(executable);
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    result.usesPathJava = normalized == "java" || normalized == "java.exe";
    if (!result.usesPathJava) {
        // Only a literal absolute Java executable; no environment expansion.
        if (normalized.size() < 14 || normalized[1] != ':' || normalized[2] != '/'
            || normalized.substr(normalized.size() - 13) != "/bin/java.exe"
            || executable.find_first_of("%!&|<>^\r\n") != std::string::npos) return {};
        result.javaExecutable = executable;
    }
    std::vector<std::string> args;
    bool launchTargetSeen = false;
    const auto safeOption = [](const std::string& option) {
        if (cloudInitSafeJvmOption(option)) return true;
        static const std::regex memory(R"(^-Xm[sx]([0-9]{1,7})([mMgG])$)");
        std::smatch match;
        if (!std::regex_match(option, match, memory)) return false;
        const auto amount = std::stoll(match[1].str());
        const auto mib = cloudInitFoldAscii(match[2].str()) == "g" ? amount * 1024 : amount;
        return mib > 0 && mib <= kCloudInitMaxMemoryMiB;
    };
    for (std::size_t index = 1; index < invocation.size(); ++index) {
        const auto& token = invocation[index];
        if (token == "%*" && index + 1 == invocation.size()) continue;
        if (token == "nogui" && (index + 1 == invocation.size()
            || (index + 2 == invocation.size() && invocation.back() == "%*"))) continue;
        if (token.find_first_of("%!&|<>^\r\n") != std::string::npos) return {};
        if (cloudInitFoldAscii(token) == "@user_jvm_args.txt") {
            if (result.usesUserJvmArgs || launchTargetSeen) return {};
            result.usesUserJvmArgs = true;
            for (std::size_t pos = 0; pos < userJvmArgs.size();) {
                const auto end = userJvmArgs.find('\n', pos);
                auto line = cloudScriptTrim(userJvmArgs.substr(pos, end == std::string::npos ? end : end - pos));
                pos = end == std::string::npos ? userJvmArgs.size() : end + 1;
                if (line.rfind("\xef\xbb\xbf", 0) == 0) line.erase(0, 3);
                if (line.empty() || line.front() == '#') continue;
                std::vector<std::string> options;
                if (!cloudScriptTokens(line, options)) return {};
                for (const auto& option : options) {
                    if (!safeOption(option)) return {};
                    args.push_back(option);
                }
            }
        } else {
            if (token == "-jar" || (!token.empty() && token.front() == '@')) launchTargetSeen = true;
            args.push_back(token);
        }
    }
    nlohmann::json portableArgs = nlohmann::json::array();
    bool jar = false;
    for (std::size_t index = 0; index < args.size(); ++index) {
        if (jar || result.loader.present) return {}; // application args are not JVM options
        auto token = args[index];
        if (token == "-jar") {
            if (jar || index + 1 >= args.size()) return {};
            const auto name = args[++index];
            const auto low = cloudInitFoldAscii(name);
            if (!cloudInitSafeFileName(name) || name.empty() || low.size() < 5
                || low.substr(low.size() - 4) != ".jar") return {};
            result.coreFileName = name; jar = true;
            // Fabric bootstrap installer accepts exactly the fixed 'server'
            // subcommand, which is regenerated by the normal launcher.
            if (index + 1 < args.size() && args[index + 1] == "server") {
                result.usesFabricServerSubcommand = true;
                ++index;
            }
            continue;
        }
        if (!token.empty() && token.front() == '@') {
            std::replace(token.begin(), token.end(), '\\', '/');
            const auto identity = cloudInitMavenIdentity(nlohmann::json::array({token}));
            if (!identity.present || identity.rejected || result.loader.present || jar) return {};
            result.loader = identity;
        } else if (!safeOption(token)) return {};
        portableArgs.push_back(token);
    }
    if (jar == result.loader.present) return {}; // exactly one launch target
    result.jvmArgs = std::move(portableArgs);
    result.ok = true;
    return result;
}

} // namespace ccgsl::cloud
