/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档:多分卷(拆包)与磁盘守卫的实现。设计与边界见 CCGSLCloudParts.h 头部。
 */
#include "pch.h"
#include "CCGSLCloudParts.h"

#include "CCGSLCloudProvision.h"
#include "CCGSLCloudScriptCapture.h"
#include "CCGSLCloudBackup.h" // cloudBackupTempDir()
#include "CCGSLBackupManifest.h" // P3 包内清单(buildBackupManifestJson / 凭据审计)
#include "CCGSLCloudBackupStore.h"
#include "CCGSLCoreCatalog.h"
#include "CCGSLCommon.h"
#include "CCGSLDownloadEntries.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLConfigWhitelist.h" // P6:每服务器配置按白名单投影后再进包
#include "CCGSLCloudUploadDetail.h" // cloudUploadMetaPath / sha256HexOfBytes
#include "CCGSLEncoding.h"
#include "CCGSLFileUtils.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerManagerUtils.h"
#include "CCGSLSystemInfo.h"
#include "CCGSLZipUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <thread>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace ccgsl {
namespace cloud {

namespace {

long long nowMsReal()
{
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count());
}

std::string isoFromMs(long long ms)
{
    const std::time_t t = static_cast<std::time_t>(ms / 1000);
    std::tm tm{};
    gmtime_s(&tm, &t);
    char buf[32] = { 0 };
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return std::string(buf);
}

std::string normalizePathForCompare(const std::string& p)
{
    std::string s = p;
    std::replace(s.begin(), s.end(), '\\', '/');
    while (!s.empty() && (s.back() == '/')) {
        s.pop_back();
    }
    return s;
}

bool startsWith(const std::string& s, const std::string& prefix)
{
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool endsWith(const std::string& s, const std::string& suffix)
{
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// 临时件名(卷 zip)与临时目录名(逐卷 staging / 恢复工作目录)。
bool isPartZipName(const std::string& name)
{
    return startsWith(name, "part_") && endsWith(name, ".zip");
}

} // namespace

// ---------------------------------------------------------------- owner 标记

bool cloudWriteOwnerMarker(const std::string& dir)
{
    if (dir.empty()) {
        return false;
    }
    json j;
    j["pid"] = static_cast<unsigned long>(GetCurrentProcessId());
    j["processStartTimeMs"] = 0; // 尽力而为:下面尝试填真实值
    {
        // 取本进程启动时刻(用于 PID 复用判定)。
        const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                     GetCurrentProcessId());
        if (h != nullptr) {
            FILETIME create{}, exit{}, kernel{}, user{};
            if (GetProcessTimes(h, &create, &exit, &kernel, &user)) {
                ULARGE_INTEGER u;
                u.LowPart = create.dwLowDateTime;
                u.HighPart = create.dwHighDateTime;
                // FILETIME 是 1601-01-01 起的 100ns ⇒ 转成 Unix ms
                j["processStartTimeMs"] = static_cast<long long>(u.QuadPart / 10000ULL)
                    - 11644473600000LL;
            }
            CloseHandle(h);
        }
    }
    j["createdAtMs"] = nowMsReal();
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(utf8ToWide(dir)), ec);
    return writeFile(dir + "/" + kOwnerMarkerName, j.dump(2));
}

bool cloudReadOwnerMarker(const std::string& dir, unsigned long& pid, long long& processStartMs,
                          long long& createdAtMs)
{
    pid = 0;
    processStartMs = 0;
    createdAtMs = 0;
    const std::string content = readFile(dir + "/" + kOwnerMarkerName);
    if (content.empty()) {
        return false;
    }
    try {
        const json j = json::parse(content);
        if (!j.is_object()) {
            return false;
        }
        pid = static_cast<unsigned long>(jget(j, "pid", 0LL));
        processStartMs = jget(j, "processStartTimeMs", 0LL);
        createdAtMs = jget(j, "createdAtMs", 0LL);
        return pid != 0;
    } catch (...) {
        return false;
    }
}

bool cloudProcessAliveAt(unsigned long pid, long long processStartMs, std::string& reason)
{
    reason.clear();
    if (pid == 0) {
        reason = "marker has no pid";
        return false;
    }
    const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == nullptr) {
        reason = "process not found";
        return false;
    }
    bool alive = true;
    if (processStartMs > 0) {
        FILETIME create{}, exit{}, kernel{}, user{};
        if (GetProcessTimes(h, &create, &exit, &kernel, &user)) {
            ULARGE_INTEGER u;
            u.LowPart = create.dwLowDateTime;
            u.HighPart = create.dwHighDateTime;
            const long long startMs =
                static_cast<long long>(u.QuadPart / 10000ULL) - 11644473600000LL;
            // 容差 2s:PID 复用判定
            if (startMs < processStartMs - 2000 || startMs > processStartMs + 2000) {
                alive = false;
                reason = "pid reused (start time differs)";
            }
        }
    }
    CloseHandle(h);
    return alive;
}

// ---------------------------------------------------------------- 崩溃残留回收

bool cloudTempNameWhitelisted(const std::string& name)
{
    // 白名单(CLIENT-PLAN §2.2 ①):逐卷 staging / 卷 zip / 恢复工作目录 / 通用 zip。
    // 不认识的名字**只 WARN 不删** —— 清理器宁可少删,不可误删。
    return startsWith(name, "stage_") || startsWith(name, "restore_") || isPartZipName(name)
        || endsWith(name, ".zip");
}

CloudTempSweepResult sweepCloudBackupTemp(const CloudTempSweepOptions& options)
{
    CloudTempSweepResult result;
    const std::string dir = options.tempDir.empty() ? cloudBackupTempDir() : options.tempDir;
    const long long now = options.nowMs > 0 ? options.nowMs : nowMsReal();
    const unsigned long selfPid =
        options.currentPid != 0 ? options.currentPid : GetCurrentProcessId();

    std::vector<std::string> protect;
    for (const auto& p : options.protectPaths) {
        protect.push_back(normalizePathForCompare(p));
    }

    std::error_code ec;
    const std::filesystem::path root(utf8ToWide(dir));
    if (!std::filesystem::exists(root, ec)) {
        return result;
    }

    std::vector<std::filesystem::directory_entry> entries;
    for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        entries.push_back(*it);
    }

    for (const auto& entry : entries) {
        ++result.scanned;
        const std::string name = wideToUtf8(entry.path().filename().wstring());
        const std::string full = normalizePathForCompare(wideToUtf8(entry.path().wstring()));

        if (name == kOwnerMarkerName) {
            continue; // 根目录的标记不删
        }
        if (!cloudTempNameWhitelisted(name)) {
            ++result.keptUnknownName;
            result.warnings.push_back("unknown temp name kept: " + name);
            continue;
        }
        bool protectedPath = false;
        for (const auto& p : protect) {
            if (full == p) {
                protectedPath = true;
                break;
            }
        }
        if (protectedPath) {
            ++result.keptInUse;
            continue;
        }

        unsigned long pid = 0;
        long long startMs = 0;
        long long createdAt = 0;
        const bool hasMarker = cloudReadOwnerMarker(wideToUtf8(entry.path().wstring()), pid,
                                                    startMs, createdAt);
        if (hasMarker) {
            if (pid == selfPid) {
                ++result.keptInUse; // ① 绝不删当前进程自己的
                continue;
            }
            std::string why;
            if (cloudProcessAliveAt(pid, startMs, why)) {
                ++result.keptInUse; // ② 另一个活进程在用
                continue;
            }
            const long long age = now - (createdAt > 0 ? createdAt : 0);
            if (createdAt <= 0 || age < options.youngKeepMs) {
                ++result.keptYoung; // ③ 有标记但无法判定存活:>6h 才删
                continue;
            }
        } else {
            // ④ 无标记:看 mtime,>24h 才删
            std::error_code mtEc;
            const auto ftime = std::filesystem::last_write_time(entry.path(), mtEc);
            long long ageMs = 0;
            if (!mtEc) {
                const auto nowTp = std::filesystem::file_time_type::clock::now();
                ageMs = static_cast<long long>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(nowTp - ftime).count());
            }
            if (mtEc || ageMs < options.noMarkerKeepMs) {
                ++result.keptYoung;
                continue;
            }
        }

        result.removedNames.push_back(name);
        if (options.dryRun) {
            ++result.removed;
            continue;
        }
        if (removePath(wideToUtf8(entry.path().wstring()))) {
            ++result.removed;
        } else {
            ++result.failed;
            result.warnings.push_back("remove failed: " + name);
        }
    }
    return result;
}

void sweepCloudBackupTempAsync()
{
    std::thread([] {
        try {
            // 延迟:让启动路径先过去(与 cleanupStaging 同一套"延迟 + 重试")
            std::this_thread::sleep_for(std::chrono::seconds(6));
            for (int attempt = 0; attempt < 10; ++attempt) {
                CloudTempSweepOptions opt;
                opt.protectPaths.push_back(cloudBackupTempDir());
                const CloudTempSweepResult r = sweepCloudBackupTemp(opt);
                if (!r.warnings.empty()) {
                    for (const auto& w : r.warnings) {
                        CCGSLLogger::instance().warning("cloud temp sweep: " + w);
                    }
                }
                if (r.removed > 0 || r.failed == 0) {
                    CCGSLLogger::instance().info("cloud temp sweep: scanned="
                                                 + std::to_string(r.scanned) + " removed="
                                                 + std::to_string(r.removed) + " keptInUse="
                                                 + std::to_string(r.keptInUse) + " keptYoung="
                                                 + std::to_string(r.keptYoung));
                    return;
                }
                std::this_thread::sleep_for(std::chrono::seconds(3));
            }
        } catch (...) {
            // 启动清理绝不允许影响进程(异常到此为止)
        }
    }).detach();
}

// ---------------------------------------------------------------- 逐卷路径

std::string cloudPartStageDir(const std::string& serverName, int partIndex)
{
    std::string safe;
    for (const char c : serverName) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
            || c == '_' || c == '-';
        safe.push_back(ok ? c : '_');
        if (safe.size() >= 40) {
            break;
        }
    }
    if (safe.empty()) {
        safe = "srv";
    }
    char buf[16] = { 0 };
    std::snprintf(buf, sizeof(buf), "%03d", partIndex);
    return cloudBackupTempDir() + "/stage_" + safe + "_"
        + std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + "_p" + buf;
}

std::string cloudPartStageServerName(const BackupPartPlan& part)
{
    std::string srvName = part.files.empty() ? std::string("srv") : part.files.front().srcRoot;
    const size_t slash = srvName.find_last_of("/\\");
    if (slash != std::string::npos) {
        srvName = srvName.substr(slash + 1);
    }
    return srvName;
}

std::string cloudPartZipPath(int partIndex, const std::string& stamp)
{
    char buf[16] = { 0 };
    std::snprintf(buf, sizeof(buf), "%03d", partIndex);
    return cloudBackupTempDir() + "/part_" + buf + "_" + stamp + ".zip";
}

// ---------------------------------------------------------------- 续传元数据 v3

std::string cloudPartsMetaPath(const std::string& id)
{
    // 与 v2 同一个文件名(version 字段区分),复用既有的 id 合法化与原子写。
    return cloudUploadMetaPath(id);
}

std::string cloudPlanFingerprint(const std::string& serverName, const BackupPlan& plan)
{
    std::string canon = serverName;
    canon.push_back('\n');
    canon += buildBackupManifestJson(plan.manifest);
    canon += plan.cloudInitJson;
    if (!plan.legacyCloudInitFingerprint) {
        canon += "\ncloud-init-entry-name-v4:";
        canon += plan.cloudInitEntryName;
    }
    canon.push_back('\n');
    for (const auto& part : plan.parts) {
        canon += std::to_string(part.index) + "|";
        for (const auto& f : part.files) {
            canon += f.srcRoot + "/" + f.rel + "|" + std::to_string(f.size) + ";";
        }
        canon.push_back('\n');
    }
    return sha256HexOfBytes(canon.data(), canon.size());
}

// ⚠ **这里是分卷续传元数据的唯一写点**(架构裁决:全局只允许一个写点)。
// 调用方只有 core/CCGSLCloudBackupParts.cpp(drivePartsUpload / runBackupParts /
// resumeBackupUpload);文件名 dataPath("CCGSL/cloud_upload_<id>.meta")。
// 新计划写 v4；旧 v3 续传保留旧名称、原 JSON 字节与旧指纹算法。
// 认领键 = planFingerprint,照 CLIENT-PLAN §1.4。
bool cloudWritePartsMeta(const std::string& id, const nlohmann::json& meta)
{
    return cloudWriteUploadMeta(id, meta);
}

bool cloudReadPartsMeta(const std::string& id, nlohmann::json& meta)
{
    return cloudReadUploadMeta(id, meta);
}

bool cloudRemovePartsMeta(const std::string& id)
{
    return cloudRemoveUploadMeta(id);
}

nlohmann::json cloudPartsMetaFromPlan(const std::string& id, const std::string& serverName,
                                      const std::string& name, const BackupPlan& plan)
{
    nlohmann::json meta;
    if (!cloudInitPlanEntryNameValid(plan)) return nlohmann::json::object();
    meta["version"] = plan.legacyCloudInitFingerprint ? 3 : 4;
    if (!plan.legacyCloudInitFingerprint) meta["cloudInitEntryName"] = plan.cloudInitEntryName;
    meta["id"] = id;
    meta["server"] = serverName;
    meta["name"] = name;
    meta["planFingerprint"] = cloudPlanFingerprint(serverName, plan);
    meta["sizePlanned"] = plan.totalBytes;
    meta["partsPlanned"] = plan.partCount;
    // ★ P3:包内清单的**输入**与"被排除条目数"必须随 meta 落盘。续传路径
    //   (planFromMeta → packBackupPart)凭它逐字节复现同一份清单 —— 缺了它,
    //   重打包得到的卷会比首次声明少一份清单,续传自检直接判 part_declared_size_changed。
    meta["excludedCount"] = plan.excludedCount;
    if (!plan.cloudInitJson.empty()) meta["cloudInitJson"] = plan.cloudInitJson;
    {
        nlohmann::json mf;
        mf["serverName"] = plan.manifest.serverName;
        mf["serverId"] = plan.manifest.serverId;
        mf["source"] = static_cast<int>(plan.manifest.source);
        mf["userIncludes"] = plan.manifest.userIncludes;
        mf["effective"] = backupSelectionToJson(plan.manifest.effective);
        if (plan.manifest.content.present) {
            mf["content"] = backupContentToJson(plan.manifest.content);
        }
        meta["manifest"] = mf;
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& part : plan.parts) {
        nlohmann::json pe;
        pe["index"] = part.index;
        pe["state"] = "pending";
        pe["sizePlanned"] = part.plannedZipBytes;
        pe["sizeBytes"] = 0;
        pe["uploadedBytes"] = 0;
        pe["doneSlices"] = nlohmann::json::array();
        nlohmann::json files = nlohmann::json::array();
        for (const auto& f : part.files) {
            nlohmann::json fe;
            fe["srcRoot"] = f.srcRoot;
            fe["rel"] = f.rel;
            fe["size"] = f.size;
            fe["tree"] = f.tree; // P3:来自哪棵树(包内清单要写;恢复路径按它决定落点)
            files.push_back(fe);
        }
        pe["files"] = files;
        arr.push_back(pe);
    }
    meta["parts"] = arr;
    return meta;
}

std::string cloudFindPartsMetaByFingerprint(const std::string& fingerprint)
{
    if (fingerprint.empty()) {
        return std::string();
    }
    for (const auto& id : cloudListUploadMetaIds()) {
        nlohmann::json meta;
        if (!cloudReadUploadMeta(id, meta)) {
            continue;
        }
        BackupPlan naming;
        std::string namingError;
        if (!restoreCloudInitResumeNaming(meta, naming, namingError)) continue;
        if (jget(meta, "planFingerprint", std::string()) == fingerprint) {
            return id;
        }
    }
    return std::string();
}

// ---------------------------------------------------------------- 规划

ManifestBuildInput cloudManifestInputs(const std::string& serverName, const BackupSelection& sel)
{
    // 只读:readServerConfig / readFileEx / readBackupContent / resolveBackupSelection
    // 都不落盘(needsPersist 在这里**故意忽略** —— 打包路径不许触发迁移回写)。
    ManifestBuildInput mi;
    mi.serverName = serverName;
    const ccgsl::json cfg = CCGSLServerManager::instance().readServerConfig(serverName);
    const ccgsl::json extra =
        (cfg.is_object() && cfg.contains("extra_data") && cfg["extra_data"].is_object())
            ? cfg["extra_data"]
            : ccgsl::json::object();
    mi.serverId = jget(extra, "server_id", std::string());
    std::string contentError; // 形状坏也照样带上原文投影(清单里 selection 才是权威)
    mi.content = readBackupContent(extra, contentError);
    std::string legacyText;
    readFileEx(CloudBackupStore::filePath(), legacyText);
    const MigrationInputs inputs = migrationInputsFromServerConfig(cfg);
    mi.source = resolveBackupSelection(cfg, legacyText, inputs).source;
    // explicit 的判定依据 = **用户自己勾的那些**(backup_content.include)。
    // 没有 backup_content(契约默认 / 旧 auto.sel)时退回调用方给的清单 ——
    // 那一份里含收集阶段补的世界目录名,所以只在"没有更好的依据"时使用。
    if (mi.content.present && mi.content.wellFormed) {
        mi.userIncludes = mi.content.include;
    } else {
        mi.userIncludes = sel.extraIncludes;
    }
    return mi;
}

bool loadCloudInitForServer(const std::string& serverName, CloudInitPlan& out, std::string& error)
{
    out = CloudInitPlan{};
    auto& mgr = CCGSLServerManager::instance();
    if (!mgr.serverExists(serverName) || !mgr.validateServerName(serverName).empty()) {
        error = "服务器不存在"; return false;
    }
    const auto directory = std::filesystem::path(utf8ToWide(
        serverManagerDetail::serverConfigFilePath(serverName, "")));
    std::error_code ec;
    std::filesystem::path fs;
    for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
        if (!isCloudInitEntryName(wideToUtf8(it->path().filename().wstring()))) continue;
        if (!fs.empty()) { error = "初始化信息重复"; return false; }
        fs = it->path();
    }
    if (ec || fs.empty()) { error = "没有可用的初始化信息"; return false; }
    if (std::filesystem::is_symlink(fs, ec) || !std::filesystem::is_regular_file(fs, ec)) {
        error = "没有可用的初始化信息"; return false;
    }
    const auto size = std::filesystem::file_size(fs, ec);
    if (ec || size == 0 || size > kCloudInitMaxBytes) {
        error = "初始化信息为空或过大"; return false;
    }
    return parseCloudInitJson(readFile(wideToUtf8(fs.wstring())), out, error);
}

namespace {

// Capture only bounded plain files inside the current server. In particular,
// do not follow a user_jvm_args junction to an unrelated private directory.
bool cloudCapturePlainFile(const std::string& root, const std::string& relative)
{
    const std::filesystem::path rel(utf8ToWide(relative));
    if (rel.empty() || rel.is_absolute() || rel.has_root_name()) return false;
    auto file = std::filesystem::path(utf8ToWide(root));
    auto plain = [](const std::filesystem::path& p) {
        const auto flags = GetFileAttributesW(p.c_str());
        return flags != INVALID_FILE_ATTRIBUTES && !(flags & FILE_ATTRIBUTE_REPARSE_POINT);
    };
    if (!plain(file)) return false;
    for (const auto& part : rel) {
        if (part == L".." || part == L".") return false;
        file /= part;
        if (!plain(file)) return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(file, ec) && !ec;
}

std::optional<std::string> cloudCaptureSmallFile(const std::string& root, const std::string& name)
{
    if (!cloudCapturePlainFile(root, name)) return {};
    std::ifstream file(std::filesystem::path(utf8ToWide(root + "/" + name)), std::ios::binary);
    if (!file.is_open()) return {};
    std::string text(64 * 1024 + 1, '\0');
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(file.gcount()));
    if (file.bad() || (!file.eof() && file.fail()) || text.size() > 64 * 1024) return {};
    return text;
}

std::string cloudCapturePathJava(const std::string& root)
{
    // Match a literal 'java' in the script's working directory and inherited
    // PATH. No cmd execution or environment expansion. Ambiguous non-EXE Java
    // commands require manual configuration instead of probing the wrong JVM.
    std::vector<wchar_t> path(32768), found(32768);
    const auto length = GetEnvironmentVariableW(L"PATH", path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return {};
    const auto search = utf8ToWide(root) + L";" + std::wstring(path.data(), length);
    for (const auto* other : {L"java.com", L"java.cmd", L"java.bat"}) {
        if (SearchPathW(search.c_str(), other, nullptr, static_cast<DWORD>(found.size()), found.data(), nullptr))
            return {};
    }
    const auto size = SearchPathW(search.c_str(), L"java.exe", nullptr,
        static_cast<DWORD>(found.size()), found.data(), nullptr);
    return size && size < found.size() ? wideToUtf8(std::wstring(found.data(), size)) : std::string();
}

bool cloudCaptureConfiguredJava(const std::string& configured, const std::string& selected)
{
    // A downloaded script must not introduce a new executable to probe. Only
    // the Java already selected by the user is eligible; normalize existing
    // aliases without invoking either path or inspecting process arguments.
    if (configured.empty() || selected.empty()) return false;
    std::error_code configuredError, selectedError;
    const auto expected = std::filesystem::canonical(std::filesystem::path(utf8ToWide(configured)), configuredError);
    const auto actual = std::filesystem::canonical(std::filesystem::path(utf8ToWide(selected)), selectedError);
    return !configuredError && !selectedError && _wcsicmp(expected.c_str(), actual.c_str()) == 0;
}

} // namespace

CloudInitPlan cloudInitInputs(const std::string& serverName, const BackupSelection& sel)
{
    json cfg = CCGSLServerManager::instance().readServerConfig(serverName);
    const std::string root = CCGSLServerManager::instance().serverDir(serverName);
    std::string coreName = jget(cfg, "core_file_name", std::string());
    std::string scriptAnchorRelative;
    const auto scriptName = cloudInitFoldAscii(coreName);
    const bool scriptCore = scriptName.size() >= 4 &&
        (scriptName.substr(scriptName.size() - 4) == ".bat" || scriptName.substr(scriptName.size() - 4) == ".cmd");
    bool scriptCaptured = !scriptCore;
    bool scriptLoaderAnchor = false;
    bool scriptFabricSubcommand = false;
    if (scriptCore && cloudInitSafeFileName(coreName)) {
        const auto script = cloudCaptureSmallFile(root, coreName);
        const auto userArgs = cloudCaptureSmallFile(root, "user_jvm_args.txt");
        const auto launch = captureCloudScript(script.value_or(""), userArgs.value_or(""));
        const auto selectedJava = launch.usesPathJava ? cloudCapturePathJava(root) : launch.javaExecutable;
        if (script && launch.ok && cloudCaptureConfiguredJava(jget(cfg, "java_path", std::string()), selectedJava)
            && (!launch.usesUserJvmArgs || userArgs.has_value())
            && (!cfg.contains("jvm_arg") || (cfg["jvm_arg"].is_array() && cfg["jvm_arg"].empty()))) {
            // run.bat is not a mirror JAR. Bind all hashes and download records
            // below to the actual bootstrap JAR, never the script bytes.
            coreName = launch.coreFileName.empty() ? "server.jar" : launch.coreFileName;
            cfg["core_file_name"] = coreName;
            cfg["jvm_arg"] = launch.jvmArgs;
            // A BAT starts Java itself, so the normal launcher's memory fields
            // are not applied. Only its actual safe -Xms/-Xmx may be captured.
            cfg.erase("min_memory"); cfg.erase("max_memory"); cfg.erase("memory_unit");
            const auto configuredType = cloudInitFoldAscii(jget(cfg, "server_type", std::string()));
            if (configuredType.empty() || configuredType == "custom")
                cfg["server_type"] = launch.loader.present ? launch.loader.serverType : "";
            // Keep the user's configured path, already proven to be the same
            // executable as the inert launch description above.
            scriptCaptured = true;
            scriptLoaderAnchor = launch.loader.present;
            scriptFabricSubcommand = launch.usesFabricServerSubcommand;
            if (scriptLoaderAnchor && !cloudCapturePlainFile(root, coreName)) {
                std::string argsPath;
                for (const auto& arg : launch.jvmArgs) {
                    const auto text = arg.get<std::string>();
                    if (!text.empty() && text.front() == '@') argsPath = text.substr(1);
                }
                const auto argsText = cloudCaptureSmallFile(root, argsPath);
                if (argsText) {
                    // Modern NeoForge's path omits MC. Read its explicit inert
                    // --fml.mcVersion fact; never derive MC from loader digits.
                    const auto declaredMc = provisionLaunchOption(*argsText, R"(--fml\.mcVersion)");
                    if ((!cfg.contains("extra_data") || cfg["extra_data"].is_object())
                        && cloudInitSafeToken(declaredMc) && cloudInitJavaMajorForMinecraft(declaredMc) > 0) {
                        if (!cfg.contains("extra_data")) cfg["extra_data"] = json::object();
                        if (jget(cfg["extra_data"], "mc_version", std::string()).empty())
                            cfg["extra_data"]["mc_version"] = declaredMc;
                    }
                    const auto seed = deriveCloudInitPlan(cfg, json::object(), cloudUploadModeName(sel.cloudUploadMode));
                    std::string chosenName, choiceError;
                    if (chooseForgeArgsRuntimeAnchor(cloudProvisionRequestForPlan(seed), argsPath, *argsText,
                        [&](const std::string& relative) {
                            if (!cloudCapturePlainFile(root, relative)) return -1LL;
                            std::error_code sizeError;
                            const auto size = std::filesystem::file_size(
                                std::filesystem::path(utf8ToWide(root + "/" + relative)), sizeError);
                            return sizeError || size > 8ULL * 1024 * 1024 * 1024
                                ? -1LL : static_cast<long long>(size);
                        }, scriptAnchorRelative, chosenName, choiceError)) {
                        coreName = chosenName;
                        cfg["core_file_name"] = coreName;
                    }
                }
            }
        }
    }
    if (coreName.empty() && fileExists(root + "/server.jar")) {
        coreName = "server.jar"; cfg["core_file_name"] = coreName;
    }
    const std::string coreRelative = scriptAnchorRelative.empty() ? coreName : scriptAnchorRelative;
    const std::string core = root + "/" + coreRelative;
    std::error_code ec;
    const auto path = std::filesystem::path(utf8ToWide(core));
    const bool safeCore = scriptCaptured && cloudInitSafeFileName(coreName) && !coreName.empty()
        && cloudCapturePlainFile(root, coreRelative)
        && !std::filesystem::is_symlink(path, ec) && !ec
        && std::filesystem::is_regular_file(path, ec) && !ec;
    std::string digest;
    json record = json::object();
    if (safeCore) {
        digest = fileSha256Hex(core);
        // A filename alone is not download provenance. Bind old download
        // registry facts to the actual configured bytes, including renamed jars.
        auto& downloads = CCGSLDownloadEntries::instance();
        const auto actualMd5 = cloudInitFoldAscii(downloads.fileMd5Hex(core));
        if (!scriptLoaderAnchor && !actualMd5.empty())
            record = cloudInitDownloadRecordForDigest(downloads.entriesList(), actualMd5);
    }
    CloudInitPlan p = deriveCloudInitPlan(cfg, record, cloudUploadModeName(sel.cloudUploadMode));
    p.createdByVersion = appVersion();
    bool scriptSubcommandVerified = !scriptFabricSubcommand;
    if (safeCore) {
        p.coreBytes = static_cast<long long>(std::filesystem::file_size(path, ec));
        if (ec) p.coreBytes = 0;
        p.coreSha256 = cloudInitFoldAscii(digest);
        const auto infos = listZipEntriesEx(core);
        const auto metadata = [&](const std::string& name) {
            std::size_t matches = 0; long long size = -1;
            for (const auto& info : infos) if (cloudInitFoldAscii(info.name) == cloudInitFoldAscii(name)) {
                ++matches;
                if (info.name == name && !info.isDirectory) size = info.sizeBytes;
            }
            if (matches != 1 || size < 0 || size > 256 * 1024) return std::string();
            const auto text = readZipEntryBounded(core, name, 256 * 1024);
            return static_cast<long long>(text.size()) == size ? text : std::string();
        };
        if (infos.size() <= 100000) {
            const auto manifest = metadata("META-INF/MANIFEST.MF");
            const auto properties = metadata("install.properties");
            enrichCloudInitJarMetadata(p,
                json::parse(metadata("version.json"), nullptr, false),
                json::parse(metadata("install_profile.json"), nullptr, false),
                scriptLoaderAnchor ? std::string() : manifest, properties);
            if (scriptFabricSubcommand) {
                CloudInitPlan bootstrap;
                enrichCloudInitJarMetadata(bootstrap, json::object(), json::object(), "", properties);
                scriptSubcommandVerified = p.serverType == "fabric" && bootstrap.serverType == "fabric"
                    && !bootstrap.minecraftVersion.empty() && !bootstrap.coreVersion.empty();
            }
        }
    }
    CloudInitPlan saved; std::string savedError;
    if (p.serverType != "unknown" && loadCloudInitForServer(serverName, saved, savedError)
        && saved.coreFileName == p.coreFileName && !p.coreSha256.empty()
        && saved.coreSha256 == p.coreSha256) {
        if (p.serverType.empty()) p.serverType = saved.serverType;
        if (p.minecraftVersion.empty()) p.minecraftVersion = saved.minecraftVersion;
        if (p.coreVersion.empty()) p.coreVersion = saved.coreVersion;
        if (p.coreBuild.empty()) p.coreBuild = saved.coreBuild;
    }
    const json extra = cfg.is_object() && cfg.contains("extra_data") && cfg["extra_data"].is_object()
        ? cfg["extra_data"] : json::object();
    const json source = extra.contains("cloud_environment_source") && extra["cloud_environment_source"].is_object()
        ? extra["cloud_environment_source"] : json::object();
    if (p.serverType != "unknown" && !p.coreSha256.empty()
        && jget(source, "runtimeCoreFileName", std::string()) == p.coreFileName
        && jget(source, "runtimeCoreSha256", std::string()) == p.coreSha256) {
        CloudInitPlan candidate = p;
        candidate.coreArtifactKind = jget(source, "artifactKind", std::string("runtime-jar"));
        candidate.sourceArtifactFileName = jget(source, "sourceArtifactFileName", std::string());
        candidate.sourceArtifactSha256 = jget(source, "sourceArtifactSha256", std::string());
        candidate.sourceArtifactBytes = jget(source, "sourceArtifactBytes", 0LL);
        if (candidate.minecraftVersion.empty()) candidate.minecraftVersion = jget(source, "minecraftVersion", std::string());
        if (candidate.coreVersion.empty()) candidate.coreVersion = jget(source, "coreVersion", std::string());
        if (candidate.coreBuild.empty()) candidate.coreBuild = jget(source, "coreBuild", std::string());
        std::string sourceError;
        if (validateCloudInitPlan(candidate, sourceError)) p = std::move(candidate);
    }
    if (p.coreArtifactKind == "installer" && !p.coreSha256.empty()) {
        p.sourceArtifactFileName = p.coreFileName;
        p.sourceArtifactSha256 = p.coreSha256;
        p.sourceArtifactBytes = p.coreBytes;
    }
    // This is the same effective Java used by ServerProcessStart: there is no
    // fallback resolver when java_path is empty. Never label an MC minimum or
    // an old saved preference as this upload's actual Java observation.
    const std::string java = jget(cfg, "java_path", std::string());
    p.javaMajor = 0; p.javaVersion.clear();
    if (!java.empty() && fileExists(java)) {
        const auto observed = CCGSLJavaDetector::probeVersion(java);
        const int major = CCGSLJavaDetector::majorOfVersion(observed);
        if (major > 0 && cloudInitJavaMajorOfVersion(observed) == major) {
            p.javaMajor = major; p.javaVersion = observed;
        }
    }
    p.launch.kind = cloudInitLaunchKind(p.serverType);
    if (p.javaMajor <= 0 || p.javaVersion.empty()) p.captureComplete = false;
    if (!scriptCaptured || !scriptSubcommandVerified || !safeCore || p.coreBytes <= 0 || p.coreSha256.empty()
        || cloudInitFoldAscii(fileSha256Hex(core)) != p.coreSha256) p.captureComplete = false;
    return p;
}

BackupPlan planBackupParts(const std::string& serverName, const BackupSelection& sel,
                           long long partBytes, int maxParts, CloudProgress progress,
                           bool bypassFilter, const std::atomic<bool>* cancel)
{
    BackupPlan plan;
    const auto cancelled = [cancel]() { return cancel != nullptr && cancel->load(); };
    try {
        if (partBytes <= 0 || maxParts <= 0) {
            plan.error = "storage capability missing (partBytes/maxParts)";
            return plan;
        }
        const std::string serverDir = CCGSLServerManager::instance().serverDir(serverName);
        if (!std::filesystem::is_directory(std::filesystem::path(utf8ToWide(serverDir)))) {
            plan.error = "server dir not found: " + serverDir;
            return plan;
        }
        // ---- P3:包内清单的输入(归属 serverId + 本次生效的选择)----
        // 归属用**既有** extra_data.server_id(不新造 id);配置里没有就留空,
        // 由清单的 server_id_registered=false 说出来。这里只读,不写任何配置。
        {
            plan.manifest = cloudManifestInputs(serverName, sel);
            plan.cloudInitEntryName = kCloudInitEntryName;
            const auto init = cloudInitInputs(serverName, sel);
            if (sel.cloudUploadMode == CloudUploadMode::Smart
                && !validateSmartCloudInitCapture(init, plan.error)) return plan;
            plan.cloudInitJson = buildCloudInitJson(init);
            if (plan.cloudInitJson.empty()) { plan.error = "无法生成初始化清单"; return plan; }
        }
        // 与 prepareBackupPackage 同一套:level-name 缺口由收集阶段补判。
        BackupSelection sel2 = sel;
        {
            const std::string props = readFile(serverDir + "/server.properties");
            std::string level = "world";
            if (!props.empty()) {
                try {
                    // parseKeyValueLines 在 CCGSLTextUtils.h;这里只取一行,避免多拉一个头。
                    const std::string key = "level-name=";
                    const size_t pos = props.find(key);
                    if (pos != std::string::npos) {
                        size_t eol = props.find('\n', pos);
                        if (eol == std::string::npos) {
                            eol = props.size();
                        }
                        std::string v = props.substr(pos + key.size(), eol - pos - key.size());
                        while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) {
                            v.pop_back();
                        }
                        if (!v.empty()) {
                            level = v;
                        }
                    }
                } catch (...) {
                }
            }
            for (const std::string& d : { level, level + "_nether", level + "_the_end" }) {
                if (sel2.includeWorlds) {
                    sel2.extraIncludes.push_back(d);
                } else {
                    sel2.extraExcludes.push_back(d);
                }
            }
        }

        struct Collector {
            std::vector<BackupPlanEntry> entries;
            long long excluded = 0;
            long long total = 0;
            long long largest = 0;

            bool walk(const std::filesystem::path& dir, const std::string& rel,
                      const std::string& srcRoot, const BackupSelection& s, bool bypass,
                      const std::string& tree)
            {
                std::vector<std::filesystem::directory_entry> items;
                std::error_code ec;
                for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
                     it.increment(ec)) {
                    items.push_back(*it);
                }
                std::sort(items.begin(), items.end(),
                          [](const std::filesystem::directory_entry& a,
                             const std::filesystem::directory_entry& b) {
                              return a.path().filename().wstring() < b.path().filename().wstring();
                          });
                for (const auto& e : items) {
                    std::error_code ec2;
                    if (e.is_symlink(ec2)) {
                        continue;
                    }
                    const std::string name = wideToUtf8(e.path().filename().wstring());
                    if (name.empty()) {
                        continue;
                    }
                    const std::string childRel = rel.empty() ? name : rel + "/" + name;
                    if (rel.empty() && cloudInitIsReservedMetadataName(name)) {
                        ++excluded;
                        continue; // Regenerated metadata never becomes payload.
                    }
                    const bool isDir = e.is_directory(ec2);
                    if (!bypass) {
                        const FilterDecision d = decideEntry(childRel, isDir, s);
                        if (!d.include) {
                            ++excluded;
                            continue;
                        }
                    }
                    if (isDir) {
                        if (!walk(e.path(), childRel, srcRoot, s, bypass, tree)) {
                            return false;
                        }
                        continue;
                    }
                    std::error_code szEc;
                    const auto sz = std::filesystem::file_size(e.path(), szEc);
                    BackupPlanEntry pe;
                    pe.srcRoot = srcRoot;
                    pe.rel = childRel;
                    pe.size = szEc ? 0 : static_cast<long long>(sz);
                    pe.tree = tree;
                    total += pe.size;
                    largest = std::max(largest, pe.size);
                    entries.push_back(pe);
                }
                return true;
            }
        };

        Collector c;
        if (!c.walk(std::filesystem::path(utf8ToWide(serverDir)), std::string(), serverDir, sel2,
                    bypassFilter, kManifestTreeServer)) {
            plan.error = "collect failed";
            return plan;
        }
        // 第二棵树:serverconfig/<name>/
        {
            std::string cfgRel = serverManagerDetail::serverConfigFilePath(serverName, "");
            while (!cfgRel.empty() && (cfgRel.back() == '/' || cfgRel.back() == '\\')) {
                cfgRel.pop_back();
            }
            if (std::filesystem::is_directory(std::filesystem::path(utf8ToWide(cfgRel)))) {
                BackupSelection configSelection = sel2;
                configSelection.cloudUploadMode = CloudUploadMode::Custom;
                if (!c.walk(std::filesystem::path(utf8ToWide(cfgRel)), std::string(), cfgRel, configSelection,
                            bypassFilter, kManifestTreeServerConfig)) {
                    plan.error = "collect failed (serverconfig)";
                    return plan;
                }
            }
        }
        // 稳定排序:先 srcRoot 再 rel(跨树顺序固定,planFingerprint 才稳定)
        std::sort(c.entries.begin(), c.entries.end(),
                  [](const BackupPlanEntry& a, const BackupPlanEntry& b) {
                      if (a.srcRoot != b.srcRoot) {
                          return a.srcRoot < b.srcRoot;
                      }
                      return a.rel < b.rel;
                  });

        plan.totalBytes = c.total;
        plan.largestFile = c.largest;
        plan.excludedCount = c.excluded;
        plan.targetPartBytes = static_cast<long long>(static_cast<double>(partBytes)
                                                     * kPartTargetRatio);
        if (plan.targetPartBytes <= 0) {
            plan.targetPartBytes = partBytes;
        }
        // 单文件独占一卷的安全边(0.98*partBytes;**工程边,非契约值** —— §7-M4)
        const long long singleFileLimit = static_cast<long long>(static_cast<double>(partBytes)
                                                                * kSingleFileMargin);
        if (plan.largestFile > singleFileLimit) {
            plan.error = "single_file_too_large: 有一个文件 " + std::to_string(plan.largestFile)
                + " 字节,超过单卷可用上限 " + std::to_string(singleFileLimit)
                + " 字节;请取消勾选「依赖库/版本/核心 jar」或改用「仅存档」模式。";
            return plan;
        }

        // 分组:累积到 T 停;单文件 > T 独占一卷
        BackupPartPlan cur;
        cur.index = 1;
        for (const auto& e : c.entries) {
            if (cancelled()) {
                plan.error = "用户取消";
                return plan;
            }
            const bool alone = e.size > plan.targetPartBytes;
            if (alone) {
                // 先收尾当前卷,再让这个文件独占一卷
                if (!cur.files.empty()) {
                    plan.parts.push_back(cur);
                    cur = BackupPartPlan{};
                    cur.index = static_cast<int>(plan.parts.size()) + 1;
                }
                BackupPartPlan solo;
                solo.index = static_cast<int>(plan.parts.size()) + 1;
                solo.files.push_back(e);
                solo.rawBytes = e.size;
                solo.plannedZipBytes = e.size;
                plan.parts.push_back(solo);
                continue;
            }
            if (cur.rawBytes + e.size > plan.targetPartBytes && !cur.files.empty()) {
                plan.parts.push_back(cur);
                cur = BackupPartPlan{};
                cur.index = static_cast<int>(plan.parts.size()) + 1;
            }
            cur.files.push_back(e);
            cur.rawBytes += e.size;
            cur.plannedZipBytes += e.size;
        }
        if (!cur.files.empty()) {
            plan.parts.push_back(cur);
        }

        plan.partCount = static_cast<int>(plan.parts.size());
        if (plan.partCount <= 0) {
            plan.error = "nothing to back up (all entries excluded)";
            return plan;
        }
        if (plan.partCount > maxParts) {
            // 文案带 backup_too_large 码 + 可执行建议:UI 与既有断言都依赖这两个特征
            plan.error = "backup_too_large: 需要 " + std::to_string(plan.partCount)
                + " 个分卷,超过上限 " + std::to_string(maxParts)
                + " 卷(单卷上限 " + std::to_string(partBytes)
                + " 字节);请取消勾选「依赖库(libraries)/版本(versions)/核心 jar」,"
                  "或改用「仅存档」模式后重试。";
            return plan;
        }
        // 硬约束:每卷 >0 且 Σ 精确等于总量
        long long sum = 0;
        for (const auto& p : plan.parts) {
            if (p.rawBytes <= 0) {
                plan.error = "empty part planned";
                return plan;
            }
            if (p.rawBytes > partBytes) {
                plan.error = "part_too_large(计划值 "
                    + std::to_string(p.rawBytes) + " > partBytes " + std::to_string(partBytes)
                    + ");请取消勾选「依赖库/版本/核心 jar」。";
                return plan;
            }
            sum += p.plannedZipBytes;
        }
        if (sum != plan.totalBytes) {
            plan.error = "planned sum mismatch: " + std::to_string(sum) + " != "
                + std::to_string(plan.totalBytes);
            return plan;
        }
        plan.ok = true;
        // P3:本次**生效**的选择 = 真正喂给 decideEntry 的那一份(含 level-name 缺口补判)。
        plan.manifest.effective = sel2;
        if (progress) {
            try {
                progress("plan", 100,
                         "parts=" + std::to_string(plan.partCount) + " bytes="
                             + std::to_string(plan.totalBytes));
            } catch (...) {
            }
        }
        return plan;
    } catch (const winrt::hresult_error& e) {
        plan.error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        plan.error = e.what();
    } catch (...) {
        plan.error = "未知异常";
    }
    return plan;
}

// ---------------------------------------------------------------- 逐卷打包

BackupPartPackage packBackupPart(const BackupPlan& plan, int partIndex, CloudProgress progress,
                                 const std::atomic<bool>* cancel)
{
    BackupPartPackage out;
    try {
        if (!cloudInitPlanEntryNameValid(plan)) {
            out.error = "初始化清单归档名无效";
            return out;
        }
        if (partIndex < 1 || partIndex > static_cast<int>(plan.parts.size())) {
            out.error = "bad part index";
            return out;
        }
        if (cancel != nullptr && cancel->load()) {
            out.error = "用户取消";
            return out;
        }
        const BackupPartPlan& part = plan.parts[static_cast<size_t>(partIndex - 1)];
        // staging 名用源根目录的**末段**(服务器名),不是整条路径
        // (与 cloudPartStageServerName 同源:那条路径要用**同一个**名字才能删干净)
        const std::string srvName = cloudPartStageServerName(part);
        const std::string stageDir = cloudPartStageDir(srvName, partIndex);
        removePath(stageDir);
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(utf8ToWide(stageDir)), ec);
        if (!std::filesystem::is_directory(std::filesystem::path(utf8ToWide(stageDir)), ec)) {
            out.error = "cannot create part staging dir";
            return out;
        }
        cloudWriteOwnerMarker(stageDir); // 清理器靠它判存活
        // ★★ 被 zip 的目录 = stageDir/**payload**(第 12 次构建的根因修复)
        // 为什么必须是**子目录**(而不是直接 zip stageDir):
        //   owner.json 的内容是 {pid, processStartTimeMs, createdAtMs}(core/CCGSLCloudParts.cpp:80-109),
        //   其中 createdAtMs = 本次写标记的墙钟、pid = 本进程 —— 两次打包**必然不同**。而
        //   zipDirectoryEx 会把源目录下**所有**普通文件收进包里 ⇒ 旧实现下"同一份备份内容"
        //   两次打包得到的是**不同的字节**(实测复现:700815 vs 700816,1 字节之差,
        //   见 evidence/fix-resumedecl/model:仓库自带 minizip+zlib 1.3.1 逐字复刻该写包路径,
        //   用两个只差 createdAtMs 的 owner.json 得到 700813/700816,而服务端日志实测 700815/700816)。
        //   后果:① 续传时"重新打包"产出与首次声明(sizeBytes)不一致 ⇒ 服务端 400 size_mismatch;
        //        ② 整份/逐卷 sha256 不再等价于"内容标识" ⇒ 秒传/去重/续传包身份全不可靠。
        // 判据(zip 里不许出现 owner.json)由自测 ⑥ 直接断言(解包后 fileExists(owner.json) == false)。
        // 标记仍然写在 stageDir 根上(清理器按 `<entry>/owner.json` 读,契约不变),
        // 只是把它挡在**被 zip 的子树之外**。
        const std::string payloadDir = stageDir + "/payload";
        std::filesystem::create_directories(std::filesystem::path(utf8ToWide(payloadDir)), ec);
        if (!std::filesystem::is_directory(std::filesystem::path(utf8ToWide(payloadDir)), ec)) {
            out.error = "cannot create part payload dir";
            removePath(stageDir);
            return out;
        }

        // 每个条目的**包内实际字节数**:被改写过的条目(凭据剥离 / P6 白名单投影)与
        // plan 里的原始大小不同 —— 包内清单要写**包里真实的大小**,否则恢复侧(P4)的
        // "清单 vs 包内条目"核对会对这些条目误报 sizeMismatch。
        std::map<std::string, long long> stagedSize;
        for (const auto& f : part.files) {
            if (cancel != nullptr && cancel->load()) {
                out.error = "用户取消";
                removePath(stageDir);
                return out;
            }
            const std::string src = f.srcRoot + "/" + f.rel;
            const std::string dst = payloadDir + "/" + f.rel;
            std::error_code ec2;
            std::filesystem::create_directories(
                std::filesystem::path(utf8ToWide(dst)).parent_path(), ec2);
            // ---- ★ P6:CCGSL 侧配置**按白名单投影**后再进包 ----
            // 只有 serverconfig 树里的那份每服务器配置走这条路(见 CCGSLConfigWhitelist.h):
            // 机器相关路径( java_path / external_dir )、本机记账、未登记键、凭据形状的键
            // 一律**不进包**;份内键原样带过去。读不出来 ⇒ 原样进包 + 响亮记一行(不因它
            // 坏掉就拒绝整个备份)。
            // 末段名 = 每服务器配置(app 的 serverconfig/<name>/CCGSLServerConfig.json)。
            // 只认**末段**:单卷路径里 rel 带 "serverconfig/<name>/" 前缀,多卷路径里不带。
            const std::string entryBase =
                f.rel.substr(f.rel.find_last_of('/') == std::string::npos
                                 ? 0
                                 : f.rel.find_last_of('/') + 1);
            if (f.tree == kManifestTreeServerConfig
                && entryBase == serverManagerDetail::kPerServerConfigName) {
                const std::string original = readFile(src);
                if (!original.empty()) {
                    const ConfigEntryProjection pr = projectServerConfigTextForBackup(original);
                    const std::string body = pr.ok ? pr.text : original;
                    std::error_code ec3;
                    std::filesystem::create_directories(
                        std::filesystem::path(utf8ToWide(dst)).parent_path(), ec3);
                    if (!writeFile(dst, body)) {
                        out.error = "staging projected write failed: " + f.rel;
                        removePath(stageDir);
                        return out;
                    }
                    stagedSize[f.rel] = static_cast<long long>(body.size());
                    if (pr.ok) {
                        CCGSLLogger::instance().info("cloud part " + std::to_string(partIndex)
                                                     + " config projected entry=" + f.rel + " "
                                                     + pr.auditLine());
                    } else {
                        CCGSLLogger::instance().warning("cloud part " + std::to_string(partIndex)
                                                        + " config NOT projected entry=" + f.rel
                                                        + " " + pr.auditLine());
                    }
                    continue;
                }
            }
            // ---- ★ 凭据剥离(SPEC §B9.3 方案 (b)):与单卷路径**同一份实现** ----
            // 多卷有它自己的一套 staging 循环(不是 collectEntry 那条),所以必须在这里
            // 再走一次同样的剥离 —— 否则"改写副本"只在单卷生效,而多卷下闸门会把整份
            // 备份拦掉(Palworld/Minecraft 只要设过 RCON 就永远备份不了)。
            // 同样必须**走复制**:硬链接 + 就地改写会改掉用户的原始文件。
            if (isCredentialBearingFile(f.rel)) {
                const std::string text = readFile(src);
                if (!text.empty()) {
                    std::string redacted = text;
                    std::vector<std::string> notes;
                    if (redactCredentialsInText(f.rel, redacted, notes)) {
                        if (!writeFile(dst, redacted)) {
                            out.error = "staging redacted write failed: " + f.rel;
                            removePath(stageDir);
                            return out;
                        }
                        CCGSLLogger::instance().info("cloud part " + std::to_string(partIndex)
                                                     + " redacted entry=" + f.rel + " notes="
                                                     + std::to_string(notes.size()));
                        stagedSize[f.rel] = static_cast<long long>(redacted.size());
                        continue;
                    }
                }
            }
            // 硬链接优先(大目录零拷贝),跨卷/权限失败回退复制 —— 与既有 staging 同语义
            std::filesystem::create_hard_link(std::filesystem::path(utf8ToWide(src)),
                                              std::filesystem::path(utf8ToWide(dst)), ec2);
            if (ec2) {
                if (!copyPath(src, dst)) {
                    out.error = "staging copy failed: " + f.rel;
                    removePath(stageDir);
                    return out;
                }
            }
        }

        const std::string stamp = std::to_string(nowMsReal());
        const std::string zipPath = cloudPartZipPath(partIndex, stamp);
        // ---- ★ P3:包内清单(这一卷属于哪台服务器 / 含哪些条目 / 本次生效的选择)----
        // 三条纪律(每条都有判据):
        //   ① **不带墙钟** ⇒ 清单不影响"同一输入两次打包逐字节相同"(自测 ⑥ 的既有契约);
        //   ② 与目录内容**合并进同一次排序**(zipDirectoryEx 的 extraEntries)⇒ 读回来的
        //      条目顺序仍是规范序(⑥-A3 的判据对含清单的包照样成立);
        //   ③ 出包前先跑**凭据形状**审计(清单里不许出现令牌/口令形状)⇒ 命中即响亮失败。
        std::vector<ZipExtraEntry> manifestEntries;
        if (!plan.manifest.serverName.empty()) {
            ManifestBuildInput mi = plan.manifest;
            mi.partIndex = partIndex;
            mi.partCount = plan.partCount;
            mi.excludedCount = plan.excludedCount;
            for (const auto& f : part.files) {
                ManifestEntryInput me;
                me.path = f.rel;
                const auto ov = stagedSize.find(f.rel);
                me.size = (ov == stagedSize.end()) ? f.size : ov->second;
                me.tree = f.tree;
                mi.entries.push_back(me);
            }
            if (partIndex == 1 && !plan.cloudInitJson.empty()) {
                mi.entries.push_back(ManifestEntryInput{ plan.cloudInitEntryName,
                    static_cast<long long>(plan.cloudInitJson.size()), kManifestTreeServer });
                manifestEntries.push_back(ZipExtraEntry{ plan.cloudInitEntryName, plan.cloudInitJson });
            }
            const std::string manifestText = buildBackupManifestJson(mi);
            const ManifestSecurityAudit audit = auditManifestForSecrets(manifestText);
            if (!audit.ok) {
                out.error = "包内清单命中凭据形状,已拒绝打包(不许把令牌放进包):"
                    + (audit.violations.empty() ? std::string("(未知)") : audit.violations.front());
                removePath(stageDir);
                return out;
            }
            ZipExtraEntry ex;
            ex.name = kBackupManifestEntryName;
            ex.bytes = manifestText;
            manifestEntries.push_back(ex);
        }
        // 契约:ui/Pages/CloudUiHelpers.h 的 cloudParsePartProgress 只认 "part=<i>/<N>";
        // 只有 "part=<i>" 视为缺失(向后兼容,单卷进度行逐字不变)。
        // 为什么是 > 1 而不是 > 0:单卷计划(partTotal==1)若发 "part=1/1",会改变单卷进度行
        // (b-4 判据要求单卷退化时逐字不变),且验收断言 J3 要求单卷时 detail 的 part 记号
        // **不带** "/"。
        // N 来自已经算好的 plan(core/CCGSLCloudParts.h:116;planBackupParts 之后即固定,
        // 不会重新规划)。partSuffix 必须**按值捕获**:lambda 可能活过当前栈帧
        // (c4-ui/lambda-capture-sweep.md 的既有教训)。
        const int partTotal = plan.partCount;
        const std::string partSuffix = "part=" + std::to_string(partIndex)
                                     + (partTotal > 1 ? ("/" + std::to_string(partTotal))
                                                      : std::string());
        const bool zipped = zipDirectoryEx(payloadDir, zipPath,
                                           [&progress, partSuffix](double percent,
                                                                   const std::string& cur) {
                                               if (!progress) {
                                                   return;
                                               }
                                               try {
                                                   progress("pack", static_cast<int>(percent),
                                                            partSuffix + " " + cur);
                                               } catch (...) {
                                               }
                                           },
                                           manifestEntries);
        removePath(stageDir); // staging 用完即删(峰值只留一个卷 zip)
        if (!zipped) {
            removePath(zipPath);
            out.error = "zip failed (part " + std::to_string(partIndex) + ")";
            return out;
        }
        const FileDigests digests = fileSha256AndMd5(zipPath);
        if (digests.sha256.empty()) {
            removePath(zipPath);
            out.error = "sha256 failed (part " + std::to_string(partIndex) + ")";
            return out;
        }
        const long long size = fileSize(zipPath);
        if (size <= 0) {
            removePath(zipPath);
            out.error = "part zip missing";
            return out;
        }
        out.ok = true;
        out.zipPath = zipPath;
        out.sha256 = digests.sha256;
        out.md5 = digests.md5;
        out.sizeBytes = size;
        return out;
    } catch (const winrt::hresult_error& e) {
        out.error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        out.error = e.what();
    } catch (...) {
        out.error = "未知异常";
    }
    return out;
}

} // namespace cloud
} // namespace ccgsl
