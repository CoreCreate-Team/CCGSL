/*
 * CCGSL - CoreCreateGameServerLauncher
 * 包内清单的实现(SPEC P3)。字段语义、确定性与凭据纪律见头文件。
 */
#include "CCGSLBackupManifest.h"

#include "CCGSLConfigWhitelist.h" // scanJsonForSecrets(凭据形状:**唯一一份实现**)
#include "CCGSLCloudInit.h" // Shared ASCII case-folding for archive metadata aliases.

#include <algorithm>
#include <set>
#include <utility>

namespace ccgsl {
namespace cloud {

namespace {

std::string entryTreeOrDefault(const std::string& tree)
{
    return tree.empty() ? std::string(kManifestTreeServer) : tree;
}

std::string archiveEntryKey(std::string path)
{
    // ZIPs may use either separator; on Windows these name the same file.
    // The shared metadata fold deliberately covers ASCII, not Unicode casing.
    std::replace(path.begin(), path.end(), '\\', '/');
    while (!path.empty() && path.back() == '/') path.pop_back();
    return cloudInitFoldAscii(std::move(path));
}

} // namespace

std::string buildBackupManifestJson(const ManifestBuildInput& in)
{
    ccgsl::json root = ccgsl::json::object();
    root["manifest_version"] = kBackupManifestVersion;
    root["manifest_kind"] = kBackupManifestKind;
    root["server_name"] = in.serverName;
    root["server_id"] = in.serverId;
    // 没登记就**说出来**:恢复路径据此知道"包内归属只能靠名字",而不是"id 是空的"。
    root["server_id_registered"] = !in.serverId.empty();
    root["part_index"] = in.partIndex;
    root["part_count"] = in.partCount;
    root["excluded_count"] = in.excludedCount;

    switch (in.source) {
    case SelectionSource::BackupContent:
        root["selection_source"] = "backup_content";
        break;
    case SelectionSource::LegacyAutoSelection:
        root["selection_source"] = "legacy_auto_sel";
        break;
    default:
        root["selection_source"] = "contract_defaults";
        break;
    }

    // 本次生效的选择(真正喂给 decideEntry 的那一份):include/exclude + 8 开关快照。
    root["selection"] = backupSelectionToJson(in.effective);
    // 该服务器的 backup_content 原文投影(**含 switches 若存在**)。
    if (in.content.present) {
        root["content"] = backupContentToJson(in.content);
    }

    // 条目:按 path 稳定排序 ⇒ 与文件系统枚举顺序无关(确定性)。
    std::vector<ManifestEntryInput> sorted = in.entries;
    std::sort(sorted.begin(), sorted.end(),
              [](const ManifestEntryInput& a, const ManifestEntryInput& b) {
                  if (a.path != b.path) {
                      return a.path < b.path;
                  }
                  return a.tree < b.tree;
              });
    ccgsl::json arr = ccgsl::json::array();
    long long bytes = 0;
    for (const ManifestEntryInput& e : sorted) {
        ccgsl::json o = ccgsl::json::object();
        o["path"] = e.path;
        o["size"] = e.size;
        o["tree"] = entryTreeOrDefault(e.tree);
        // explicit = 命中**用户自己的 include 清单**(勾选树上勾的那些)。
        // 判定走过滤器导出的同一份实现(不许在这里抄一套匹配规则)。
        o["explicit"] = listedAsUserEntry(in.userIncludes, e.path);
        arr.push_back(o);
        bytes += e.size;
    }
    root["entries"] = arr;
    root["entries_count"] = static_cast<long long>(sorted.size());
    root["entries_bytes"] = bytes;

    // **无墙钟**:没有 packed_at / createdAt 之类的"打包时刻"字段。
    // 备份时刻记在包外(分卷 meta 的 createdAtLocal / 云端记录),见头文件说明。
    return root.dump(2);
}

BackupManifest parseBackupManifest(const std::string& text)
{
    BackupManifest out;
    if (text.empty()) {
        out.error = "清单文本为空";
        return out;
    }
    ccgsl::json root;
    try {
        root = ccgsl::json::parse(text);
    } catch (const std::exception& e) {
        // ★ P4 收尾:只报位置,不回显清单片段(清单被篡改时片段可能含凭据值)。
        out.error = std::string("清单不是合法 JSON:") + ccgsl::jsonParseErrorSummary(e);
        return out;
    }
    if (!root.is_object()) {
        out.error = "清单根不是对象";
        return out;
    }
    const std::string kind = jget(root, "manifest_kind", std::string());
    if (kind != kBackupManifestKind) {
        out.error = "不是本仓的包内清单(manifest_kind=" + kind + ")";
        return out;
    }
    out.version = static_cast<int>(jget(root, "manifest_version", 0LL));
    if (out.version != kBackupManifestVersion) {
        out.error = "清单版本不认识:" + std::to_string(out.version);
        return out;
    }
    out.kind = kind;
    out.serverName = jget(root, "server_name", std::string());
    out.serverId = jget(root, "server_id", std::string());
    out.serverIdRegistered = !out.serverId.empty();
    out.partIndex = static_cast<int>(jget(root, "part_index", 0LL));
    out.partCount = static_cast<int>(jget(root, "part_count", 0LL));
    out.excludedCount = jget(root, "excluded_count", 0LL);
    out.selectionSource = jget(root, "selection_source", std::string());
    if (root.contains("selection") && root["selection"].is_object()) {
        bool malformed = false;
        out.effective = backupSelectionFromJson(root["selection"], malformed);
        if (malformed) {
            out.error = "清单里的 selection 形状不符";
            return out;
        }
    }
    if (root.contains("content")) {
        out.hasContent = true;
        ccgsl::json extra = ccgsl::json::object();
        extra[kBackupContentKey] = root["content"];
        std::string err;
        out.content = readBackupContent(extra, err);
    }
    if (!root.contains("entries") || !root["entries"].is_array()) {
        out.error = "清单里没有 entries 数组";
        return out;
    }
    for (const auto& e : root["entries"]) {
        if (!e.is_object() || !e.contains("path") || !e["path"].is_string()) {
            out.error = "entries 里有一条没有 path";
            return out;
        }
        ManifestEntry me;
        me.path = e["path"].get<std::string>();
        me.size = jget(e, "size", 0LL);
        me.tree = entryTreeOrDefault(jget(e, "tree", std::string()));
        me.explicitSel = jget(e, "explicit", false);
        out.entries.push_back(me);
    }
    out.entriesBytes = jget(root, "entries_bytes", 0LL);
    out.ok = true;
    return out;
}

ArchiveNamePreflight preflightArchiveEntryNames(const std::vector<std::string>& zipEntryNames)
{
    ArchiveNamePreflight out;
    std::set<std::string> seen;
    for (const auto& name : zipEntryNames) {
        if (!name.empty() && !seen.insert(archiveEntryKey(name)).second)
            out.duplicates.push_back(name);
    }
    out.ok = out.duplicates.empty();
    return out;
}

ManifestZipCheck checkManifestAgainstZipEntries(
    const BackupManifest& manifest, const std::vector<std::string>& zipEntryNames,
    const std::function<long long(const std::string&)>& sizeOf)
{
    ManifestZipCheck out;
    if (!manifest.ok) {
        out.error = manifest.error.empty() ? "清单没读出来" : manifest.error;
        return out;
    }
    const auto zipNames = preflightArchiveEntryNames(zipEntryNames);
    if (!zipNames.ok) {
        out.error = "压缩包条目重复或大小写冲突";
        // RestorePackageVerification propagates these lists, not error alone.
        for (const auto& name : zipNames.duplicates)
            out.extra.push_back(name + "(压缩包条目重复或大小写冲突)");
        return out;
    }
    std::vector<std::string> declaredNames;
    declaredNames.reserve(manifest.entries.size());
    for (const auto& entry : manifest.entries) declaredNames.push_back(entry.path);
    const auto manifestNames = preflightArchiveEntryNames(declaredNames);
    if (!manifestNames.ok) {
        out.error = "清单条目重复或大小写冲突";
        for (const auto& name : manifestNames.duplicates)
            out.extra.push_back(name + "(清单条目重复或大小写冲突)");
        return out;
    }
    std::set<std::string> inZip;
    for (const std::string& n : zipEntryNames) {
        if (n.empty()) continue;
        if (n.back() == '/' || n.back() == '\\') {
            continue; // 目录不参与内容核对，但同名文件/目录冲突仍必须拒绝。
        }
        if (n == kBackupManifestEntryName) {
            continue; // 清单自己不算条目
        }
        inZip.insert(n);
    }
    std::set<std::string> inManifest;
    for (const ManifestEntry& e : manifest.entries) {
        inManifest.insert(e.path);
    }
    // Validate both complete name lists before reading sizes/content. A set
    // must never silently collapse two physical entries into one declaration.
    for (const ManifestEntry& e : manifest.entries) {
        if (inZip.count(e.path) == 0) {
            out.missing.push_back(e.path);
        } else if (sizeOf) {
            const long long actual = sizeOf(e.path);
            if (actual >= 0 && actual != e.size) {
                out.sizeMismatch.push_back(e.path + "(清单 " + std::to_string(e.size) + " / 包里 "
                                           + std::to_string(actual) + ")");
            }
        }
    }
    for (const std::string& n : inZip) {
        if (inManifest.count(n) == 0) {
            out.extra.push_back(n);
        }
    }
    out.ok = out.missing.empty() && out.extra.empty() && out.sizeMismatch.empty();
    if (!out.ok) {
        out.error = "包内条目与清单不符:缺 " + std::to_string(out.missing.size()) + " / 多 "
            + std::to_string(out.extra.size()) + " / 大小不符 "
            + std::to_string(out.sizeMismatch.size());
    }
    return out;
}

ManifestSecurityAudit auditManifestForSecrets(const std::string& manifestText)
{
    ManifestSecurityAudit out;
    ccgsl::json root;
    try {
        root = ccgsl::json::parse(manifestText);
    } catch (const std::exception& e) {
        out.ok = false;
        out.violations.push_back(std::string("清单不是合法 JSON:")
                                 + ccgsl::jsonParseErrorSummary(e));
        return out;
    }
    const SecretScanResult scan = scanJsonForSecrets(root, std::string());
    out.ok = scan.ok;
    out.violations = scan.violations;
    return out;
}

} // namespace cloud
} // namespace ccgsl
