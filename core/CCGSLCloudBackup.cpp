/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档编排实现。设计与理由见 CCGSLCloudBackup.h 头部。
 */
#include "pch.h"
#include "CCGSLCloudBackup.h"

#include "CCGSLCloudBackupStore.h"
#include "CCGSLAuthClient.h"   // fetchMe(配额;SPEC 第 11 节冻结接口)
#include "CCGSLBackupFilter.h"
#include "CCGSLBackupManifest.h" // P3 包内清单(单卷路径与多卷共用同一份构建器)
#include "CCGSLCloudProvision.h"
#include "CCGSLConfigWhitelist.h" // P6:白名单投影(打包)+ 三层补齐(恢复)
#include "CCGSLCloudParts.h"   // planBackupParts/packBackupPart/清理器
#include "CCGSLCloudUploadDetail.h"
#include "CCGSLCommon.h"
#include "CCGSLEncoding.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h" // 超时常量
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerManagerUtils.h"
#include "CCGSLTextUtils.h"
#include "CCGSLZipUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <map>
#include <system_error>
#include <vector>

namespace ccgsl {
namespace cloud {

namespace {

constexpr auto kTempRelDir = "CCGSL/CloudBackupTemp";
// 单文件上限**不硬编码**:以服务端返回的 maxFileBytes 为准(SPEC 13/14 修正:
// localdisk 本地存储后端远大于 10 GiB,pan123 才是 10 GiB)。这里只留一个
// "服务端没给值"时的说明文案;上限未知 ⇒ 客户端不做体积预检(服务端 413 才是权威)。
std::string tooLargeMessage(long long estimateBytes, long long limitBytes)
{
    const auto mb = [](long long bytes) {
        return std::to_string(bytes / (1024 * 1024));
    };
    return "backup_too_large: 备份包约 " + mb(estimateBytes) + " MB,超过云端单文件上限 "
        + mb(limitBytes) + " MB(服务端 maxFileBytes);"
        "请取消勾选「依赖库(libraries)/版本(versions)/核心 jar」,或改用「仅存档」模式后重试。";
}
// 参与备份的第二棵树:serverconfig/<name>/(SPEC 6:117 的默认包含)。
constexpr auto kServerConfigKey = "serverconfig";

void notify(const CloudProgress& progress, const std::string& phase, int percent,
            const std::string& detail)
{
    if (!progress) {
        return;
    }
    try {
        progress(phase, percent, detail);
    } catch (...) {
    }
}

// RAII:无论正常返回、提前 return 还是回调抛异常,临时物都要删掉
// (与 CCGSLServerManager::backupWorldSaves 的 removePath 语义一致,只是
// 把"三条出口各自记得删"收敛成一处)。
class ScopedRemoval
{
public:
    explicit ScopedRemoval(std::string path) : m_path(std::move(path)) {}
    ScopedRemoval(const ScopedRemoval&) = delete;
    ScopedRemoval& operator=(const ScopedRemoval&) = delete;
    ~ScopedRemoval()
    {
        if (!m_path.empty()) {
            removePath(m_path);
        }
    }
    void release() { m_path.clear(); }

private:
    std::string m_path;
};

std::string sanitizeForPath(const std::string& raw, size_t limit)
{
    std::string out;
    for (const char c : raw) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
            || c == '_' || c == '-';
        out.push_back(ok ? c : '_');
        if (out.size() >= limit) {
            break;
        }
    }
    if (out.empty()) {
        out = "x";
    }
    return out;
}

std::string isoNowUtc()
{
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    gmtime_s(&tm, &t);
    char buf[32] = { 0 };
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return std::string(buf);
}

std::string nowStamp()
{
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32] = { 0 };
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
    return std::string(buf);
}

bool isDirectory(const std::string& path)
{
    std::error_code ec;
    return std::filesystem::is_directory(std::filesystem::path(utf8ToWide(path)), ec);
}

// SPEC 6:128 的缺口:world 目录名来自 server.properties 的 level-name,
// 过滤器只看相对路径 ⇒ 收集阶段必须把这三个目录显式交给它。
std::string readLevelName(const std::string& serverDir)
{
    const std::string props = readFile(serverDir + "/server.properties");
    if (props.empty()) {
        return "world"; // 没有 server.properties:用 Minecraft 的默认名
    }
    const auto kv = parseKeyValueLines(props);
    const auto it = kv.find("level-name");
    if (it != kv.end() && !it->second.empty()) {
        return it->second;
    }
    return "world";
}

void applyWorldNameGap(BackupSelection& sel, const std::string& level)
{
    if (level.empty()) {
        return;
    }
    for (const std::string& dir : { level, level + "_nether", level + "_the_end" }) {
        if (sel.includeWorlds) {
            sel.extraIncludes.push_back(dir);
        } else {
            sel.extraExcludes.push_back(dir);
        }
    }
}

// 硬链接优先(整台服务器的日志/world 可能有几 GB,复制代价高);跨卷/不支持时
// 回退成复制 —— 与 CCGSLServerManager::backupWorldSaves 的 copyPath 同语义。
bool linkOrCopy(const std::filesystem::path& src, const std::filesystem::path& dst)
{
    std::error_code ec;
    std::filesystem::create_directories(dst.parent_path(), ec);
    ec.clear();
    std::filesystem::create_hard_link(src, dst, ec);
    if (!ec) {
        return true;
    }
    return copyPath(wideToUtf8(src.wstring()), wideToUtf8(dst.wstring()));
}

struct CollectStats {
    long long files = 0;
    long long bytes = 0;
    long long excluded = 0;
    long long redacted = 0;              // 被"改写副本"过的条目数(§B9.3(b))
    std::vector<std::string> notes;      // 剥离了什么(不含凭据原文;给日志/UI)
    std::string error;
    // P3:实际进 staging 的条目清单(path + 字节数 + 来自哪棵树)。
    // 为什么要收:单卷路径的**包内清单**要用它(不许为了写清单再走一遍目录 ——
    // 大存档下那就是第三趟全树 IO)。dryRun(体积预检)不收集。
    std::vector<BackupPlanEntry> entries;
};

// dryRun=true 时只统计(不落 staging):用于打包前的体积预检。
// tree = 这一趟收的是哪棵树(kManifestTreeServer / kManifestTreeServerConfig;
// P3 的包内清单要写出来,恢复路径按 tree 决定落点)。
bool collectDir(const std::filesystem::path& dir, const std::string& rel,
                const std::filesystem::path& stageRoot, const BackupSelection& sel,
                bool bypassFilter, CollectStats& stats, bool dryRun, const std::string& tree);

bool collectEntry(const std::filesystem::path& entryPath, const std::string& rel, bool isDir,
                  const std::filesystem::path& stageRoot, const BackupSelection& sel,
                  bool bypassFilter, CollectStats& stats, bool dryRun, const std::string& tree)
{
    if (!bypassFilter) {
        // 目录条目与文件条目都要判:目录被排 ⇒ 整棵子树不进(不留空目录)。
        const FilterDecision decision = decideEntry(rel, isDir, sel);
        if (!decision.include) {
            ++stats.excluded;
            return true;
        }
    }
    const std::filesystem::path dst = stageRoot / std::filesystem::path(utf8ToWide(rel));
    if (isDir) {
        if (!dryRun) {
            std::error_code ec;
            std::filesystem::create_directories(dst, ec);
        }
        return collectDir(entryPath, rel, stageRoot, sel, bypassFilter, stats, dryRun, tree);
    }
    std::error_code ec;
    const auto size = std::filesystem::file_size(entryPath, ec);
    if (dryRun) {
        ++stats.files;
        stats.bytes += ec ? 0 : static_cast<long long>(size);
        return true;
    }
    // ---- ★ P6:CCGSL 侧配置按**白名单投影**后再进包(与多卷路径同一份实现)----
    // 只有 serverconfig 树里的每服务器配置走这条路:机器相关路径(java_path /
    // external_dir)、本机记账、未登记键、凭据形状的键一律**不进包**。读不出来 ⇒
    // 原样进包 + 响亮记一行(不因配置坏掉而拒绝整个备份;字节仍要过既有凭据闸门)。
    if (tree == kManifestTreeServerConfig
        && rel.substr(rel.find_last_of('/') == std::string::npos ? 0 : rel.find_last_of('/') + 1)
               == serverManagerDetail::kPerServerConfigName) {
        const std::string original = readFile(wideToUtf8(entryPath.wstring()));
        if (!original.empty()) {
            const ConfigEntryProjection pr = projectServerConfigTextForBackup(original);
            const std::string body = pr.ok ? pr.text : original;
            std::filesystem::create_directories(dst.parent_path(), ec);
            if (!writeFile(wideToUtf8(dst.wstring()), body)) {
                stats.error = "staging projected write failed: " + rel;
                return false;
            }
            if (pr.ok) {
                CCGSLLogger::instance().info("cloud backup config projected entry=" + rel + " "
                                             + pr.auditLine());
            } else {
                CCGSLLogger::instance().warning("cloud backup config NOT projected entry=" + rel
                                                + " " + pr.auditLine());
            }
            ++stats.files;
            stats.bytes += static_cast<long long>(body.size());
            stats.entries.push_back(BackupPlanEntry{
                std::string(), rel, static_cast<long long>(body.size()), tree });
            return true;
        }
    }
    // ---- ★ 凭据剥离(SPEC §B9.3 方案 (b),"改写副本")----------------------------
    // **为什么必须在这里、而且必须走"复制"**:staging 的常态是 linkOrCopy 的**硬链接**
    // (core/CCGSLCloudBackup.cpp:162-172)。硬链接与源文件共享同一份数据 —— 就地改写
    // 会**改掉用户原始的 server.properties / PalWorldSettings.ini**(把用户的 RCON 密码
    // 真的删掉)。所以:先读进来 → 在内存里改写 → **写一个新文件**到 staging。
    // 只有"确实要改"时才付这份代价;内容没变化时仍然走原来的硬链接快路。
    if (isCredentialBearingFile(rel)) {
        const std::string text = readFile(wideToUtf8(entryPath.wstring()));
        if (!text.empty()) {
            std::string redacted = text;
            std::vector<std::string> notes;
            if (redactCredentialsInText(rel, redacted, notes)) {
                std::filesystem::create_directories(dst.parent_path(), ec);
                if (!writeFile(wideToUtf8(dst.wstring()), redacted)) {
                    stats.error = "staging redacted write failed: " + rel;
                    return false;
                }
                ++stats.redacted;
                for (auto& n : notes) {
                    stats.notes.push_back(std::move(n));
                }
                CCGSLLogger::instance().info("cloud backup redacted entry=" + rel + " notes="
                                             + std::to_string(notes.size()));
                ++stats.files;
                stats.bytes += ec ? 0 : static_cast<long long>(size);
                {   // 剥离后的**落地大小**可能与源文件不同(值被换成 <redacted>)
                    std::error_code szEc;
                    const auto staged = std::filesystem::file_size(dst, szEc);
                    stats.entries.push_back(
                        BackupPlanEntry{ std::string(), rel,
                                         szEc ? (ec ? 0 : static_cast<long long>(size))
                                              : static_cast<long long>(staged),
                                         tree });
                }
                return true;
            }
        }
    }
    if (!linkOrCopy(entryPath, dst)) {
        stats.error = "staging copy failed: " + rel;
        return false;
    }
    ++stats.files;
    stats.bytes += ec ? 0 : static_cast<long long>(size);
    stats.entries.push_back(BackupPlanEntry{ std::string(), rel,
                                             ec ? 0 : static_cast<long long>(size), tree });
    return true;
}

bool collectDir(const std::filesystem::path& dir, const std::string& rel,
                const std::filesystem::path& stageRoot, const BackupSelection& sel,
                bool bypassFilter, CollectStats& stats, bool dryRun, const std::string& tree)
{
    std::vector<std::filesystem::directory_entry> entries;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        entries.push_back(*it);
    }
    // 名字排序:同一棵树两次打包给出的进度/顺序稳定(便于比对与排查)。
    std::sort(entries.begin(), entries.end(),
              [](const std::filesystem::directory_entry& a,
                 const std::filesystem::directory_entry& b) {
                  return a.path().filename().wstring() < b.path().filename().wstring();
              });
    for (const auto& entry : entries) {
        std::error_code ec2;
        if (entry.is_symlink(ec2)) {
            continue; // 不跟随链接:避免自指/越界
        }
        const std::string name = wideToUtf8(entry.path().filename().wstring());
        if (name.empty()) {
            continue;
        }
        const std::string childRel = rel.empty() ? name : rel + "/" + name;
        if (cloudInitIsReservedMetadataName(name)
            && (tree == kManifestTreeServerConfig || rel.empty())) {
            ++stats.excluded;
            continue; // A restored recipe/manifest is regenerated from current server facts.
        }
        const bool isDir = entry.is_directory(ec2);
        if (!collectEntry(entry.path(), childRel, isDir, stageRoot, sel, bypassFilter, stats,
                          dryRun, tree)) {
            return false;
        }
    }
    return true;
}

// 解压结果合并进目标目录:只建目录 + 覆盖写文件,**从不删除**目标里的东西。
bool mergeTree(const std::filesystem::path& from, const std::filesystem::path& to,
               std::string& error)
{
    std::error_code ec;
    for (std::filesystem::directory_iterator it(from, ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::filesystem::path src = it->path();
        const std::filesystem::path dst = to / src.filename();
        std::error_code ec2;
        if (it->is_directory(ec2)) {
            std::filesystem::create_directories(dst, ec2);
            if (ec2 && !std::filesystem::is_directory(dst, ec2)) {
                error = "mkdir failed: " + wideToUtf8(dst.wstring());
                return false;
            }
            if (!mergeTree(src, dst, error)) {
                return false;
            }
            continue;
        }
        std::filesystem::create_directories(dst.parent_path(), ec2);
        std::filesystem::copy_file(src, dst,
                                   std::filesystem::copy_options::overwrite_existing, ec2);
        if (ec2) {
            error = "copy failed: " + wideToUtf8(dst.wstring());
            return false;
        }
    }
    return true;
}

} // namespace

std::string cloudBackupTempDir()
{
    return dataPath(kTempRelDir);
}

// 服务端能力:GET /health(**根路径**,SPEC §4.2)→ storage{maxFileBytes,partBytes,maxParts,
// maxBackupBytes,partsSupported,lowSpace}。公开 health 是**白名单**:
// **没有 backend**(裁决 §7-M1:禁止读该字段做后端判断)。
//
// ⚠ 这里**故意不用** cloudApiUrl():那个助手会拼上 "/api/v1" 前缀,而服务端的存活探测
// 注册在**根路径**(ccgsl-cloudsave/internal/api/router.go 的 `a.on(mux, "GET /health", …)`;
// SPEC-API.md:376 明确"未额外注册别名")。本调用点手里的 baseUrl 是**源站基址**
// (cloud::CloudEndpoints::baseUrl,形如 "https://host:port",不含 /api/v1),
// 所以正确表达式是 baseUrl + "/health";写成 cloudApiUrl(baseUrl, "/health") 会得到
// /api/v1/health —— 实测无 token 401、带 token 404 not_found,能力探测必然失败。
CloudStorageCaps fetchCloudStorageCaps(std::string& error)
{
    CloudStorageCaps caps;
    error.clear();
    const std::string baseUrl = resolvedBaseUrl();
    if (baseUrl.empty()) {
        error = "cloud base url not configured";
        return caps;
    }
    const CloudHttpReply r = cloudHttpSend("GET", baseUrl + "/health",
                                          std::vector<CloudHeader>(), std::string(),
                                          std::string(), kRequestTimeoutDefaultMs, nullptr);
    if (!r.transportOk) {
        error = r.error.empty() ? std::string("health unreachable") : r.error;
        return caps;
    }
    if (r.status != 200) {
        error = "health HTTP " + std::to_string(r.status);
        return caps;
    }
    try {
        const json j = json::parse(r.body);
        const json* st = nullptr;
        if (j.is_object() && j.contains("storage") && j["storage"].is_object()) {
            st = &j["storage"];
        } else if (j.is_object()) {
            st = &j; // 兼容:字段直接挂在顶层
        }
        if (st == nullptr) {
            error = "health has no storage object";
            return caps;
        }
        caps.maxFileBytes = jget(*st, "maxFileBytes", 0LL);
        caps.partBytes = jget(*st, "partBytes", 0LL);
        caps.maxParts = jget(*st, "maxParts", 0);
        caps.maxBackupBytes = jget(*st, "maxBackupBytes", 0LL);
        caps.partsSupported = st->contains("partsSupported") && (*st)["partsSupported"].is_boolean()
            ? (*st)["partsSupported"].get<bool>()
            : false;
        caps.lowSpace = st->contains("lowSpace") && (*st)["lowSpace"].is_boolean()
            ? (*st)["lowSpace"].get<bool>()
            : false;
        if (caps.partBytes > 0 && caps.maxParts > 0 && caps.maxBackupBytes == 0) {
            caps.maxBackupBytes = caps.partBytes * static_cast<long long>(caps.maxParts);
        }
        caps.ok = true;
        return caps;
    } catch (const std::exception& e) {
        error = std::string("health parse failed: ") + jsonParseErrorSummary(e);
        return caps;
    }
}

long long cloudServerMaxFileBytes()
{
    std::string error;
    const CloudStorageCaps caps = fetchCloudStorageCaps(error);
    if (!caps.ok) {
        return 0;
    }
    return caps.maxFileBytes > 0 ? caps.maxFileBytes : caps.partBytes;
}

long long cloudVolumeAvailableBytes(const std::string& path)
{
    if (path.empty()) {
        return -1;
    }
    std::error_code ec;
    const auto info = std::filesystem::space(std::filesystem::path(utf8ToWide(path)), ec);
    if (ec) {
        return -1; // **未知**(不是 0):调用方按"未知"处理,不要当"没空间"
    }
    const auto v = static_cast<long long>(info.available);
    return v > 0 ? v : -1;
}

namespace {

// 现场探测硬链接是否可用(CLIENT-PLAN §2.1:跨卷/非 NTFS/权限都会失败,靠猜会低估)。
bool probeHardLink(const std::string& sampleSrc, const std::string& tempDir)
{
    if (sampleSrc.empty() || tempDir.empty()) {
        return false;
    }
    const std::string probe = tempDir + "/.link_probe_" + std::to_string(GetCurrentProcessId());
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(utf8ToWide(tempDir)), ec);
    std::filesystem::remove(std::filesystem::path(utf8ToWide(probe)), ec);
    std::filesystem::create_hard_link(std::filesystem::path(utf8ToWide(sampleSrc)),
                                      std::filesystem::path(utf8ToWide(probe)), ec);
    const bool ok = !ec;
    std::error_code ec2;
    std::filesystem::remove(std::filesystem::path(utf8ToWide(probe)), ec2);
    return ok;
}

bool pathHasNonAscii(const std::string& p)
{
    for (const unsigned char c : p) {
        if (c >= 0x80) {
            return true;
        }
    }
    return false;
}

} // namespace

CloudDiskPrecheck cloudPrecheckBackup(const std::string& serverName, const BackupSelection& sel,
                                      const CloudStorageCaps& caps, long long quotaBytes,
                                      long long usedBytes, bool bypassFilter,
                                      const std::atomic<bool>* cancel)
{
    CloudDiskPrecheck r;
    constexpr long long kMiB = 1024LL * 1024;
    constexpr long long kLocalMinFreeBytes = 256LL * kMiB; // 工程边(非契约值)
    // ---- ① fail-closed:拿不到能力 ⇒ 直接拒绝,连一个上传请求都不发 ----
    if (!caps.ok) {
        r.error = "storage_caps_unavailable: 无法读取服务端容量能力,已中止"
                  "(请检查网络或服务端版本)";
        return r;
    }
    // ---- ② partBytes 缺失但 maxFileBytes>0 ⇒ **合理推断**走 N=1(老服务端)----
    // 这不是 fail-open:上限仍然存在(单对象上限 = maxFileBytes),只是不能分卷;
    // 磁盘预检照跑(磁盘预检与服务端字段**解耦**)。
    long long partBytes = caps.partBytes > 0 ? caps.partBytes : 0;
    int maxParts = caps.maxParts > 0 ? caps.maxParts : 1;
    if (partBytes <= 0) {
        if (caps.maxFileBytes > 0) {
            partBytes = caps.maxFileBytes;
            maxParts = 1;
            r.planOnly = true;
        } else {
            r.error = "storage_caps_unavailable: 服务端未给出任何容量上限"
                      "(partBytes/maxFileBytes 都为空),已中止";
            return r;
        }
    }
    if (!caps.partsSupported && caps.partBytes > 0) {
        maxParts = 1; // 声明不支持分卷:退化为单卷
        r.planOnly = true;
    }
    r.partBytes = partBytes;

    // ---- ③ 规划(顺带得到 S / 最大文件 / 分卷数)----
    const BackupPlan plan = planBackupParts(serverName, sel, partBytes, maxParts, nullptr,
                                            bypassFilter, cancel);
    r.plan = plan;
    if (!plan.ok) {
        r.error = plan.error;
        return r;
    }
    r.rawTotalBytes = plan.totalBytes;
    r.largestFileBytes = plan.largestFile;
    r.targetPartBytes = plan.targetPartBytes;
    r.partCount = plan.partCount;

    // ---- ④ 配额/服务级硬顶(未知则不据此拒绝,服务端 413 兜底)----
    if (caps.maxBackupBytes > 0 && plan.totalBytes > caps.maxBackupBytes) {
        r.error = "backup_too_large: 备份约 " + std::to_string(plan.totalBytes / kMiB)
            + " MB,超过服务级单份上限 " + std::to_string(caps.maxBackupBytes / kMiB)
            + " MB;请取消勾选「依赖库(libraries)/版本(versions)/核心 jar」,"
              "或改用「仅存档」模式后重试。";
        return r;
    }
    if (quotaBytes > 0) {
        const long long free = quotaBytes - (usedBytes > 0 ? usedBytes : 0);
        if (free > 0 && plan.totalBytes > free) {
            r.error = "quota_exceeded: 云端剩余配额 " + std::to_string(free / kMiB)
                + " MB,备份需要 " + std::to_string(plan.totalBytes / kMiB)
                + " MB;请先删除旧备份或升级配额。";
            return r;
        }
    }
    if (caps.lowSpace) {
        r.error = "storage_low_space: 服务端磁盘空间偏低,已中止(请稍后重试或联系管理员)";
        return r;
    }

    // ---- ⑤ 本地磁盘预检(与服务端字段**解耦**)----
    const std::string tempRoot = cloudBackupTempDir();
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(utf8ToWide(tempRoot)), ec);
    r.availableBytes = cloudVolumeAvailableBytes(tempRoot);
    const std::string sample = plan.parts.empty() || plan.parts.front().files.empty()
        ? std::string()
        : plan.parts.front().files.front().srcRoot + "/" + plan.parts.front().files.front().rel;
    r.hardLinkOk = probeHardLink(sample, tempRoot);

    const long long maxPartRaw = std::max(r.targetPartBytes, r.largestFileBytes);
    const long long zPartUp = static_cast<long long>(
        static_cast<double>(maxPartRaw) * 1.01) + kMiB; // zip 上界(工程边)
    const long long stageNeed = r.hardLinkOk ? 0 : maxPartRaw;
    const int zipCopy = pathHasNonAscii(tempRoot) ? 2 : 1; // 非 ASCII 前缀 ⇒ zipDirectoryEx 双写
    const long long safety = std::max(512LL * kMiB, plan.totalBytes / 100);
    r.requiredBytes = stageNeed + static_cast<long long>(zipCopy) * zPartUp + safety
        + kLocalMinFreeBytes;
    if (r.availableBytes <= 0 || r.availableBytes < r.requiredBytes) {
        const long long have = r.availableBytes > 0 ? r.availableBytes : 0;
        const long long shortfall = r.requiredBytes - have;
        r.error = "disk_low_space: 临时目录可用空间不足:需要约 "
            + std::to_string(r.requiredBytes / kMiB) + " MB,当前可用 "
            + std::to_string(have / kMiB) + " MB(还差 " + std::to_string(shortfall / kMiB)
            + " MB)。请清理磁盘后重试。";
        return r;
    }
    r.ok = true;
    return r;
}

// ============================================================================
// ★ 凭据闸门(SPEC §A7 / §B9.4 / §B11 判据 7b+10a-10h):**打包后、上传前**,fail-closed
// ============================================================================
//
// 为什么必须是这个时点(§B9.4 的三条理由,逐条落在本函数的位置上):
//   · 打包**前**:那时还没有字节可查,只能查"打算放什么"(清单)—— 抓不到
//     `rcon.password` 这种"文件进了 staging 才知道"的洞;
//   · 上传**后**:字节已经落在服务端磁盘上(服务端零检查、零脱敏)⇒ 再发现也晚了;
//   · 打包后、上传前:唯一能"发现即中止、一个字节都不出网"的窗口。
// 与本函数的关系:它读的是**打完的 zip**(不是 staging 目录)—— 多卷路径下每一卷
// 也是各自打完就被调一次(core/CCGSLCloudBackupParts.cpp 的 drivePartsUpload),
// 两条路径共用这一份实现(判据 10f:不许两处各写一套)。
//
// **fail-closed 的三个出口都算拦下**:命中 → 拦;读不开/读半失败 → 也拦
// (不能证明干净 = 不放行)。
bool assertNoCredentialsInPackage(const std::string& zipPath,
                                  std::vector<CredentialHit>& hits, std::string& error)
{
    hits.clear();
    error.clear();
    CredentialScanner scanner;
    std::string scanError;
    const bool readOk = scanZipEntries(
        zipPath,
        [&scanner](const std::string& entryName, const char* data, std::size_t len) {
            scanner.beginEntry(entryName);
            if (data != nullptr && len > 0) {
                scanner.feed(data, len);
            }
            scanner.endEntry();
            // **扫完整个包**(不在第一个命中处停):文案要能一次列全"哪几个文件有问题",
            // 否则用户修完第一个又被第二个拦住(第 1 轮构建实测:只报第一个命中时,
            // 自测 B5/B6 拿不到 server.properties 那一条 —— 用户会遇到同一件事)。
            // 命中数到上限就停,避免畸形输入把内存吃满;上限远大于文案会显示的前 5 条。
            return scanner.hits().size() < 20;
        },
        scanError);
    if (!readOk) {
        error = std::string(kCredentialBlockedPrefix)
            + " 无法读取打包结果,已中止上传(fail-closed,不把无法证明干净的包发出去)"
            + (scanError.empty() ? std::string() : (" [" + scanError + "]"));
        return false;
    }
    hits = scanner.hits();
    if (!hits.empty()) {
        error = credentialBlockedMessage(hits);
        CCGSLLogger::instance().warning("cloud backup blocked by credential gate: hits="
                                        + std::to_string(hits.size()) + " first="
                                        + (hits.empty() ? std::string() : hits.front().entry));
        return false;
    }
    return true;
}

BackupPackageResult prepareBackupPackage(const std::string& serverName,
                                        const std::string& displayName,
                                        const BackupSelection& sel, CloudProgress progress,
                                        bool bypassFilter,
                                        const std::atomic<bool>* cancel, long long maxBytes)
{
    BackupPackageResult r;
    try {
        const auto cancelled = [cancel]() { return cancel != nullptr && cancel->load(); };
        if (cancelled()) {
            r.error = "用户取消";
            return r;
        }
        const std::string serverDir = CCGSLServerManager::instance().serverDir(serverName);
        if (!isDirectory(serverDir)) {
            r.error = "server dir not found: " + serverDir;
            return r;
        }

        // SPEC 6:128 的已知缺口:自定义 level-name 由收集阶段补判。
        BackupSelection sel2 = sel;
        applyWorldNameGap(sel2, readLevelName(serverDir));

        // ---- 打包前的体积预检(上限**来自服务端** maxFileBytes)----
        // 只走一遍目录(不落 staging、不读文件内容),超限时给出**可执行建议**,
        // 不让用户等一个几 GB 的包打完才失败。maxBytes<=0(服务端没给)⇒ 不预检。
        if (maxBytes > 0) {
            CollectStats estimate;
            if (collectDir(std::filesystem::path(utf8ToWide(serverDir)), std::string(),
                           std::filesystem::path(), sel2, bypassFilter, estimate, true,
                           kManifestTreeServer)
                && estimate.bytes > maxBytes) {
                r.error = tooLargeMessage(estimate.bytes, maxBytes);
                r.fileCount = estimate.files;
                r.sizeBytes = estimate.bytes;
                CCGSLLogger::instance().warning("cloud backup refused: estimated bytes="
                                                + std::to_string(estimate.bytes) + " limit="
                                                + std::to_string(maxBytes));
                return r;
            }
        }

        const std::string tempRoot = cloudBackupTempDir();
        const std::string stageDir = tempRoot + "/stage_"
            + sanitizeForPath(serverName, 40) + "_"
            + std::to_string(static_cast<unsigned long>(GetCurrentProcessId()));
        ScopedRemoval stageGuard(stageDir);
        removePath(stageDir);
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(utf8ToWide(stageDir)), ec);
        if (!isDirectory(stageDir)) {
            r.error = "cannot create staging dir";
            return r;
        }

        CollectStats stats;
        notify(progress, "collect", 0, "server=" + serverName);
        if (!collectDir(std::filesystem::path(utf8ToWide(serverDir)), std::string(),
                        std::filesystem::path(utf8ToWide(stageDir)), sel2, bypassFilter, stats,
                        false, kManifestTreeServer)) {
            r.error = stats.error.empty() ? "collect failed" : stats.error;
            return r;
        }
        // 第二棵树:serverconfig/<name>/(与仓库其它地方同形的相对路径)。
        {
            std::string cfgRel = serverManagerDetail::serverConfigFilePath(serverName, "");
            while (!cfgRel.empty() && (cfgRel.back() == '/' || cfgRel.back() == '\\')) {
                cfgRel.pop_back();
            }
            if (isDirectory(cfgRel)) {
                BackupSelection configSelection = sel2;
                configSelection.cloudUploadMode = CloudUploadMode::Custom;
                if (!collectDir(std::filesystem::path(utf8ToWide(cfgRel)), cfgRel,
                                std::filesystem::path(utf8ToWide(stageDir)), configSelection, bypassFilter,
                                stats, false, kManifestTreeServerConfig)) {
                    r.error = stats.error.empty() ? "collect failed (serverconfig)" : stats.error;
                    return r;
                }
            }
        }
        r.fileCount = stats.files;
        r.excludedCount = stats.excluded;
        r.redactedCount = stats.redacted;
        r.redactNotes = stats.notes;
        if (stats.redacted > 0) {
            // 用户可见:这份包**不是**原样副本 —— 有哪些项被剥离了(不含凭据原文)。
            notify(progress, "redact", 100,
                   "redacted=" + std::to_string(stats.redacted));
        }
        notify(progress, "collect", 100,
               "files=" + std::to_string(stats.files) + " bytes=" + std::to_string(stats.bytes)
                   + " excluded=" + std::to_string(stats.excluded));

        std::filesystem::create_directories(std::filesystem::path(utf8ToWide(tempRoot)), ec);
        const std::string zipName = sanitizeForPath(displayName, 40) + "_" + nowStamp() + ".zip";
        const std::string zipPath = tempRoot + "/" + zipName;
        notify(progress, "pack", 0, zipName);
        // ---- ★ P3:包内清单(单卷路径)----
        // 与多卷路径**同一份**输入(cloudManifestInputs)+ 同一份构建器;纪律同样三条:
        // ① 不带墙钟(确定性:同一输入两次打包逐字节相同 —— 单卷路径的
        //    sizeBytes/sha256 直接是服务端契约值);② 与目录内容合并进同一次排序;
        // ③ 出包前先跑凭据形状审计(命中即拒绝打包,不许把令牌放进包)。
        std::vector<ZipExtraEntry> extraEntries;
        {
            ManifestBuildInput mi = cloudManifestInputs(serverName, sel);
            mi.effective = sel2; // 本次生效的那一份(含 level-name 缺口补判)
            mi.partIndex = 1;
            mi.partCount = 1;
            mi.excludedCount = stats.excluded;
            for (const BackupPlanEntry& e : stats.entries) {
                ManifestEntryInput me;
                me.path = e.rel;
                me.size = e.size;
                me.tree = e.tree;
                mi.entries.push_back(me);
            }
            const auto init = cloudInitInputs(serverName, sel);
            std::string captureError;
            if (sel.cloudUploadMode == CloudUploadMode::Smart
                && !validateSmartCloudInitCapture(init, captureError)) {
                r.error = captureError.empty()
                    ? "运行环境信息不足，请补充核心和 Java 版本，或改用全量上传。" : captureError;
                return r;
            }
            const std::string initJson = buildCloudInitJson(init);
            if (initJson.empty()) { r.error = "无法生成初始化清单"; return r; }
            mi.entries.push_back(ManifestEntryInput{ kCloudInitEntryName,
                static_cast<long long>(initJson.size()), kManifestTreeServer });
            extraEntries.push_back(ZipExtraEntry{ kCloudInitEntryName, initJson });
            const std::string manifestText = buildBackupManifestJson(mi);
            const ManifestSecurityAudit audit = auditManifestForSecrets(manifestText);
            if (!audit.ok) {
                r.error = "包内清单命中凭据形状,已拒绝打包(不许把令牌放进包):"
                    + (audit.violations.empty() ? std::string("(未知)")
                                                : audit.violations.front());
                return r;
            }
            ZipExtraEntry ex;
            ex.name = kBackupManifestEntryName;
            ex.bytes = manifestText;
            extraEntries.push_back(ex);
        }
        const bool zipped = zipDirectoryEx(
            stageDir, zipPath,
            [&progress](double percent, const std::string& currentFile) {
                notify(progress, "pack", static_cast<int>(percent), currentFile);
            },
            extraEntries);
        if (!zipped) {
            r.error = "zip failed";
            removePath(zipPath);
            return r;
        }
        std::error_code sizeEc;
        const auto size = std::filesystem::file_size(std::filesystem::path(utf8ToWide(zipPath)),
                                                     sizeEc);
        if (sizeEc || size == 0) {
            r.error = "zip file missing";
            removePath(zipPath);
            return r;
        }
        // ---- ★★ 门禁:打包后、上传前(SPEC §B9.4;判据 10a 是这条的门禁)----
        // 命中 / 读不开 ⇒ **删掉刚打好的 zip** 并返回可执行错误;调用方
        // (runBackup / drivePartsUpload)在 r.ok==false 时直接返回 ⇒ **一个上传请求都不发**。
        // 位置在算 sha256 **之前**:命中时那份摘要本来就没有用武之地,而整包 sha256
        // 对 GB 级备份是一趟全读 —— 不该在"注定要删"的包上花这趟 IO。
        {
            std::vector<CredentialHit> gateHits;
            std::string gateError;
            if (!assertNoCredentialsInPackage(zipPath, gateHits, gateError)) {
                r.error = gateError;
                removePath(zipPath);
                r.sizeBytes = 0;
                CCGSLLogger::instance().warning(
                    "cloud backup aborted before upload (credential gate) server=" + serverName);
                return r;
            }
        }
        notify(progress, "hash", 0, "sha256+md5");
        // **一趟遍历**同时算两个摘要(SPEC 14.1:md5 = 123pan 的 etag;sha256 = 我们的
        // 完整性契约)。zip 可能有几 GB,读两遍是纯浪费。
        const FileDigests digests = fileSha256AndMd5(zipPath);
        if (digests.sha256.empty()) {
            r.error = "sha256 failed";
            removePath(zipPath);
            return r;
        }
        r.zipPath = zipPath;
        r.sha256 = digests.sha256;
        r.md5 = digests.md5;
        r.sizeBytes = static_cast<long long>(size);
        r.ok = true;
        return r;
    } catch (const winrt::hresult_error& e) {
        r.error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        r.error = e.what();
    } catch (...) {
        r.error = "未知异常";
    }
    return r;
}

bool runBackup(const std::string& serverName, const std::string& displayName,
               const BackupSelection& sel, CloudProgress progress, std::string& error,
               const std::atomic<bool>* cancel)
{
    error.clear();
    try {
        // ---- ① 能力(fail-closed):拿不到 /health 的容量字段 ⇒ 中止,一个上传请求都不发
        std::string capsError;
        const CloudStorageCaps caps = fetchCloudStorageCaps(capsError);
        if (!caps.ok) {
            error = "storage_caps_unavailable: 无法读取服务端容量能力,已中止"
                    "(请检查网络或服务端版本)";
            if (!capsError.empty()) {
                error += " [" + capsError + "]";
            }
            return false;
        }
        // ---- ② 配额(尽力:拿不到不据此拒绝,服务端 413 兜底)----
        long long quotaBytes = 0;
        long long usedBytes = 0;
        {
            const auto me = fetchMe(resolvedToken());
            if (me.ok) {
                quotaBytes = me.quotaBytes;
                usedBytes = me.usedBytes;
            }
        }
        // ---- ③ 预检(本地磁盘 + 计划;本地磁盘判定与服务端字段**解耦**)----
        const CloudDiskPrecheck pre = cloudPrecheckBackup(serverName, sel, caps, quotaBytes,
                                                          usedBytes, false, cancel);
        if (!pre.ok) {
            error = pre.error;
            return false;
        }
        // ---- ④ N>1 走分卷路径;N==1 完全走旧路径(POST /backups 不传 parts)----
        if (pre.partCount > 1) {
            return runBackupParts(serverName, displayName, sel, pre, progress, error, cancel);
        }
        BackupPackageResult pkg = prepareBackupPackage(serverName, displayName, sel, progress,
                                                      false, cancel, pre.partBytes);
        // 临时 zip 无论成败都要删(失败路径也删 —— RAII)。
        ScopedRemoval zipGuard(pkg.zipPath);
        if (!pkg.ok) {
            error = pkg.error;
            return false;
        }
        // md5 已在打包阶段与 sha256 一趟算完(pkg.md5)⇒ 这里不再读第二遍文件;
        // 冻结签名的 uploadBackupFile 没有 md5 参数 ⇒ 用带摘要的入口。
        // (localdisk 后端允许缺省 md5;pan123 必填 —— 我们都带上,服务端按后端取用。)
        const UploadResult up = uploadBackupFileWithDigests(pkg.zipPath, serverName, displayName,
                                                           pkg.sha256, pkg.md5, progress, cancel);
        if (!up.ok) {
            error = up.error;
            return false;
        }
        // 校验:客户端侧能验的是"服务端确认收到的字节数 == 包大小";
        // 整包 sha256 由服务端 complete 校验(409 ⇒ up.ok=false,见 uploadBackupFile)。
        if (up.uploadedBytes != pkg.sizeBytes) {
            error = "uploaded bytes mismatch: got " + std::to_string(up.uploadedBytes) + " want "
                + std::to_string(pkg.sizeBytes);
            return false;
        }
        CloudBackupRecord rec;
        rec.id = up.id;
        rec.name = displayName;
        rec.server = serverName;
        rec.state = "ready";
        rec.createdAt = isoNowUtc();
        rec.sizeBytes = pkg.sizeBytes;
        rec.sha256 = pkg.sha256;
        CloudBackupStore::instance().upsertLocal(rec);
        notify(progress, "done", 100, "id=" + cloudShortId(up.id) + " bytes="
                                          + std::to_string(pkg.sizeBytes));
        CCGSLLogger::instance().info("cloud backup ok server=" + serverName + " id="
                                     + cloudShortId(up.id) + " bytes="
                                     + std::to_string(pkg.sizeBytes));
        return true;
    } catch (const winrt::hresult_error& e) {
        error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = "未知异常";
    }
    return false;
}

namespace {

// 把"已解压好的一个目录"合并进目标(逐卷恢复时每卷调用一次)。
// 语义**不变**:只建目录 + 覆盖写,从不删除目标里的东西;
// `serverconfig/<name>/...` 落到目标服务器的配置目录。整段是从 restoreBackup
// **逐字搬出来**的(没有语义改写),只是加了函数外壳以便逐卷复用。
// ===== P6:恢复侧"三层补齐"的落地(每服务器配置**绝不整份覆盖**)=================
//
// 为什么必须在这里拦:mergeUnpackedDir 原来的行为是"合并只覆盖写" —— 包里的
// serverconfig/<name>/CCGSLServerConfig.json 会把本地那份**整份替换**掉。
// P6 的白名单让包内那份只带**可携带键**(机器相关路径根本不进包),整份覆盖就会把
// 本机的 java_path / external_dir / 其它本机键**静默删掉**。所以:
//   第 1 层(自动补齐):只有"包内键 + 本机既有事实"能确定的项才写;
//   第 0 层(保持默认):本机已有可用值 ⇒ **一个字都不改**;
//   第 2 层(用户重映射):需要用户决定的项 ⇒ **不写**,并把启动前清单交给调用方
//                        (用户能在恢复流程的消息里看到;不含凭据)。
// 另外:本地独有的键(package 里没有)**一律保留**;包内出现的非白名单键**拒绝落地**。

// 从 json 里按 "a.b" / "a" 形状的键路径**取值**(取不到 ⇒ null)。
json restoreKeyPathValue(const json& source, const std::string& keyPath)
{
    // 不用 jget:**它的回退值类型必须是可转换的标量**(这里要的是"原样取一个 json")。
    const std::size_t dot = keyPath.find('.');
    if (dot == std::string::npos) {
        if (!source.is_object() || !source.contains(keyPath)) {
            return json();
        }
        return source[keyPath];
    }
    const std::string head = keyPath.substr(0, dot);
    const std::string tail = keyPath.substr(dot + 1);
    if (!source.is_object() || !source.contains(head) || !source[head].is_object()
        || !source[head].contains(tail)) {
        return json();
    }
    return source[head][tail];
}

// 值**按原类型**写(json,不是字符串):min_memory/max_memory 这类数字被写成字符串的话,
// 读取方(jget<int>)会静默退回默认值 —— 那是最难查的一类坏结果。
bool setRestoreKeyPath(json& target, const std::string& keyPath, const json& value)
{
    const std::size_t dot = keyPath.find('.');
    if (dot == std::string::npos) {
        target[keyPath] = value;
        return true;
    }
    const std::string head = keyPath.substr(0, dot);
    const std::string tail = keyPath.substr(dot + 1);
    if (head != "extra_data" || tail.find('.') != std::string::npos) {
        return false; // 三层计划只用两层键路径;不认识就**不写**(宁缺勿猜)
    }
    if (!target[head].is_object()) {
        target[head] = json::object();
    }
    target[head][tail] = value;
    return true;
}

// 本机配置里这一项现在是什么(进审计的"原值";数组/对象取 dump)。
std::string restoreLocalValueText(const json& local, const std::string& keyPath)
{
    const json v = restoreKeyPathValue(local, keyPath);
    if (v.is_null()) {
        return std::string();
    }
    if (v.is_string()) {
        return v.get<std::string>();
    }
    return v.dump();
}

// 把包内那份(白名单投影)按三层合并进本机配置。notices 出参 = 用户可见的审计/清单。
bool mergePerServerConfigEntry(const std::filesystem::path& from, const std::filesystem::path& to,
                               const std::string& targetServerName, std::string& error,
                               std::vector<std::string>& notices)
{
    const std::string packagedText = readFile(wideToUtf8(from.wstring()));
    if (packagedText.empty()) {
        return true; // 空文件:不覆盖本机(保持默认)
    }
    const ccgsl::json packaged = json::parse(packagedText, nullptr, false);
    if (packaged.is_discarded() || !packaged.is_object()) {
        // 读不出来 ⇒ 保底仍按旧行为落地(用户至少能拿到一份包内原文),但**响亮**。
        notices.push_back("包内每服务器配置读不出来(非法 JSON):已按原文覆盖落地");
        std::error_code ec;
        std::filesystem::copy_file(from, to, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            error = "copy failed: " + wideToUtf8(to.wstring());
            return false;
        }
        return true;
    }
    const std::string localText = readFile(wideToUtf8(to.wstring()));
    ccgsl::json local = json::object();
    if (!localText.empty()) {
        const ccgsl::json parsed = json::parse(localText, nullptr, false);
        if (parsed.is_object()) {
            local = parsed;
        } else {
            notices.push_back("本机那份配置读不出来(非法 JSON):本次**不覆盖**它;"
                              "合并只写包内可携带键");
        }
    }
    ccgsl::cloud::LocalFacts facts;
    std::error_code dirEc;
    facts.serverDirExists = std::filesystem::is_directory(
        std::filesystem::path(utf8ToWide(CCGSLServerManager::instance().serverDir(targetServerName))),
        dirEc);
    const ccgsl::json localExtra = (local.contains("extra_data") && local["extra_data"].is_object())
        ? local["extra_data"]
        : ccgsl::json::object();
    facts.localJavaPath = jget(local, "java_path", std::string());
    facts.localExternalDir = jget(localExtra, "external_dir", std::string());
    facts.localServerId = jget(localExtra, "server_id", std::string());
    facts.localServerName = jget(local, "name", targetServerName);
    facts.localHasBackupContent = localExtra.contains(kBackupContentKey);
    if (!facts.serverConfigDirExists) {
        facts.serverConfigDirExists = std::filesystem::is_directory(to.parent_path(), dirEc);
    }
    // 本机现有值(进审计的"原值"):三层分派关心的那 16 个键逐个读一遍。
    for (const char* key : { "name", "server_type", "core_file_name", "min_memory", "max_memory",
                             "memory_unit", "jvm_arg", "output_decoding", "input_encoding", "icon",
                             "extra_data.backup_content", "extra_data.server_id", "java_path",
                             "extra_data.external_dir", "extra_data.server_names",
                             "extra_data.stop_command" }) {
        const std::string text = restoreLocalValueText(local, key);
        if (!text.empty()) {
            facts.localValues.emplace_back(key, text);
        }
    }
    if (!facts.localJavaPath.empty() && fileExists(facts.localJavaPath)) {
        facts.existingPaths.push_back(facts.localJavaPath);
    }
    if (!facts.localExternalDir.empty() && isDirectory(facts.localExternalDir)) {
        facts.existingPaths.push_back(facts.localExternalDir);
    }
    // 包内若带了机器相关值(旧包/别人的包),只有**本机真的存在**时才算"既有事实"。
    const std::string pkgJava = jget(packaged, "java_path", std::string());
    if (!pkgJava.empty() && fileExists(pkgJava)) {
        facts.existingPaths.push_back(pkgJava);
    }
    const std::string pkgExt = jget(
        (packaged.contains("extra_data") && packaged["extra_data"].is_object())
            ? packaged["extra_data"]
            : ccgsl::json::object(),
        "external_dir", std::string());
    if (!pkgExt.empty() && isDirectory(pkgExt)) {
        facts.existingPaths.push_back(pkgExt);
    }
    // 本机检测到的 JDK:**故意不喂**。哪个 JDK 版本配这台服务器是用户/机器决定的事,
    // 猜错会让服务器起不来 ⇒ java_path 在没有本机可用值时走**第 2 层**(清单可见)。
    const ccgsl::cloud::RestorePlan plan = ccgsl::cloud::planCcgslConfigRestore(packaged, facts);
    ccgsl::json merged = local; // ★ 从本机那份开始(本地独有的键一律保留)
    for (const ccgsl::cloud::RestoreItemPlan& item : plan.items) {
        if (item.layer != ccgsl::cloud::RestoreLayer::AutoFill) {
            continue; // 第 0 层:不动;第 2 层:不写(见下面的清单)
        }
        const ccgsl::json v = restoreKeyPathValue(packaged, item.keyPath);
        if (v.is_null()) {
            continue;
        }
        if (!setRestoreKeyPath(merged, item.keyPath, v)) {
            continue;
        }
    }
    for (const std::string& line : plan.auditLines) {
        notices.push_back("配置合并(第 1 层):" + line); // 补齐了什么/依据/原值
    }
    for (const std::string& line : plan.checklistLines) {
        notices.push_back("配置合并(第 2 层,需要你确认):" + line);
    }
    for (const std::string& line : plan.rejectedKeys) {
        notices.push_back("配置合并(拒绝落地):" + line);
    }
    std::error_code ec;
    std::filesystem::create_directories(to.parent_path(), ec);
    if (!writeFile(wideToUtf8(to.wstring()), merged.dump(2))) {
        error = "config merge write failed: " + wideToUtf8(to.wstring());
        return false;
    }
    return true;
}

// 把"每服务器配置树"里的一项落到 serverconfig/<目标名>/(源名那一段整段换掉)。
// 规则**不在**这里:一律问 ccgsl::cloud::planRestoreLanding()(纯逻辑 ⇒ 判据能在
// macOS 上直接跑红/绿)。这一层只负责"照着判定落地 + 目录递归 + 配置本体走三层合并"。
bool landPerServerConfigTree(const std::filesystem::path& src, const std::string& unpackRel,
                             const std::string& targetServerName, std::string& error,
                             std::vector<std::string>* notices)
{
    const ccgsl::cloud::RestoreLandingPlan plan = ccgsl::cloud::planRestoreLanding(unpackRel);
    if (plan.area != ccgsl::cloud::RestoreLandingPlan::Area::PerServerConfigDir) {
        error = "per-server config landing plan mismatch: " + unpackRel;
        return false;
    }
    std::error_code ec;
    if (std::filesystem::is_directory(src, ec)) {
        if (!plan.rel.empty()) {
            const std::filesystem::path dir(utf8ToWide(
                serverManagerDetail::serverConfigFilePath(targetServerName, plan.rel)));
            std::filesystem::create_directories(dir, ec);
            if (ec && !std::filesystem::is_directory(dir, ec)) {
                error = "mkdir failed: " + wideToUtf8(dir.wstring());
                return false;
            }
        }
        for (std::filesystem::directory_iterator it(src, ec), end; !ec && it != end;
             it.increment(ec)) {
            const std::string child = wideToUtf8(it->path().filename().wstring());
            if (!landPerServerConfigTree(it->path(), unpackRel + "/" + child, targetServerName, error,
                                         notices)) {
                return false;
            }
        }
        return true;
    }
    const std::filesystem::path dst(utf8ToWide(
        serverManagerDetail::serverConfigFilePath(targetServerName, plan.rel)));
    std::filesystem::create_directories(dst.parent_path(), ec);
    // ★ P6:每服务器配置**按三层合并**,绝不整份覆盖(见上面的说明)。
    //   这条分支曾经**永远走不到**(判的是外层目录名 "serverconfig" 而不是本文件名),
    //   于是第 1 层的"自动补齐"一次都没落盘,而可见记录照旧写"已补齐"。
    if (plan.perServerConfigBody) {
        std::vector<std::string> local;
        if (!mergePerServerConfigEntry(src, dst, targetServerName, error, local)) {
            return false;
        }
        if (notices != nullptr) {
            for (const std::string& n : local) {
                notices->push_back(n);
            }
        }
        return true;
    }
    std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        error = "copy failed: " + unpackRel;
        return false;
    }
    return true;
}

bool mergeUnpackedDir(const std::string& unpackDir, const std::string& targetServerName,
                      const std::string& targetDir,
                      std::string& error, long long& restored,
                      std::vector<std::string>* configNotices = nullptr)
{
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(utf8ToWide(targetDir)), ec);
    const std::filesystem::path unpackRoot(utf8ToWide(unpackDir));
    const std::filesystem::path targetRoot(utf8ToWide(targetDir));

    // serverconfig/<name>/... 属于"CCGSL 每服务器配置",落到目标服务器的配置目录;
    // 其余条目落进目标服务器目录。合并只覆盖写,不删除(失败不破坏现有目录)。
    // ★ "落到哪里"的判定**只有一处**:ccgsl::cloud::planRestoreLanding()(纯逻辑,
    //   见 core/CCGSLRestoreFlow.{h,cpp} §十)。为什么不能按路径字面落地:
    //   同一棵 serverconfig 树在**两条打包路**上写出两种形状 ——
    //     单卷:serverconfig/<源名>/CCGSLServerConfig.json(带前缀)
    //     多卷:CCGSLServerConfig.json(只有末段)
    //   按字面落地 ⇒ 多卷那份配置落进**服务器目录**(用户文件夹是 CCGSL 的零写入区),
    //   单卷那份被套成 serverconfig/<新名>/<源名>/…(应用读的是 serverconfig/<新名>/…)——
    //   两种都让"第 1 层自动补齐"一个字节都没写进本机配置,而可见记录照旧按计划
    //   写出"已补齐 ⇒ 原值不变",文案与落盘打架(run11 疑点:extra_data 仍是 {})。
    // (restored 是**出参**,由调用方持有,这里不得再定义 —— 曾经这么错过一次:C2082)
    for (std::filesystem::directory_iterator it(unpackRoot, ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::filesystem::path entry = it->path();
        const std::string name = wideToUtf8(entry.filename().wstring());
        if (cloudInitIsReservedMetadataName(name)) continue;
        std::error_code ec2;
        const bool entryIsDir = it->is_directory(ec2);
        const ccgsl::cloud::RestoreLandingPlan rootPlan = ccgsl::cloud::planRestoreLanding(name);
        if (!entryIsDir
            && rootPlan.area == ccgsl::cloud::RestoreLandingPlan::Area::PerServerConfigDir) {
            // 多卷形状:每服务器配置本体就在解压根的顶层 ⇒ 三层合并进配置目录。
            if (!landPerServerConfigTree(entry, name, targetServerName, error, configNotices)) {
                return false;
            }
            ++restored;
            continue;
        }
        if (name == kServerConfigKey && entryIsDir) {
            for (std::filesystem::directory_iterator sub(entry, ec2), subEnd; !ec2 && sub != subEnd;
                 sub.increment(ec2)) {
                const std::string subName = wideToUtf8(sub->path().filename().wstring());
                if (!landPerServerConfigTree(sub->path(),
                                             std::string(kServerConfigKey) + "/" + subName,
                                             targetServerName, error, configNotices)) {
                    return false;
                }
                ++restored;
            }
            continue;
        }
        if (entryIsDir) {
            const std::filesystem::path dst = targetRoot / entry.filename();
            std::filesystem::create_directories(dst, ec2);
            if (!mergeTree(entry, dst, error)) {
                return false;
            }
            ++restored;
            continue;
        }
        std::filesystem::copy_file(entry, targetRoot / entry.filename(),
                                   std::filesystem::copy_options::overwrite_existing, ec2);
        if (ec2) {
            error = "copy failed: " + wideToUtf8(entry.filename().wstring());
            return false;
        }
        ++restored;
    }
    return true;
}

} // namespace


// ============================================================================
// P4:恢复流程(七步)—— 两阶段落地
//   SPEC §B10.4 七步 + §B12.3 的两个可观察阶段(下载后校验、下载后确认)。
//   状态机的每一步、两条硬约束的每一道闸门都在**真实执行路径**上(不是注释):
//     enterRestoreStep(...) 是唯一的推进入口,返回 false 就直接中止。
// ============================================================================

namespace {

ServerInstanceReadLease acquireExistingRestoreTarget(const RestorePreview& preview, std::string& error)
{
    auto& manager = CCGSLServerManager::instance();
    auto lease = preview.targetInstance
        ? manager.acquireServerInstance(preview.targetServerName, preview.targetInstance)
        : manager.acquireUnregisteredServerDirectory(preview.targetServerName);
    if (!lease || preview.targetDirectory.empty()
        || manager.serverDir(preview.targetServerName) != preview.targetDirectory
        || !isDirectory(preview.targetDirectory)) {
        error = "目标服务器正忙、已更换或目录不可用，请重新选择备份和恢复目标。";
        return {};
    }
    return lease;
}

// 服务端 detail 里的分卷(与旧 restoreBackup 里的匿名结构同形)。
struct RestoreRemotePart {
    int index = 0;
    long long sizeBytes = 0;
    std::string sha256;
    std::string state;
};

// 读 /backups/<id> 的分卷表(升序)。error 非空 = 失败。
bool fetchRestoreRemoteParts(const std::string& backupId, const std::atomic<bool>* cancel,
                             std::vector<RestoreRemotePart>& parts, long long& wholeSize,
                             std::string& wholeSha, std::string& error)
{
    const std::string baseUrl = resolvedBaseUrl();
    const std::string token = resolvedToken();
    if (baseUrl.empty() || token.empty()) {
        error = baseUrl.empty() ? "cloud base url not configured" : "not logged in";
        return false;
    }
    const CloudHttpReply g = cloudHttpSend("GET", cloudApiUrl(baseUrl, "/backups/" + backupId),
                                           cloudJsonHeaders(token), std::string(), std::string(),
                                           kRequestTimeoutDefaultMs, cancel);
    if (!g.transportOk) {
        error = "detail failed: " + g.error;
        return false;
    }
    if (g.status != 200) {
        error = cloudHttpErrorText(g);
        return false;
    }
    try {
        const json j = json::parse(g.body);
        wholeSize = jget(j, "sizeBytes", 0LL);
        wholeSha = jget(j, "sha256", std::string());
        if (j.is_object() && j.contains("parts") && j["parts"].is_array()) {
            for (const auto& p : j["parts"]) {
                RestoreRemotePart rp;
                rp.index = jget(p, "index", 0);
                rp.sizeBytes = jget(p, "sizeBytes", 0LL);
                rp.sha256 = jget(p, "sha256", std::string());
                rp.state = jget(p, "state", std::string());
                if (rp.index > 0) {
                    parts.push_back(rp);
                }
            }
        }
    } catch (const std::exception& e) {
        error = std::string("detail parse failed: ") + jsonParseErrorSummary(e);
        return false;
    }
    std::sort(parts.begin(), parts.end(),
              [](const RestoreRemotePart& a, const RestoreRemotePart& b) { return a.index < b.index; });
    return true;
}

// 目标服务器目录里已有的**相对路径**清单(分类报告要判"同名覆盖 / 新增 / 只留不删")。
// 只列条数上限内的文件:大服几十万文件时不该为了"报告"把 UI 拖住。
std::vector<std::string> collectTargetRelativePaths(const std::string& root, long long& count)
{
    std::vector<std::string> out;
    count = 0;
    std::error_code ec;
    const std::filesystem::path base(utf8ToWide(root));
    if (!std::filesystem::is_directory(base, ec)) {
        return out;
    }
    constexpr long long kReportEntryCap = 50000;
    for (std::filesystem::recursive_directory_iterator it(base, ec), end; !ec && it != end;
         it.increment(ec)) {
        std::error_code ec2;
        const std::filesystem::path rel = std::filesystem::relative(it->path(), base, ec2);
        if (ec2) {
            continue;
        }
        std::string p = wideToUtf8(rel.wstring());
        std::replace(p.begin(), p.end(), '\\', '/');
        if (it->is_directory(ec2)) {
            p += "/";
        }
        out.push_back(p);
        ++count;
        if (count >= kReportEntryCap) {
            break;
        }
    }
    return out;
}

// "备份内容:world, mods, config, server.jar" —— 从生效的选择投影出人读一句话。
std::string restoreSelectionSummary(const BackupSelection& sel)
{
    std::vector<std::string> on;
    if (sel.includeWorlds) {
        on.push_back("world");
    }
    if (sel.includeMods) {
        on.push_back("mods");
    }
    if (sel.includePlugins) {
        on.push_back("plugins");
    }
    if (sel.includeConfig) {
        on.push_back("config");
    }
    if (sel.includeCoreJar) {
        on.push_back("server.jar");
    }
    if (sel.includeLibraries) {
        on.push_back("libraries/");
    }
    if (sel.includeVersions) {
        on.push_back("versions/");
    }
    if (sel.includeRunningData) {
        on.push_back("运行数据");
    }
    std::string s = "备份内容:";
    if (on.empty()) {
        s += "(空)";
    }
    for (std::size_t i = 0; i < on.size(); ++i) {
        s += (i == 0 ? " " : ", ") + on[i];
    }
    if (!sel.extraIncludes.empty()) {
        s += " + 额外包含 " + std::to_string(sel.extraIncludes.size()) + " 项";
    }
    return s;
}

} // namespace

bool prepareRestore(const std::string& backupId, const std::string& targetServerName,
                    bool targetIsNewServer, CloudProgress progress,
                    const std::atomic<bool>* cancel, RestorePreview& out, std::string& error)
{
    error.clear();
    out = RestorePreview{};
    out.backupId = backupId;
    out.targetServerName = targetServerName;
    out.targetIsNewServer = targetIsNewServer;
    try {
        if (!cloudSafeId(backupId)) {
            error = "invalid backup id";
            return false;
        }
        if (targetServerName.empty()) {
            error = "目标服务器名为空";
            return false;
        }
        // ---- 步骤 1:定名。新服务器的名字**必须**过 CCGSLServerManager::validate
        //      (它覆盖空名/OS 冲突名/非法字符;serverDir 是字符串拼接,validate 是唯一防线)。
        if (targetIsNewServer) {
            // ★ 只校验**名字**:validate() 校验的是整张"新建服务器表单"
            //   (还要 java_path/内存/核心),拿只有 name 的 json 去调它必然报一堆跟本次
            //   恢复无关的错(实测:被 "Java 检查: 出错，缺失" 挡在门外)。
            const std::string verr =
                CCGSLServerManager::instance().validateServerName(targetServerName);
            if (!verr.empty()) {
                error = "服务器名不合法:" + verr;
                return false;
            }
        } else {
            auto& manager = CCGSLServerManager::instance();
            out.targetInstance = manager.serverInstanceToken(targetServerName);
            out.targetDirectory = manager.serverDir(targetServerName);
            if (!acquireExistingRestoreTarget(out, error)) return false;
        }
        // ---- 步骤 2 的前半 + §B12.3 步骤 3:下载全部分卷 + 逐卷 sha 校验
        RestoreRunState st;
        st.targetIsNewServer = targetIsNewServer;
        st.nameValidated = true; // 上面那一段就是步骤 1(判据 6-a 的入口)
        const RestoreStepDecision d1 = enterRestoreStep(st, RestoreStep::DownloadAndVerify);
        if (!d1.ok) {
            error = d1.reason;
            return false;
        }
        std::vector<RestoreRemotePart> remote;
        long long wholeSize = 0;
        std::string wholeSha;
        if (!fetchRestoreRemoteParts(backupId, cancel, remote, wholeSize, wholeSha, error)) {
            return false;
        }
        const std::string tempRoot = cloudBackupTempDir();
        // 会话目录**故意不挂 ScopedRemoval**:阶段二要复用它,取消由 discardPreparedRestore
        // 负责清(用户取消 ⇒ 不应用 + 清临时物,§B12.3 步骤 5)。
        const std::string sessionDir = tempRoot + "/restore_" + backupId;
        removePath(sessionDir); // 上一轮残留(同 id 重试)
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(utf8ToWide(sessionDir)), ec);
        cloudWriteOwnerMarker(sessionDir); // 崩溃后由启动清理兜住(§2.2)
        out.sessionDir = sessionDir;

        // 槽位 → 服务端卷号(清单里的 part_index 是**服务端卷号**,不是数组下标;
        // 不许拿 i+1 猜 —— 卷号必须来自 detail)。
        std::vector<int> slotIndex;
        if (remote.size() > 1) {
            for (const RestoreRemotePart& rp : remote) {
                if (cancel != nullptr && cancel->load()) {
                    error = "用户取消";
                    removePath(sessionDir);
                    return false;
                }
                const std::string zipPath = sessionDir + "/part_" + std::to_string(rp.index) + ".zip";
                notify(progress, "download", 0,
                       "part=" + std::to_string(rp.index) + "/" + std::to_string(remote.size()));
                std::string derr;
                if (!downloadBackupPart(backupId, rp.index, zipPath, rp.sizeBytes, rp.sha256, progress,
                                        derr, cancel, static_cast<int>(remote.size()))) {
                    error = "part " + std::to_string(rp.index) + " download failed: " + derr;
                    removePath(sessionDir);
                    return false; // 目标目录 untouched
                }
                out.zipPaths.push_back(zipPath);
                slotIndex.push_back(rp.index);
            }
            out.parts = static_cast<int>(remote.size());
        } else {
            const std::string zipPath = sessionDir + "/payload.zip";
            notify(progress, "download", 0, "id=" + cloudShortId(backupId));
            if (!downloadBackupFile(backupId, zipPath, progress, error, cancel)) {
                removePath(sessionDir);
                return false; // 目标目录一个字节都没动
            }
            CloudBackupRecord rec;
            if (CloudBackupStore::instance().find(backupId, rec) && !rec.sha256.empty()) {
                const std::string actual = fileSha256Hex(zipPath);
                if (actual != rec.sha256) {
                    error = "sha256 mismatch against local history";
                    removePath(sessionDir);
                    return false;
                }
            }
            out.zipPaths.push_back(zipPath);
            slotIndex.push_back(1);
            out.parts = 1;
        }

        // ---- §B12.3 步骤 4:读包内清单 + **逐条校验**(条数/大小/part_index+part_count/
        //      内容可用性)。核对不通过 ⇒ **响亮失败,不落地**(目标目录仍然零改动)。
        const RestoreStepDecision d2 = enterRestoreStep(st, RestoreStep::ReadManifest);
        if (!d2.ok) {
            error = d2.reason;
            removePath(sessionDir);
            return false;
        }
        notify(progress, "manifest", 0, "verify");
        std::vector<RestorePartInput> partInputs;
        std::map<int, std::map<std::string, long long>> sizesByPart;
        struct RecipeEntry { std::size_t slot; std::string name; long long bytes; };
        std::vector<RecipeEntry> recipeEntries;
        for (std::size_t i = 0; i < out.zipPaths.size(); ++i) {
            RestorePartInput pi;
            pi.downloadedIndex = slotIndex[i];
            const std::vector<ZipEntryInfo> infos = listZipEntriesEx(out.zipPaths[i]);
            for (const ZipEntryInfo& e : infos) pi.zipEntryNames.push_back(e.name);
            if (!preflightArchiveEntryNames(pi.zipEntryNames).ok) {
                error = "归档条目名称重复";
                removePath(sessionDir);
                return false;
            }
            for (const ZipEntryInfo& e : infos) {
                if (isCloudInitEntryName(e.name)) {
                    recipeEntries.push_back({i, e.name, e.sizeBytes});
                    // Count physical ZIP entries before any set/map can collapse
                    // duplicate names, including case aliases and other volumes.
                    if (recipeEntries.size() > 1) {
                        error = "初始化清单重复";
                        removePath(sessionDir);
                        return false;
                    }
                }
                sizesByPart[pi.downloadedIndex][e.name] = e.sizeBytes;
            }
            const std::string mtext = readZipEntry(out.zipPaths[i], kBackupManifestEntryName);
            pi.manifest = parseBackupManifest(mtext);
            partInputs.push_back(std::move(pi));
        }
        RestorePackageVerification v = verifyRestorePackage(
            partInputs, [&sizesByPart](int idx, const std::string& path) -> long long {
                const auto pit = sizesByPart.find(idx);
                if (pit == sizesByPart.end()) {
                    return -1;
                }
                const auto eit = pit->second.find(path);
                return eit == pit->second.end() ? -1 : eit->second;
            });
        out.verification = v;
        for (const std::string& p : v.problems) {
            out.problems.push_back(p);
        }
        if (!v.ok) {
            error = "包内清单核对失败:" + v.error;
            CCGSLLogger::instance().warning("cloud restore manifest check failed id="
                                            + cloudShortId(backupId) + " err=" + v.error
                                            + " problems=" + std::to_string(v.problems.size()));
            removePath(sessionDir);
            return false;
        }
        st.manifestVerified = true;
        // The recipe is optional for old backups. Unknown versions never execute anything.
        // Data may still be restored, with a short request to select its environment manually.
        for (const auto& recipe : recipeEntries) {
            const auto& entries = partInputs[recipe.slot].manifest.entries;
            const auto registered = std::count_if(entries.begin(), entries.end(), [&](const auto& entry) {
                return entry.path == recipe.name && entry.size == recipe.bytes;
            });
            if (registered != 1) {
                error = "初始化清单登记不一致";
                removePath(sessionDir);
                return false;
            }
            if (recipe.bytes <= 0 || recipe.bytes > static_cast<long long>(kCloudInitMaxBytes)) {
                out.cloudInitError = "初始化清单为空或过大";
                out.problems.push_back("初始化信息不可用，请手动选择核心和Java版本");
                continue;
            }
            const std::string text = readZipEntry(out.zipPaths[recipe.slot], recipe.name);
            if (!parseCloudInitJson(text, out.cloudInit, out.cloudInitError))
                out.problems.push_back("初始化信息不可用，请手动选择核心和Java版本");
        }

        // Confirm that the slow download did not outlive its target. The lease
        // protects local preview reads and is released before user confirmation.
        ServerInstanceReadLease previewLease;
        if (!targetIsNewServer) {
            previewLease = acquireExistingRestoreTarget(out, error);
            if (!previewLease) return false;
        } else {
            out.targetDirectory = CCGSLServerManager::instance().serverDir(targetServerName);
        }

        // ---- 归属(§B12.6 / P8):server_id 优先;名字冲突/身份不一致 ⇒ 需要用户决定。
        {
            const json localCfg = CCGSLServerManager::instance().readServerConfig(targetServerName);
            const std::string localId = jget(
                (localCfg.contains("extra_data") && localCfg["extra_data"].is_object())
                    ? localCfg["extra_data"]
                    : json::object(),
                "server_id", std::string());
            const std::string localName = targetIsNewServer
                ? std::string()
                : jget(localCfg, "name", targetServerName);
            const std::vector<std::string> formerNames = readFormerServerNames(localCfg);
            const BackupManifest& mf0 = partInputs.front().manifest;
            if (targetIsNewServer) {
                // ★ 新建服务器(空设备/恢复为新服务器):本机还没有这台服务器的身份可比。
                //   用户已经**显式选择**了"恢复为新服务器" ⇒ 身份不是"不可判",不必再问一遍;
                //   但仍要查"本机别的服务器有没有占用同一个 server_id"(真冲突要问)。
                std::vector<std::pair<std::string, std::string>> localIds;
                const json all = CCGSLServerManager::instance().serverList();
                if (all.is_array()) {
                    for (const auto& e : all) {
                        if (!e.is_object()) {
                            continue;
                        }
                        const std::string n = jget(e, "name", std::string());
                        if (n == targetServerName) {
                            continue;
                        }
                        const json ex = (e.contains("extra_data") && e["extra_data"].is_object())
                            ? e["extra_data"]
                            : json::object();
                        localIds.emplace_back(n, jget(ex, "server_id", std::string()));
                    }
                }
                const NewServerIdentity ident = decideNewServerIdentity(
                    mf0.serverId, mf0.serverIdRegistered, localIds);
                out.attribution.kind = BackupAttributionKind::SameServer;
                out.attribution.sameServer = !ident.needsUserDecision;
                out.attribution.needsUserDecision = ident.needsUserDecision;
                out.attribution.identitySource = ident.adoptPackagedId ? "server_id" : "none";
                out.attribution.reason = ident.reason;
                out.attributionLine = backupAttributionText(out.attribution, mf0.serverName,
                                                            targetServerName);
            } else {
                out.attribution = attributeBackupToServer(mf0.serverId, mf0.serverIdRegistered,
                                                          mf0.serverName, localId, localName,
                                                          formerNames, targetServerName);
                out.attributionLine = backupAttributionText(out.attribution, mf0.serverName,
                                                            targetServerName);
            }
        }

        // ---- 全卷条目并集(分类报告与预览用它;清单已经核对过,以清单为准)。
        for (const RestorePartInput& pi : partInputs) {
            for (const ManifestEntry& e : pi.manifest.entries) {
                if (cloudInitIsReservedMetadataName(e.path)) continue;
                out.packageEntryPaths.push_back(e.path);
                ++out.entries;
                out.entriesBytes += e.size;
            }
        }
        out.selectionSummary = restoreSelectionSummary(partInputs.front().manifest.effective);
        std::string provisionPlanError;
        const bool canPrepareEnvironment = out.cloudInit.present
            && canProvisionCloudRestore(out.cloudInit, provisionPlanError);
        out.smartRestoreAvailable = canPrepareEnvironment;
        out.smartRestoreUnavailableReason = canPrepareEnvironment ? std::string()
            : !out.cloudInitError.empty() ? out.cloudInitError
            : !provisionPlanError.empty() ? provisionPlanError
            : "缺少 CCGSL-CLOUD-INIT.json，请选择手动配置。";

        // ---- 冲突/缺失分类(§P4:每类都要说出来)+ 缺失核心文件的响亮报告
        RestoreTargetFacts tf;
        const std::string& targetDir = out.targetDirectory;
        tf.targetDirExists = isDirectory(targetDir);
        long long localCount = 0;
        tf.existingPaths = collectTargetRelativePaths(targetDir, localCount);
        out.localExistingFiles = localCount;
        const std::string coreName = out.cloudInit.present && !out.cloudInit.coreFileName.empty()
            ? out.cloudInit.coreFileName
            : jget(CCGSLServerManager::instance().readServerConfig(targetServerName),
                   "core_file_name", std::string("server.jar"));
        out.classification = classifyRestorePayload(out.packageEntryPaths, tf, coreName);
        out.handoff = buildCoreFileHandoff(out.classification.missingCoreFiles, coreName);

        // ---- 三层预演(第 0/1/2 层 + 拒绝落地):第 2 层直接做成**可交互清单**。
        {
            const std::string localCfgText = readFile(
                wideToUtf8(std::filesystem::path(utf8ToWide(
                    serverManagerDetail::serverConfigFilePath(targetServerName, "")))));
            LocalFacts facts;
            facts.serverDirExists = tf.targetDirExists;
            facts.serverConfigDirExists = tf.targetDirExists;
            RestorePlan plan; // 默认空计划(= 没有需要用户决定/自动补齐的项)
            if (!localCfgText.empty()) {
                const json localCfg = json::parse(localCfgText, nullptr, false);
                if (localCfg.is_object()) {
                    facts.localServerName = jget(localCfg, "name", std::string());
                    const json localExtra = (localCfg.contains("extra_data")
                                             && localCfg["extra_data"].is_object())
                        ? localCfg["extra_data"]
                        : json::object();
                    facts.localJavaPath = jget(localCfg, "java_path", std::string());
                    facts.localExternalDir = jget(localExtra, "external_dir", std::string());
                    facts.localServerId = jget(localExtra, "server_id", std::string());
                    facts.localHasBackupContent = localExtra.contains(kBackupContentKey);
                    for (const char* key : { "name", "server_type", "core_file_name", "min_memory",
                                             "max_memory", "memory_unit", "jvm_arg",
                                             "output_decoding", "input_encoding", "icon",
                                             "extra_data.backup_content", "extra_data.server_id",
                                             "java_path", "extra_data.external_dir",
                                             "extra_data.server_names",
                                             "extra_data.stop_command" }) {
                        const std::string text = restoreLocalValueText(localCfg, key);
                        if (!text.empty()) {
                            facts.localValues.emplace_back(key, text);
                        }
                    }
                    if (!facts.localJavaPath.empty() && fileExists(facts.localJavaPath)) {
                        facts.existingPaths.push_back(facts.localJavaPath);
                    }
                    if (!facts.localExternalDir.empty() && isDirectory(facts.localExternalDir)) {
                        facts.existingPaths.push_back(facts.localExternalDir);
                    }
                }
            }
            // 包内那份每服务器配置(白名单投影):第 0/1/2 层判定吃的就是它。
            json packaged = json::object();
            for (const RestorePartInput& pi : partInputs) {
                for (const std::string& name : pi.zipEntryNames) {
                    if (name.find(kServerConfigKey) != 0) {
                        continue;
                    }
                    const std::string text = readZipEntry(out.zipPaths[pi.downloadedIndex - 1], name);
                    const json parsed = json::parse(text, nullptr, false);
                    if (parsed.is_object()) {
                        packaged = parsed;
                    }
                }
                if (!packaged.empty()) {
                    break;
                }
            }
            plan = planCcgslConfigRestore(packaged, facts);
            out.layerAuditLines = plan.auditLines;
            out.layerChecklistLines = plan.checklistLines;
            out.rejectedLines = plan.rejectedKeys;
            out.checklist = buildRestoreChecklist(
                plan, canPrepareEnvironment ? std::vector<std::string>{}
                                           : out.classification.missingCoreFiles, coreName);
            if (canPrepareEnvironment) {
                out.checklist.items.erase(std::remove_if(out.checklist.items.begin(), out.checklist.items.end(),
                    [](const ChecklistItem& item) { return item.keyPath == "java_path"; }), out.checklist.items.end());
            }
            // 归属也需要用户决定(名字冲突 / 身份不可判)⇒ 作为清单里的第一项出现,
            // 绝不允许静默选择(§P8)。
            if (out.attribution.needsUserDecision) {
                ChecklistItem it;
                it.keyPath = "__attribution__";
                it.packagedValue = partInputs.front().manifest.serverName;
                it.question = out.attribution.reason;
                it.blocksLaunch = true;
                it.blockReason = "这份备份是不是本机这台服务器还没确认";
                out.checklist.items.insert(out.checklist.items.begin(), it);
            }
        }

        // ---- §B12.3 步骤 5 的"将要恢复什么"(预览版;人读、不含凭据)
        {
            std::string t;
            t += "服务器:「" + partInputs.front().manifest.serverName + "」";
            t += out.targetIsNewServer ? "(将新建为本机服务器「" + targetServerName + "」)"
                                       : "(恢复到本机服务器「" + targetServerName + "」)";
            t += "\n" + out.attributionLine;
            t += "\n文件:" + std::to_string(out.entries) + " 个 / "
                + std::to_string(out.entriesBytes / (1024 * 1024)) + " MB,共 "
                + std::to_string(out.parts) + " 卷(已逐卷校验)";
            t += "\n" + out.selectionSummary;
            t += "\n将写入:" + targetDir;
            t += "\n" + restoreClassificationReportText(out.classification, targetServerName);
            if (out.cloudInit.present) {
                for (const auto& line : cloudProvisionPreview(out.cloudInit)) t += "\n" + line;
            } else if (out.handoff.needed) {
                t += "\n⚠ " + out.handoff.headline;
                t += "\n" + out.handoff.nextStep;
            }
            if (!out.layerAuditLines.empty()) {
                t += "\n将自动补齐的环境项(第 1 层 " + std::to_string(out.layerAuditLines.size())
                    + " 项,逐项留痕):";
                for (const std::string& l : out.layerAuditLines) {
                    t += "\n  · " + l;
                }
            }
            if (!out.checklist.items.empty()) {
                t += "\n需要你确认的项(第 2 层 " + std::to_string(out.checklist.items.size())
                    + " 项,可逐项确认/改写):";
                for (const ChecklistItem& it : out.checklist.items) {
                    t += "\n  · " + it.keyPath + ":" + it.question;
                }
            }
            if (!out.rejectedLines.empty()) {
                t += "\n包内出现的非白名单键(将**拒绝落地** " + std::to_string(out.rejectedLines.size())
                    + " 项)";
            }
            t += "\n";
            t += restoreVisibilityNotice();
            t += "\n范围说明:「恢复完直接启动」已实测成立的范围**仅限同一台机器 / 同一服务器目录**;"
                 "跨设备**未验证**。";
            out.previewText = t;
        }
        out.ok = true;
        return true;
    } catch (const winrt::hresult_error& e) {
        error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = "未知异常";
    }
    return false;
}

void discardPreparedRestore(const RestorePreview& preview)
{
    if (!preview.sessionDir.empty()) {
        removePath(preview.sessionDir);
    }
}

bool applyPreparedRestore(const RestorePreview& preview,
                          const ccgsl::cloud::RestoreChecklist& checklist,
                          CloudProgress progress, const std::atomic<bool>* cancel,
                          RestoreOutcome& out, std::string& error)
{
    return applyPreparedRestore(preview, checklist, RestoreEnvironmentMode::Manual,
                                progress, cancel, out, error);
}

bool applyPreparedRestore(const RestorePreview& preview,
                          const ccgsl::cloud::RestoreChecklist& checklist,
                          RestoreEnvironmentMode environmentMode,
                          CloudProgress progress, const std::atomic<bool>* cancel,
                          RestoreOutcome& out, std::string& error)
{
    error.clear();
    out = RestoreOutcome{};
    out.targetServerName = preview.targetServerName;
    out.targetWasNewServer = preview.targetIsNewServer;
    out.parts = preview.parts;
    out.attributionLine = preview.attributionLine;
    out.environmentMode = environmentMode;
    try {
        if (!preview.ok) {
            error = "准备阶段未完成:不许直接应用(preview.ok=false)";
            return false;
        }
        if (environmentMode != RestoreEnvironmentMode::Manual
            && environmentMode != RestoreEnvironmentMode::Smart) {
            error = out.error = "请选择智能恢复或手动配置。";
            return false;
        }
        if (cancel && cancel->load()) {
            error = out.error = "已取消恢复，服务器数据未更改。";
            return false;
        }
        if (environmentMode == RestoreEnvironmentMode::Smart
            && !canProvisionCloudRestore(preview.cloudInit, error)) {
            if (error.empty()) error = "初始化清单不可用，请选择手动配置。";
            out.error = error;
            return false;
        }
        CCGSLServerManager& mgr = CCGSLServerManager::instance();
        const std::string name = preview.targetServerName;
        ServerInstanceReadLease targetLease;
        if (!preview.targetIsNewServer) {
            targetLease = acquireExistingRestoreTarget(preview, error);
            if (!targetLease) { out.error = error; return false; }
        }
        const auto saveEnvironmentChoice = [&]() {
            const auto current = mgr.readServerConfigEx(name);
            if (!current.allowWriteBack || !current.cfg.is_object()) {
                error = "无法保存恢复方式，请检查服务器配置。"; return false;
            }
            json cfg = current.cfg;
            if (cfg.contains("extra_data") && !cfg["extra_data"].is_object()) {
                error = "服务器配置格式异常，恢复已停止。"; return false;
            }
            if (!cfg.contains("extra_data")) cfg["extra_data"] = json::object();
            cfg["extra_data"][kCloudRestoreEnvironmentModeKey] =
                environmentMode == RestoreEnvironmentMode::Smart ? "smart" : "manual";
            if (environmentMode == RestoreEnvironmentMode::Manual)
                cfg["extra_data"][kCloudEnvironmentPendingKey] = false;
            if (!mgr.writeServerConfig(name, cfg)) {
                error = "无法保存恢复方式，请稍后重试。"; return false;
            }
            return true;
        };
        RestoreRunState st;
        st.targetIsNewServer = preview.targetIsNewServer;
        st.nameValidated = true;
        st.manifestVerified = true;
        st.step = RestoreStep::ConfirmBeforeApply;
        // §B12.3 步骤 5 的确认由 UI 做成弹窗;走到这里就是"用户已确认"。
        st.userConfirmed = true;

        // ---- 步骤 3(★ 硬约束 2 的闸门 + ★ 硬约束 1 的顺序):**先登记成功 → 再落地**。
        const RestoreStepDecision dReg = enterRestoreStep(st, RestoreStep::RegisterTargetServer);
        if (!dReg.ok) {
            error = dReg.reason;
            return false;
        }
        const bool existedBefore = mgr.serverExists(name);
        if (preview.targetIsNewServer) {
            // §B11 判据 9n(负控制):本机已有同名 ⇒ **不许静默覆盖**。
            // 入口(UI)必须已经让用户改名或改选;这里 fail-closed 再挡一次。
            if (existedBefore) {
                error = "本机已存在同名服务器「" + name
                    + "」:不许静默覆盖。请改名,或改成恢复到这台已有服务器。";
                return false;
            }
            json input = json::object();
            input["name"] = name;
            // corePath 传空 ⇒ 跳过核心复制(步骤 3 的推荐做法;核心文件由包内落地或走交接)。
            // acceptEula=false ⇒ 不写 eula.txt(包里有就由恢复带入)。
            const std::string cerr = mgr.createServer(input, std::string(), false);
            st.createServerAttempted = true;
            if (!cerr.empty()) {
                // ★ 硬约束 1:createServer 失败必须**中止**(此时目录是干净的,
                //   而且它的 rollback 会 remove_all(serverDir) —— 绝不能在这之前把数据恢复进去)。
                error = "登记新服务器失败(已中止,未落地任何文件):" + cerr;
                return false;
            }
            st.createServerOk = true;
            st.createdByThisCall = true;
        } else {
            st.createServerOk = true; // 不适用:目标是既有服务器
            st.createdByThisCall = false;
        }
        {
            // 既有目标:存在的口径 = 在服务器列表里 **或** 目录已在盘上(老入口允许
            // 恢复到用户自己建好的目录;这条不收紧)。新服务器则由 createServer 保证。
            std::error_code dirEc;
            const bool dirExists = std::filesystem::is_directory(
                std::filesystem::path(utf8ToWide(mgr.serverDir(name))), dirEc);
            st.targetExists = mgr.serverExists(name) || dirExists;
            st.registeredExplicitly = st.targetExists;
        }
        {
            // 显式登记的两个**文件级**证据(§B11 判据 9j)
            const json list = mgr.serverList();
            bool inList = false;
            if (list.is_array()) {
                for (const auto& e : list) {
                    if (e.is_object() && jget(e, "name", std::string()) == name) {
                        inList = true;
                        break;
                    }
                }
            }
            st.targetInServerListAfterRestore = inList;
            st.serverConfigFileWritten = fileExists(
                serverManagerDetail::serverConfigFilePath(name, ""));
        }
        out.createServerOk = st.createServerOk;
        out.createdByThisCall = st.createdByThisCall;
        out.targetRegisteredExplicitly = st.registeredExplicitly;
        if (!saveEnvironmentChoice()) { out.error = error; return false; }

        // ---- ★ 两条硬约束的判定结果落到结果结构里(判据/日志读它,不是读注释)
        {
            const HardConstraintResult h1 = checkHardConstraint1Order(st);
            const HardConstraintResult h2 = checkHardConstraint2ExplicitRegistration(st);
            out.orderConstraint = h1.ok ? std::string("OK:") + h1.specRef
                                        : "VIOLATION:" + h1.violation;
            out.registrationConstraint = h2.ok ? std::string("OK:") + h2.specRef
                                               : "VIOLATION:" + h2.violation;
            CCGSLLogger::instance().info("cloud restore hardconstraints server=" + name
                                         + " h1=" + out.orderConstraint
                                         + " h2=" + out.registrationConstraint);
        }

        // ---- 步骤 4:逐卷解压 → 逐卷合并且立刻删该卷(峰值不累积)
        const RestoreStepDecision dApply = enterRestoreStep(st, RestoreStep::ApplyFiles);
        if (!dApply.ok) {
            error = dApply.reason;
            return false;
        }
        st.applyStarted = true;
        out.applyStarted = true;
        long long restored = 0;
        for (std::size_t i = 0; i < preview.zipPaths.size(); ++i) {
            if (cancel != nullptr && cancel->load()) {
                // 应用中途取消:中止后续卷,**不回滚已落地的文件**(硬约束 1 的反面)。
                st.restoreFailedAfterApplyStarted = true;
                error = "用户取消(已落地的文件保留,不回滚)";
                break;
            }
            const std::string unpackDir = preview.sessionDir + "/unpacked_" + std::to_string(i + 1);
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(utf8ToWide(unpackDir)), ec);
            notify(progress, "extract", 0,
                   "part=" + std::to_string(i + 1) + "/" + std::to_string(preview.zipPaths.size()));
            const ZipExtractResult unzip = extractZip(preview.zipPaths[i], unpackDir,
                                                      /*liftSingleSubdir=*/false);
            if (!unzip.ok) {
                st.restoreFailedAfterApplyStarted = true;
                error = unzip.error.empty() ? "unzip failed" : unzip.error;
                break;
            }
            std::vector<std::string> configNotices;
            const auto targetDir = preview.targetIsNewServer ? mgr.serverDir(name) : preview.targetDirectory;
            if (!preview.targetIsNewServer && !isDirectory(targetDir)) {
                st.restoreFailedAfterApplyStarted = true;
                error = "已确认的恢复目录不再可用，请检查后重试。";
                break;
            }
            if (!mergeUnpackedDir(unpackDir, name, targetDir, error, restored, &configNotices)) {
                st.restoreFailedAfterApplyStarted = true;
                break;
            }
            for (const std::string& n : configNotices) {
                notify(progress, "config", 100, n);
                CCGSLLogger::instance().info("cloud restore config: " + n);
                out.auditLines.push_back(n);
            }
            removePath(preview.zipPaths[i]);              // 解完一卷立刻删该卷 zip
            removePath(unpackDir);                        // 解压产物也立刻删
        }
        if (!error.empty()) {
            // ★ 9k:失败/取消**不删**服务器目录 —— 已恢复的文件仍在。
            RollbackSafetyFacts rs;
            rs.createServerBeforeRestore = st.createServerAttempted ? st.createServerOk : true;
            rs.applyStarted = st.applyStarted;
            rs.restoreFailedAfterApply = st.restoreFailedAfterApplyStarted;
            rs.serverDirRemovedAfterApply = st.applyRolledBackServerDir; // 恒 false
            const HardConstraintResult r = checkRecoveredFilesSurviveRestoreFailure(rs);
            out.rollbackSafety = r.ok ? std::string("OK:") + r.specRef
                                      : "VIOLATION:" + r.violation;
            out.entries = restored;
            out.filesApplied = restored > 0;
            return false;
        }
        st.filesApplied = true;
        out.filesApplied = true;
        out.entries = restored;

        // ---- 步骤 5:应用配置(第 0/1/2 层)。第 1 层已在 mergeUnpackedDir 里写;
        //      第 2 层是**用户在确认界面里逐项确认/改写**的那一份值。
        const RestoreStepDecision dCfg = enterRestoreStep(st, RestoreStep::ApplyConfig);
        if (!dCfg.ok) {
            error = dCfg.reason;
            return false;
        }
        if (environmentMode == RestoreEnvironmentMode::Smart && !preview.cloudInit.runtime.empty()) {
            // Observed launch settings can override portable UI values (-Xmx).
            // They are Smart defaults; explicit checklist choices still win last.
            const auto loaded = mgr.readServerConfigEx(name);
            if (!loaded.allowWriteBack || !loaded.cfg.is_object()) {
                error = out.error = "无法应用备份运行配置，请检查服务器配置。";
                return false;
            }
            json cfg = loaded.cfg;
            if (!applyCloudInitRuntimeDefaults(preview.cloudInit.runtime, cfg, true, error)) {
                out.error = error;
                return false;
            }
            if (!mgr.writeServerConfig(name, cfg)) {
                error = out.error = "无法保存备份运行配置，请稍后重试。";
                return false;
            }
            out.auditLines.push_back("已按清单恢复内存和编码设置；用户确认的修改优先。");
        }
        const std::vector<std::pair<std::string, std::string>> writes = checklistWrites(checklist);
        if (!writes.empty()) {
            json cfg = mgr.readServerConfig(name);
            if (!cfg.is_object()) {
                cfg = json::object();
            }
            bool any = false;
            for (const auto& kv : writes) {
                if (kv.first == "__attribution__") {
                    continue; // 归属那一条不是配置项(它只记录"用户确认过身份")
                }
                json v = json::parse(kv.second, nullptr, false);
                if (v.is_discarded()) {
                    v = json(kv.second); // 不是 JSON 就按字符串写(与用户输入一致)
                }
                if (setRestoreKeyPath(cfg, kv.first, v)) {
                    any = true;
                    out.auditLines.push_back("用户确认(第 2 层):" + kv.first + " = " + kv.second);
                }
            }
            if (any && !mgr.writeServerConfig(name, cfg)) {
                error = "写回用户确认的配置失败(serverconfig/" + name + ")";
                return false;
            }
        }
        for (const ChecklistItem& it : checklist.items) {
            if (!it.decided) {
                out.checklistLines.push_back(it.keyPath + ":" + it.question + "(未决定)");
            } else if (it.keyPath != "__attribution__") {
                out.checklistLines.push_back("已确认 " + it.keyPath + " = " + it.chosenValue);
            }
        }
        st.configApplied = true;
        out.configApplied = true;
        if (!saveEnvironmentChoice()) { out.error = error; return false; }
        if (preview.cloudInit.present) {
            out.cloudInit = preview.cloudInit;
            const std::string initText = buildCloudInitJson(preview.cloudInit);
            if (!writeFile(serverManagerDetail::serverConfigFilePath(name, kCloudInitEntryName), initText))
                out.auditLines.push_back("初始化信息未能保存，重试时请重新选择云备份");
        }
        bool smartEnvironmentSucceeded = environmentMode != RestoreEnvironmentMode::Smart;
        if (environmentMode == RestoreEnvironmentMode::Smart) {
            CloudProvisionResult provision;
            std::string provisionError;
            bool prepared = false;
            try {
                prepared = provisionCloudRestore(name, preview.cloudInit, progress, cancel, provision,
                    provisionError, preview.targetIsNewServer ? std::string() : preview.targetDirectory);
            } catch (...) {
                provision.attempted = true;
                provision.ready = false;
                provision.summary = "存档已恢复，环境补齐失败，请重试";
                provision.missing.push_back("环境补齐失败");
            }
            out.environmentAttempted = provision.attempted;
            out.environmentReady = prepared && provision.ready;
            out.environmentCanceled = provision.canceled;
            smartEnvironmentSucceeded = out.environmentReady;
            out.environmentSummary = out.environmentReady ? "存档已恢复，运行环境已准备好。"
                : !provisionError.empty() ? provisionError : provision.summary;
            out.environmentMissing = provision.missing;
            if (out.environmentSummary.empty())
                out.environmentSummary = "环境补齐未完成，请重试。";
            if (!out.environmentReady) {
                if (out.environmentMissing.empty()) out.environmentMissing.push_back(out.environmentSummary);
                error = out.error = "存档已恢复，环境补齐未完成：" + out.environmentSummary;
            }
            out.auditLines.push_back(out.environmentSummary);
        } else {
            out.environmentSummary = "存档已恢复，请手动配置核心、Java 和启动命令。";
            out.auditLines.push_back(out.environmentSummary);
        }

        // ---- 步骤 6/7:启动前置校验(与 startServer 同源)+ 可见记录
        enterRestoreStep(st, RestoreStep::Report);
        {
            // 登记**完成之后**再核一次(§B10.4 硬约束 2 的"恢复完成后")
            const json cfg = mgr.readServerConfig(name);
            PreStartFacts f;
            // ⚠ core_file_name 可能是**存在的空串**(createServer 只给了名字)——
            //   jget 的默认值只在键缺失时生效 ⇒ 空串会原样传下去,而
            //   fileExists(srvDir + "/") 对目录是真 ⇒ 会把"核心文件不存在"误判成"在"。
            //   实测踩到:--dev-cloudrestore 的启动前置校验少了那条断言。
            f.coreFileName = jget(cfg, "core_file_name", std::string());
            if (f.coreFileName.empty()) {
                f.coreFileName = "server.jar";
            }
            const std::string srvDir = preview.targetIsNewServer ? mgr.serverDir(name) : preview.targetDirectory;
            f.coreFileExists = fileExists(srvDir + "/" + f.coreFileName);
            f.javaPath = jget(cfg, "java_path", std::string());
            f.javaExists = !f.javaPath.empty() && fileExists(f.javaPath);
            f.eulaAccepted = toLower(readFile(srvDir + "/eula.txt")).find("eula=true")
                != std::string::npos;
            f.needsEula = true;
            const PreStartCheck ps = restorePreStartCheck(f);
            out.preStartOk = ps.ok;
            out.preStartMissing = ps.missing;
            out.preStartSummary = ps.summary;
            out.coreFileMissing = out.environmentReady ? std::vector<std::string>{}
                : preview.classification.missingCoreFiles;
            if (!out.environmentReady && preview.handoff.needed) {
                out.coreFileHandoff = preview.handoff.headline + "\n" + preview.handoff.nextStep;
            }
            out.rejectedLines = preview.rejectedLines;
            for (const std::string& l : preview.layerAuditLines) {
                out.auditLines.push_back(l);
            }
            RestoreRunSummary s;
            s.ok = smartEnvironmentSucceeded;
            s.targetServerName = name;
            s.targetWasNewServer = preview.targetIsNewServer;
            s.entries = restored;
            s.parts = preview.parts;
            s.attributionLine = preview.attributionLine;
            s.auditLines = out.auditLines;
            s.checklistLines = out.checklistLines;
            s.rejectedLines = out.rejectedLines;
            s.coreFileLines = out.coreFileMissing;
            s.problems = preview.problems;
            s.needsUserChecklist = !out.checklistLines.empty();
            s.coreFileHandoffNeeded = !out.environmentReady && preview.handoff.needed;
            out.visibleRecord = restoreVisibleRecordText(s);
        }
        enterRestoreStep(st, RestoreStep::PreStartCheckAndLaunch);
        RollbackSafetyFacts rs;
        rs.createServerBeforeRestore = st.createServerAttempted ? st.createServerOk : true;
        rs.applyStarted = true;
        rs.restoreFailedAfterApply = false;
        rs.serverDirRemovedAfterApply = false;
        const HardConstraintResult r = checkRecoveredFilesSurviveRestoreFailure(rs);
        out.rollbackSafety = r.ok ? std::string("OK:") + r.specRef : "VIOLATION:" + r.violation;

        notify(progress, "done", 100,
               "server=" + name + " entries=" + std::to_string(restored)
                   + " parts=" + std::to_string(preview.parts));
        CCGSLLogger::instance().info(std::string(smartEnvironmentSucceeded ? "cloud restore ok id=" : "cloud restore data applied; environment pending id=") + cloudShortId(preview.backupId)
                                     + " server=" + name + " parts="
                                     + std::to_string(preview.parts) + " entries="
                                     + std::to_string(restored));
        removePath(preview.sessionDir); // 成功:会话目录收干净
        out.ok = smartEnvironmentSucceeded;
        return smartEnvironmentSucceeded;
    } catch (const winrt::hresult_error& e) {
        error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = "未知异常";
    }
    return false;
}

bool restoreBackup(const std::string& backupId, const std::string& targetServerName,
                   CloudProgress progress, std::string& error,
                   const std::atomic<bool>* cancel)
{
    // 旧签名 = 两阶段的薄包装(既有调用点不破)。
    // 没有交互界面 ⇒ 第 2 层清单**全部按建议值**;没有建议值的项(缺核心文件那类)
    // 只标记"已处理",真话交给 visibleRecord 与 coreFileHandoff(它本来就该是报告 + 交接,
    // 不是恢复的拦路虎)。
    RestorePreview pv;
    if (!prepareRestore(backupId, targetServerName, /*targetIsNewServer=*/false, progress, cancel,
                        pv, error)) {
        return false;
    }
    RestoreChecklist cl = pv.checklist;
    for (ChecklistItem& it : cl.items) {
        it.decided = true;
        it.accepted = true;
        if (it.chosenValue.empty()) {
            it.chosenValue = it.suggestedValue;
        }
    }
    RestoreOutcome oc;
    return applyPreparedRestore(pv, cl, progress, cancel, oc, error);
}

} // namespace cloud
} // namespace ccgsl
