#pragma once

#include <string>
#include <vector>

namespace ccgsl {

struct TmodManagedLaunchPlan {
    bool enabled = false;
    std::string relativeProgram;
    std::vector<std::string> arguments;
};

// The stock Windows BAT uses `start`, detaching the server from our console.
// Repair only the known default registration and ordinary bind/world options.
// Custom launch options retain their original path. No shell text,
// user-provided paths, persisted settings or process-wide environment changes.
inline TmodManagedLaunchPlan tmodManagedDefaultLaunch(
    const std::string& appid, const std::string& gameKey,
    const std::string& eggFile, const std::string& relativeProgram,
    bool validArgumentArray, const std::vector<std::string>& configuredArguments = {})
{
    if (appid != "1281930" || gameKey != "egg-tmodloader"
        || eggFile != "egg-tmodloader.json"
        || relativeProgram != "start-tModLoaderServer.bat"
        || !validArgumentArray) {
        return {};
    }

    // Keep standard dedicated-server options intact; do not reinterpret custom
    // Steam/lobby options or arbitrary script-specific switches.
    for (std::size_t i = 0; i < configuredArguments.size(); ++i) {
        const auto& option = configuredArguments[i];
        if (option == "-noupnp") continue;
        if (option != "-ip" && option != "-port" && option != "-world"
            && option != "-autocreate") return {};
        if (++i == configuredArguments.size()) return {};
        const auto& value = configuredArguments[i];
        if (value.empty() || value.size() > 4096 || value.front() == '-') return {};
        for (const unsigned char c : value) if (c < 32 || c == 127) return {};
    }

    // BusyBox's env applet sets these values only for this child. WinUI targets
    // modern Windows; do not let stale WSL/Wine variables select a Linux runtime
    // or the upstream Windows7 machine-wide compatibility script.
    TmodManagedLaunchPlan plan{true, "LaunchUtils/busybox64.exe", {
        "env", "-u", "IS_WSL", "-u", "WSL_DISTRO_NAME", "-u", "WINEHOMEDIR",
        "WINDOWS_MAJOR=10", "WINDOWS_MINOR=0",
        "DOTNET_CLI_HOME=.", "DOTNET_SKIP_FIRST_TIME_EXPERIENCE=1",
        "DOTNET_CLI_TELEMETRY_OPTOUT=1",
        "./LaunchUtils/busybox64.exe", "bash", "./LaunchUtils/ScriptCaller.sh",
        "-server", "-config", "serverconfig.txt", "-tmlsavedirectory", ".",
        "-steamworkshopfolder", "none"
    }};
    plan.arguments.insert(plan.arguments.end(), configuredArguments.begin(), configuredArguments.end());
    return plan;
}

} // namespace ccgsl
