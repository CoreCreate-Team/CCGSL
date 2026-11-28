#pragma once

#include <algorithm>
#include <cctype>
#include <sstream>
#include <string>
#include <vector>

namespace ccgsl {

struct CryofallManagedLaunch {
    bool enabled = false;
    std::string relativeProgram;
    std::string relativeWorkingDirectory;
    std::vector<std::string> arguments;
};

inline CryofallManagedLaunch cryofallManagedDefaultLaunch(
    const std::string& appid, const std::string& key, const std::string& egg,
    const std::string& program, bool argumentsValid,
    const std::vector<std::string>& arguments)
{
    if (appid != "1061710" || key != "egg-cryofall" || egg != "egg-cryofall.json"
        || !argumentsValid || arguments.size() != 2) return {};
    const auto relativeKey = [](std::string value) {
        std::replace(value.begin(), value.end(), '\\', '/');
        if (value.rfind("./", 0) == 0) value.erase(0, 2);
        std::transform(value.begin(), value.end(), value.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return value;
    };
    if (relativeKey(program) != "dotnet.exe"
        || relativeKey(arguments[0]) != "binaries/server/cryofall_server.dll"
        || (arguments[1] != "loadOrNew" && arguments[1] != "load")) return {};
    return {true, ".ccgsl-runtime/dotnet6/dotnet.exe", "Binaries/Server",
            {"CryoFall_Server.dll", arguments[1]}};
}

// The stock egg requests a ten-second shutdown countdown. Its process must
// remain alive after that countdown while the world snapshot is written.
inline int cryofallStopGraceSeconds(const std::string& appid,
                                    const std::vector<std::string>& commands,
                                    int otherwise)
{
    if (appid != "1061710") return otherwise;
    int delay = 0;
    for (const auto& command : commands) {
        std::istringstream input(command);
        std::string verb, value;
        if (!(input >> verb >> value) || verb != "stop" || value.empty()
            || value.size() > 3 || !std::all_of(value.begin(), value.end(),
                [](unsigned char c) { return c >= '0' && c <= '9'; })) continue;
        const int seconds = std::stoi(value);
        if (seconds <= 300) delay = (std::max)(delay, seconds);
    }
    return 60 + delay;
}

} // namespace ccgsl
