#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <vector>
#include "CCGSLCloudInit.h"
#include "CCGSLCloudProvisionPolicy.h"
#include "CCGSLCloudUpload.h"

namespace ccgsl::cloud {

inline CloudProvisionRequest cloudProvisionRequestForPlan(const CloudInitPlan& plan)
{
    CloudProvisionRequest request;
    request.serverType = plan.serverType;
    request.minecraftVersion = plan.minecraftVersion;
    request.coreVersion = plan.coreVersion;
    request.coreBuild = plan.coreBuild;
    request.coreFileName = plan.coreFileName;
    request.coreSha256 = plan.coreSha256;
    request.coreBytes = plan.coreBytes;
    request.javaMajor = plan.javaMajor;
    request.artifactKind = plan.coreArtifactKind;
    request.sourceArtifactFileName = plan.sourceArtifactFileName;
    request.sourceArtifactSha256 = plan.sourceArtifactSha256;
    request.sourceArtifactBytes = plan.sourceArtifactBytes;
    return request;
}

inline bool canProvisionCloudRestore(const CloudInitPlan& plan, std::string& error)
{
    if (!plan.present) { error = "旧备份未记录环境，请手动选择核心"; return false; }
    if (!plan.captureComplete) { error = "备份未完整记录启动设置，请使用手动恢复"; return false; }
    return validateCloudInitPlan(plan, error)
        && validateProvisionRequest(cloudProvisionRequestForPlan(plan), error);
}


// Upload gate, after one real local capture. No inferred minimum Java and no
// dropped custom command option may masquerade as a reproducible Smart backup.
inline bool validateSmartCloudInitCapture(const CloudInitPlan& plan, std::string& error)
{
    if (!plan.captureComplete || plan.coreSha256.size() != 64 || plan.coreBytes <= 0
        || !provisionBaseName(plan.coreFileName)
        || plan.launch.kind != cloudInitLaunchKind(plan.serverType)) {
        error = "智能备份无法安全记录当前核心或启动参数，请补全配置或选择全量/自定义";
        return false;
    }
    if (plan.javaMajor == 0 || plan.javaMajor < cloudInitJavaMajorForMinecraft(plan.minecraftVersion)
        || plan.javaVersion.empty()
        || cloudInitJavaMajorOfVersion(plan.javaVersion) != plan.javaMajor) {
        error = "智能备份未能识别当前 Java，请设置可用 Java 后重试，或选择全量/自定义";
        return false;
    }
    std::string reason;
    if (!canProvisionCloudRestore(plan, reason)) {
        // The validator returns static categories only. Preserve the actual
        // cause (type, MC version, invalid metadata, etc.) without adding any
        // captured command, filename, path, or arbitrary configuration value.
        error = "智能备份暂不可用：" + reason;
        return false;
    }
    return true;
}

// Apply only the five portable runtime preferences, atomically. Smart restore
// uses overwrite=true before the checklist; the provider uses false after the
// checklist so a user's confirmed choices always win. No commands or paths.
inline bool applyCloudInitRuntimeDefaults(const CloudInitRuntimeSummary& defaults,
                                         nlohmann::json& cfg, bool overwrite,
                                         std::string& error)
{
    error.clear();
    if (!cfg.is_object() || !validateCloudInitRuntimeSummary(defaults, error)) {
        if (error.empty()) error = "运行配置格式无效";
        return false;
    }
    const auto current = deriveCloudInitRuntimeSummary(cfg);
    const auto mib = [](const std::optional<int>& value, const std::string& unit) -> std::optional<int> {
        if (!value || unit.empty()) return {};
        return unit == "G" ? *value * 1024 : *value;
    };
    auto min = mib(current.minMemory, current.memoryUnit);
    auto max = mib(current.maxMemory, current.memoryUnit);
    const auto sourceMin = mib(defaults.minMemory, defaults.memoryUnit);
    const auto sourceMax = mib(defaults.maxMemory, defaults.memoryUnit);
    if (sourceMin && (overwrite || !min)) min = sourceMin;
    if (sourceMax && (overwrite || !max)) max = sourceMax;
    if (min && max && *min > *max) {
        if (overwrite) { error = "运行配置内存范围不一致"; return false; }
        // Filling a gap must not invalidate a confirmed target preference.
        if (!current.minMemory) min.reset();
        if (!current.maxMemory) max.reset();
    }
    auto unit = overwrite && !defaults.memoryUnit.empty() ? defaults.memoryUnit : current.memoryUnit;
    if (unit.empty()) unit = defaults.memoryUnit;
    // Integer config values must remain exact when the source and target units
    // differ. M preserves sub-GiB values without rounding or narrowing.
    if (unit == "G" && ((min && *min % 1024 != 0) || (max && *max % 1024 != 0))) unit = "M";
    nlohmann::json projected = cfg;
    if (min) projected["min_memory"] = unit == "G" ? *min / 1024 : *min;
    if (max) projected["max_memory"] = unit == "G" ? *max / 1024 : *max;
    if (!unit.empty()) projected["memory_unit"] = unit;
    const auto input = overwrite && !defaults.inputEncoding.empty() ? defaults.inputEncoding
        : !current.inputEncoding.empty() ? current.inputEncoding : defaults.inputEncoding;
    const auto output = overwrite && !defaults.outputEncoding.empty() ? defaults.outputEncoding
        : !current.outputEncoding.empty() ? current.outputEncoding : defaults.outputEncoding;
    if (!input.empty()) projected["input_encoding"] = input;
    if (!output.empty()) projected["output_decoding"] = output;
    cfg = std::move(projected);
    return true;
}

// Pure configuration projection shared by real provisioning and native tests.
// trustedLaunchArgs must originate from the fixed/pinned installer, never JSON.
// For ordinary jars ServerProcessStart appends -jar itself: keep it out of JVM
// options. Existing confirmed, valid runtime choices win over recipe defaults.
inline bool applyCloudInitLaunchConfig(const CloudInitPlan& plan,
                                      const std::string& resolvedCore,
                                      const nlohmann::json& trustedLaunchArgs,
                                      nlohmann::json& cfg, std::string& error)
{
    error.clear();
    if (!validateCloudInitPlan(plan, error) || !cfg.is_object()
        || !provisionBaseName(resolvedCore) || !trustedLaunchArgs.is_array()) {
        if (error.empty()) error = "无法安全生成启动配置";
        return false;
    }
    nlohmann::json args = nlohmann::json::array();
    const auto type = provisionType(plan.serverType);
    const auto matchesLoader = [&](const nlohmann::json& launcher) {
        const auto identity = cloudInitMavenIdentity(launcher);
        auto version = plan.coreVersion.empty() ? plan.coreBuild : plan.coreVersion;
        const auto prefix = plan.minecraftVersion + "-";
        if (version.rfind(prefix, 0) == 0) version.erase(0, prefix.size());
        return launcher.size() == 1 && identity.present && !identity.rejected
            && identity.serverType == type && identity.coreVersion == version
            && (identity.minecraftVersion.empty() || identity.minecraftVersion == plan.minecraftVersion);
    };
    if (plan.version >= 3) {
        for (const auto& option : plan.launch.jvmOptions) args.push_back(option);
    } else if (cfg.contains("jvm_arg")) {
        const auto unsupported = [&]() {
            error = "旧备份含不支持的启动参数，请手动恢复并检查启动设置";
            return false;
        };
        if (!cfg["jvm_arg"].is_array()) return unsupported();
        const auto& oldArgs = cfg["jvm_arg"];
        for (std::size_t index = 0; index < oldArgs.size(); ++index) {
            if (!oldArgs[index].is_string()) return unsupported();
            const auto option = oldArgs[index].get<std::string>();
            if (cloudInitSafeJvmOption(option)) args.push_back(option);
            else if (type == "forge" || type == "neoforge") {
                // Recognize the old exact launcher form but replace it with
                // newly verified installer arguments, never execute package args.
                const auto oldCore = ccgsl::jget(cfg, "core_file_name", std::string());
                if (option == "-jar" && index + 1 < oldArgs.size() && oldArgs[index + 1].is_string()
                    && provisionBaseName(oldArgs[index + 1].get<std::string>())
                    && (oldArgs[index + 1] == oldCore || oldArgs[index + 1] == plan.coreFileName)) ++index;
                else if (!matchesLoader(nlohmann::json::array({option}))) return unsupported();
            } else return unsupported();
        }
    }
    if (type == "forge" || type == "neoforge") {
        const bool legacyJar = trustedLaunchArgs.size() == 2 && trustedLaunchArgs[0] == "-jar"
            && trustedLaunchArgs[1] == resolvedCore;
        if (!legacyJar) {
            const auto identity = cloudInitMavenIdentity(trustedLaunchArgs);
            auto version = plan.coreVersion.empty() ? plan.coreBuild : plan.coreVersion;
            const auto prefix = plan.minecraftVersion + "-";
            if (version.rfind(prefix,0) == 0) version.erase(0,prefix.size());
            if (trustedLaunchArgs.size() != 1 || !identity.present || identity.rejected
                || identity.serverType != type || identity.coreVersion != version
                || (!identity.minecraftVersion.empty() && identity.minecraftVersion != plan.minecraftVersion)) {
                error = "核心安装未生成正确的启动参数"; return false;
            }
        }
        for (const auto& arg : trustedLaunchArgs) args.push_back(arg);
    } else if (!trustedLaunchArgs.empty()) {
        error = "核心安装生成了不支持的启动参数"; return false;
    }
    nlohmann::json projected = cfg;
    projected["jvm_arg"] = args;
    projected["core_file_name"] = resolvedCore;
    projected["server_type"] = type;
    if (!applyCloudInitRuntimeDefaults(plan.runtime, projected, false, error)) return false;
    cfg = std::move(projected);
    return true;
}

struct CloudProvisionResult {
    bool attempted = false;
    bool ready = false;
    bool canceled = false;
    bool rebuilt = false;
    std::vector<std::string> missing;
    std::vector<std::string> installed;
    std::string summary;
};

std::vector<std::string> cloudProvisionPreview(const CloudInitPlan& plan);
bool cloudProvisionInProgress(const std::string& serverName);
inline constexpr auto kCloudEnvironmentPendingKey = "cloud_environment_pending";
// Read-only retry hint: true only for a recorded pending operation or a
// definitely missing/unusable core, Java, or known @args dependency. False
// includes unknown inventories; it is not a proof that an environment is ready.
// Does not probe Java, download, launch processes or modify configuration.
bool cloudProvisionEnvironmentFilesMissing(const std::string& serverName,
                                           const CloudInitPlan& validatedPlan);

// Called only after registration, payload restore and config merge. Creates
// environment files, never starts a server, accepts EULA or removes world data.
// Worker-thread entry: owns a balanced MTA reference for WinRT HTTP. Never call
// from the UI/STA thread. The scoped C++ test provider runs before COM setup.
bool provisionCloudRestore(const std::string& serverName, const CloudInitPlan& plan,
                           const CloudProgress& progress, const std::atomic<bool>* cancel,
                           CloudProvisionResult& result, std::string& error,
                           const std::string& expectedDirectory = {});

using CloudProvisionTestProvider = std::function<bool(
    const std::string&, const CloudInitPlan&, const CloudProgress&, const std::atomic<bool>*,
    CloudProvisionResult&, std::string&)>;

// C++ selftests only: thread-local, lexically scoped provider injection. No
// configuration/environment/MCP route can install it, and it never changes TLS.
class ScopedCloudProvisionTestProvider {
public:
    explicit ScopedCloudProvisionTestProvider(CloudProvisionTestProvider provider);
    ~ScopedCloudProvisionTestProvider();
    ScopedCloudProvisionTestProvider(const ScopedCloudProvisionTestProvider&) = delete;
    ScopedCloudProvisionTestProvider& operator=(const ScopedCloudProvisionTestProvider&) = delete;
private:
    CloudProvisionTestProvider m_previous;
};

} // namespace ccgsl::cloud
