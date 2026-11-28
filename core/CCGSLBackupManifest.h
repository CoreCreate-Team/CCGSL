/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档 · 包内清单(SPEC P3:备份包里写一份清单,恢复路径(P4)读回来核对)
 *
 * 这一层是**纯逻辑**:只做 json ⇄ 结构体 + 校验;不 include 任何 winrt/Windows/
 * <filesystem> 头(与 core/CCGSLBackupFilter.h 同一条纪律)⇒ 判据能在 macOS 上
 * 直接跑出红/绿(scripts/run_pure_logic_backup_manifest.sh)。
 *
 * ## 清单里有什么(P3 要求的三件事,逐条对应)
 *   1. **本次备份属于哪台服务器** —— `server_id`(既有 id,来自
 *      extra_data.server_id)+ `server_name`。**不新造 id**:配置里没有就留空串,
 *      并让 `server_id_registered=false` 说出来(不许编一个 id 冒充归属)。
 *   2. **包含哪些条目** —— entries[] = {path(包内路径)、size、tree、explicit}。
 *      explicit = 该条命中**用户自己的 include 清单**(勾选树上勾的那些);
 *      没勾但按默认/开关进来的一律 false(免得恢复侧把"默认带的"当成用户要的)。
 *   3. **本次生效的选择** —— selection{} = 真正喂给 decideEntry 的那一份
 *      (include/exclude + 8 开关快照),外加 `content{}` = 该服务器的
 *      extra_data.backup_content 原文投影(**含 switches 若存在**)与
 *      `selection_source`(哪一路真相源赢的)。
 *
 * ## 确定性(与既有 gate 的关系 —— 这是本文件最要紧的一条契约)
 * 仓库已有判据把「同输入 ⇒ 同字节」钉在自测 ⑥(卷 11 的 size_mismatch 缺陷):
 * 同一份内容两次打包必须 sha256 相同。因此**清单一律不带墙钟**:
 *   - 没有 packed_at / createdAt / 任何"打包时刻"字段;
 *   - 有时间的只有 `content.updatedAt` —— 那是**用户改选择**时写进配置的时间戳,
 *     属于"输入"的一部分(同一份配置 ⇒ 同一份清单),不是"打包那一刻";
 *   - 备份时刻仍然记在**包外**(分卷 meta 的 createdAtLocal / 云端记录),
 *     本来就有的那一份不动它。
 * 由判据"清单不带打包时刻 + 同一输入两次构建逐字节相同"钉住(带变异负控制)。
 *
 * ## 凭据纪律(延续 §B9.3/§B9.4)
 * 清单里**不许**出现 server.properties 的 rcon.password、Palworld AdminPassword
 * 之类的敏感值:清单只承载"路径 + 字节数 + 布尔 + 选择项",**一个文件内容字节都不放**。
 * 由 auditManifestForSecrets() 的负向断言钉住(命中即为"清单形状非法")。
 */
#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include "CCGSLBackupFilter.h" // BackupContent / BackupSelection / SelectionSource
#include "CCGSLJsonSafe.h"
#include "nlohmann/json.hpp"

namespace ccgsl {
namespace cloud {

// 包内清单的**保留条目名**(zip 根级)。恢复路径按这个名字把清单读回来。
// 为什么用根级条目而不是放进 payload 里:payload 会被原样落回服务器目录,
// 清单不该变成用户服务器目录里的一个文件(它会被下一份备份再打包进去)。
// 冲突处理:payload 里若**恰好**有同名根文件,打包**响亮失败**(见 zipDirectoryEx
// 的 extraEntries 契约),绝不静默漏掉清单。
inline constexpr auto kBackupManifestEntryName = "CCGSLBackupManifest.json";
inline constexpr auto kBackupManifestKind = "ccgsl.backup.manifest";
inline constexpr int kBackupManifestVersion = 1;

// 条目来自哪棵树(与 core/CCGSLCloudParts.h 的 BackupPlanEntry.srcRoot 对应)。
// 为什么要写出来:两棵树的**包内路径语义不同** —— server 树的 rel 相对服务器目录,
// serverconfig 树的 rel 相对 serverconfig/<name>/(打包历史如此),恢复路径要按
// tree 决定落点,不能靠猜路径前缀。
inline constexpr auto kManifestTreeServer = "server";
inline constexpr auto kManifestTreeServerConfig = "serverconfig";

// 清单里的一条(入口:plan 阶段给路径/大小/tree,explicit 由本层按用户清单判定)。
struct ManifestEntryInput {
    std::string path;   // 包内路径(UTF-8、正斜杠、无前导 '/')
    long long size = 0; // 该条目字节数(来自 plan 的 file_size)
    std::string tree;   // kManifestTreeServer / kManifestTreeServerConfig
};

// 清单里的一条(读回来的形状;explicit 与 size 都可断言)。
struct ManifestEntry {
    std::string path;
    long long size = 0;
    std::string tree;
    bool explicitSel = false; // 用户显式勾选(命中用户 include 清单)
};

// 构建输入(全部由调用方喂进来 —— 本层不读文件系统、不读配置)。
struct ManifestBuildInput {
    std::string serverName;
    std::string serverId;                     // extra_data.server_id(空 = 未登记)
    BackupContent content;                    // 该服务器的 backup_content(可 present=false)
    BackupSelection effective;                // **本次生效**的选择(含 level-name 缺口补判之后)
    SelectionSource source = SelectionSource::ContractDefaults;
    std::vector<std::string> userIncludes;    // 用户自己的 include 清单(explicit 的判定依据)
    int partIndex = 1;
    int partCount = 1;
    long long excludedCount = 0;              // 被过滤器排除的条目数(审计用)
    std::vector<ManifestEntryInput> entries;  // 本卷条目(本层会按 path 稳定排序)
};

// 生成清单文本(JSON,2 空格缩进,键序由 nlohmann::json 的 std::map 保证稳定)。
// **无墙钟** ⇒ 同一输入两次调用逐字节相同(确定性判据的机器依据)。
std::string buildBackupManifestJson(const ManifestBuildInput& in);

// 读回。ok=false 时 error 写明原因(缺字段/形状不符/版本不认识)。
struct BackupManifest {
    bool ok = false;
    std::string error;
    int version = 0;
    std::string kind;
    std::string serverName;
    std::string serverId;
    bool serverIdRegistered = false; // server_id 非空 = 配置里有登记(空 = 未登记)
    int partIndex = 0;
    int partCount = 0;
    std::string selectionSource;
    BackupSelection effective;
    bool hasContent = false;   // content{} 在不在
    BackupContent content;     // 读回来的 backup_content 投影(含 switches 若存在)
    long long excludedCount = 0;
    long long entriesBytes = 0;
    std::vector<ManifestEntry> entries;
};
BackupManifest parseBackupManifest(const std::string& text);

// Before reading any archive body: reject physical file/directory aliases.
// Case folding is deliberately ASCII only; both Windows path separators and
// trailing directory separators share a key. Empty names do not name a file.
struct ArchiveNamePreflight {
    bool ok = true;
    std::vector<std::string> duplicates; // Actual names after the first occurrence.
};
ArchiveNamePreflight preflightArchiveEntryNames(const std::vector<std::string>& zipEntryNames);

// 核对:清单 vs 包内实际条目(P4 的前置)。sizeOf 可为空(只比条目名)。
//   missing      = 清单里有、包里没有(⇒ 恢复不完整,必须响亮)
//   extra        = 包里有、清单没登记(⇒ 包被动过,必须响亮)
//   sizeMismatch = 名字在、字节数不符(依赖 sizeOf;不传就不判)
//   ok           = 三者全空且解析成功
struct ManifestZipCheck {
    bool ok = false;
    std::string error;
    std::vector<std::string> missing;
    std::vector<std::string> extra;
    std::vector<std::string> sizeMismatch;
};
ManifestZipCheck checkManifestAgainstZipEntries(
    const BackupManifest& manifest, const std::vector<std::string>& zipEntryNames,
    const std::function<long long(const std::string&)>& sizeOf);

// 凭据负向断言:清单里不许出现令牌/口令形状的键或值(形状判定与
// core/CCGSLConfigWhitelist.h 的 auditNoSecretsInConfigProjection 共用一份实现)。
struct ManifestSecurityAudit {
    bool ok = true;
    std::vector<std::string> violations; // 形如 "键 token=…"(不回显值原文)
};
ManifestSecurityAudit auditManifestForSecrets(const std::string& manifestText);

} // namespace cloud

using cloud::auditManifestForSecrets;
using cloud::BackupManifest;
using cloud::buildBackupManifestJson;
using cloud::checkManifestAgainstZipEntries;
using cloud::kBackupManifestEntryName;
using cloud::ManifestBuildInput;
using cloud::ManifestEntry;
using cloud::ManifestEntryInput;
using cloud::ManifestZipCheck;
using cloud::parseBackupManifest;

} // namespace ccgsl
