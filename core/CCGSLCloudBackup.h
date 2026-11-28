/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档编排:打包(收集→zip) → 上传 → 完成 → 历史落盘;恢复:下载 → 校验 → 解压。
 * 接口见 SPEC 第 11 节(冻结)。
 *
 * 打包用 CCGSLZipUtils 的 zipDirectoryEx(带进度),但它**只吃一个目录**:所以
 * 收集阶段先把"过滤器判定为要的条目"落进 staging 目录(优先硬链接,跨卷回退
 * 复制),再整目录打包。这样排除规则只经过 decideEntry 一处,zip 里不会多一个
 * 条目(也不会因为"边打包边跳过"而留下空目录)。
 *
 * 临时物:
 *   staging 与 zip 都在 dataPath("CCGSL/CloudBackupTemp") 下,**结束后必删**
 *   (失败路径也删,用 RAII —— 见 ScopedRemoval)。
 *
 * 已知功能缺口(SPEC 第 6 节,过滤器不做 level-name):收集阶段必须先读
 * server.properties 的 level-name,把 <level> / <level>_nether / <level>_the_end
 * 显式喂给过滤器(includeWorlds=true ⇒ extraIncludes;false ⇒ extraExcludes),
 * 否则自定义世界名(例如中文"我的世界")在关掉「存档」开关时不会被排除。
 */
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "CCGSLBackupFilter.h" // BackupSelection(SPEC 第 11 节冻结接口)+ 凭据剥离/扫描
#include "CCGSLCloudInit.h"
#include "CCGSLCloudParts.h"   // BackupPlan(预检顺带产出的计划)
#include "CCGSLCloudUpload.h"  // CloudProgress
#include "CCGSLRestoreFlow.h"  // P4:恢复七步状态机 + 两条硬约束 + 分类报告 + 第 2 层清单

namespace ccgsl {
struct ServerInstanceIdentity;

namespace cloud {

struct BackupPackageResult {
    bool ok = false;
    std::string zipPath;
    std::string sha256;
    std::string md5; // 与 sha256 一趟算出来(123pan file/create 的 etag)
    std::string error;
    long long sizeBytes = 0;
    long long fileCount = 0;
    long long excludedCount = 0;
    // ---- 凭据剥离(SPEC §B9.3 方案 (b))----------------------------------------
    // redactedCount = 被"改写副本"过的条目数(进包的是剥离后的副本,不是用户原文件);
    // redactNotes   = 剥离了哪些项(人类可读、**不含凭据原文**)。
    // 用途:① 写进日志;② UI 在备份成功后告诉用户"这份包里哪些东西被剥离了,
    // 恢复后需要重设";③ 自测断言"默认选择下包里不含这些键的值"。
    long long redactedCount = 0;
    std::vector<std::string> redactNotes;
};

// 打包阶段(收集 → staging → zip → sha256)。runBackup 的第一段;单独暴露给
// 自测/分轴验证(自测要能在**不上传**的前提下检查 zip 条目)。
// bypassFilter 仅自测负对照使用(不调用过滤器 ⇒ "排除"断言必须反过来 FAIL);
// 生产路径恒为 false(唯一的调用点 runBackup 传 false)。
// maxBytes: 服务端给的**单文件上限**(POST /backups 与 /health.storage.maxFileBytes;
// localdisk 后端远大于 10 GiB,pan123 才是 10 GiB)。0 = 不预检(拿不到服务端上限时
// **不**凭空设一个硬上限 —— 服务端的 413 才是权威)。
BackupPackageResult prepareBackupPackage(const std::string& serverName,
                                        const std::string& displayName,
                                        const BackupSelection& sel, CloudProgress progress,
                                        bool bypassFilter,
                                        const std::atomic<bool>* cancel,
                                        long long maxBytes = 0);

// 服务端能力:单文件上限(字节)。拿不到返回 0。
// (薄包装:保留旧名字与旧语义,自测直接断言它;实现见 fetchCloudStorageCaps。)
long long cloudServerMaxFileBytes();

// ---- ★ 凭据闸门(SPEC §A7 / §B9.4 / §B11 判据 7b+10a-10h)------------------
// 对**打完的 zip**做凭据形状扫描(读解压后的字节,流式、不落盘)。
// 返回 false = **不许上传这份包**:error 是用户可见文案(三要素 + 不含凭据原文),
// hits 是结构化命中(条目名 + 形状 + 行号,**不含凭据值**)。
// fail-closed:zip 读不开/读半失败也返回 false(不能证明干净就不放行)。
// 两条打包路径共用它:单卷在 prepareBackupPackage 里、多卷在 drivePartsUpload 的逐卷循环里。
bool assertNoCredentialsInPackage(const std::string& zipPath,
                                  std::vector<CredentialHit>& hits, std::string& error);

// ---- 服务端容量能力(SPEC §16.10 / CLIENT-PLAN §2.1)----------------------
// 公开 /health 是**白名单**:maxFileBytes / partBytes / maxParts / maxBackupBytes /
// partsSupported / lowSpace(**没有 backend** —— 裁决 §7-M1:禁止读该字段)。
struct CloudStorageCaps {
    bool ok = false;              // health 可用(200 + 解析成功)
    long long maxFileBytes = 0;   // 兼容字段 == partBytes(单对象上限)
    long long partBytes = 0;      // 单分卷上限(规划常量,★不用可用空间反推)
    long long maxBackupBytes = 0; // 服务级单份上限 = partBytes × maxParts
    int maxParts = 0;
    bool partsSupported = false;
    bool lowSpace = false;
    std::string error;
};
CloudStorageCaps fetchCloudStorageCaps(std::string& error);

// tempRoot 所在卷的可用字节;取不到返回 -1(**未知**,不是 0)。
long long cloudVolumeAvailableBytes(const std::string& path);

// ---- 启动/写盘前的预检(CLIENT-PLAN §2.1;fail-closed)----------------------
struct CloudDiskPrecheck {
    bool ok = false;
    bool planOnly = false;        // 合理推断:N=1(老服务端/无分卷能力,见实现注释)
    long long rawTotalBytes = 0;  // S
    long long largestFileBytes = 0;
    long long partBytes = 0;
    long long targetPartBytes = 0;
    int partCount = 0;
    bool hardLinkOk = false;      // 现场探测结果(跨卷/非 NTFS/权限 ⇒ false)
    long long requiredBytes = 0;
    long long availableBytes = -1;
    std::string error;            // 不可执行时的**可执行**中文提示(含差额)
    BackupPlan plan;              // 预检顺带产出的计划(runBackup 直接复用,不重复收集)
};
// caps 必须 ok(否则直接拒绝:拿不到能力**不发任何上传请求**);
// quotaBytes/usedBytes <=0 表示未知(不据此拒绝,由服务端 413 兜底)。
CloudDiskPrecheck cloudPrecheckBackup(const std::string& serverName, const BackupSelection& sel,
                                      const CloudStorageCaps& caps, long long quotaBytes,
                                      long long usedBytes, bool bypassFilter,
                                      const std::atomic<bool>* cancel);

// 全流程:收集 → 打包 → sha256 → 上传 → 校验 → 历史落盘 → 清临时文件。
bool runBackup(const std::string& serverName, const std::string& displayName,
               const BackupSelection& sel, CloudProgress progress, std::string& error,
               const std::atomic<bool>* cancel);

// ---- 多分卷(N>1)----------------------------------------------
// 续传入口结果(UI「继续上传」用)。
struct CloudResumeResult {
    bool ok = false;
    std::string error;
    long long uploadedBytes = 0;
    int partCount = 0;
    int partsReady = 0;
};

// N>1 的上传编排(runBackup 在 pre.partCount>1 时调用):
//   逐卷「打包一卷 → 上传一卷 → 删一卷」⇒ 峰值 = S + 一个卷 zip;
//   meta v3 按 planFingerprint 认领 ⇒ 中断后再次调用即可续传。
bool runBackupParts(const std::string& serverName, const std::string& displayName,
                    const BackupSelection& sel, const CloudDiskPrecheck& pre,
                    CloudProgress progress, std::string& error, const std::atomic<bool>* cancel);

// **续传入口(UI 可直接调用)**:按 id 读本地 v3 meta(含每卷 files[])与服务端水位,
// 只重打/重传缺失的卷,然后整份 complete。
// 线程约定:阻塞式,必须在**后台 worker 线程**调用(与 runBackup 相同,不要占 UI 线程);
// 进度约定:与 runBackup 同一套 —— phase 是 ASCII 关键字,pct 为整份百分比,
//           detail 形如 "bytes=<本卷已传>/<本卷总> part=<i>/<N>"。
// 裁决 §7-M3:本地没有清单/清单不符 ⇒ 返回 ok=false 且 error 以 `no_local_plan:` /
// `bad_local_plan:` 开头(UI 只提供「放弃并删除」,**绝不假装续传**)。
CloudResumeResult resumeBackupUpload(const std::string& backupId, CloudProgress progress,
                                     const std::atomic<bool>* cancel);

// 恢复:下载(校验 sha256)→ 解到临时目录 → 合并进目标服务器目录。
// **失败不破坏现有目录**:合并只做"建目录 + 覆盖写文件",从不删除目标里的
// 任何东西;下载/校验阶段失败时目标目录一个字节都不会动。
//
// ⚠ P4 起,这条旧签名只是 restoreBackupDetailed 的**薄包装**(保持既有调用点不破)。
//   新代码走下面的两阶段入口(§B12.3 要求"下载后、应用前"展示 + 要求确认):
//     阶段一 prepareRestore(...)      —— 下载 + 逐卷校验 + 读包内清单逐条核对 +
//                                        算"将要恢复什么";**目标目录零改动**
//     阶段二 applyPreparedRestore(...) —— 登记(硬约束 1/2)→ 落地 → 配置 → 记录
//   两阶段之间是 UI 的确认清单(可取消;取消 = discardPreparedRestore)。
bool restoreBackup(const std::string& backupId, const std::string& targetServerName,
                   CloudProgress progress, std::string& error,
                   const std::atomic<bool>* cancel);

// ===== P4:恢复流程(七步;SPEC §B10.4 + §B12.3)=============================
//
enum class RestoreEnvironmentMode { Manual, Smart };
inline constexpr auto kCloudRestoreEnvironmentModeKey = "cloud_restore_environment_mode";

// A saved recipe does not imply consent to prepare an environment. Only an
// explicit local Smart choice may offer a saved automatic-preparation retry.
inline RestoreEnvironmentMode cloudRestoreEnvironmentModeFromConfig(const nlohmann::json& cfg)
{
    if (cfg.is_object() && cfg.contains("extra_data") && cfg["extra_data"].is_object()) {
        const auto& extra = cfg["extra_data"];
        if (extra.contains(kCloudRestoreEnvironmentModeKey)
            && extra[kCloudRestoreEnvironmentModeKey].is_string()
            && extra[kCloudRestoreEnvironmentModeKey].get<std::string>() == "smart")
            return RestoreEnvironmentMode::Smart;
    }
    return RestoreEnvironmentMode::Manual;
}

// 阶段一的结果 = §B12.3 步骤 5 要展示的那一份"将要恢复什么"(预览版三段清单)。
struct RestorePreview {
    bool ok = false;
    std::string error;
    std::string backupId;
    std::string targetServerName;
    std::string targetDirectory;
    std::shared_ptr<const ServerInstanceIdentity> targetInstance;
    bool targetIsNewServer = false;
    bool targetExistedBefore = false;   // 本机已有同名服务器(§B11 判据 9n:不许静默覆盖)
    int parts = 0;
    long long entries = 0;
    long long entriesBytes = 0;
    long long localExistingFiles = 0;
    // 下载物所在的**会话目录**(阶段二解压/落地后删;取消时由 discard 删)。
    std::string sessionDir;
    std::vector<std::string> zipPaths;  // 每卷一个(升序)
    std::vector<std::string> packageEntryPaths; // 全卷清单条目并集(供分类/核对)
    // 清单逐条校验(条数 / 大小 / part_index+part_count / 内容可用性)
    ccgsl::cloud::RestorePackageVerification verification;
    // 冲突与缺失的**分类报告**
    ccgsl::cloud::RestoreFileClassification classification;
    // 缺失核心文件的响亮报告 + 交接
    ccgsl::cloud::CoreFileHandoff handoff;
    // 第 2 层的启动前清单(逐项可确认/可改写;UI 直接把这一份做成界面)
    ccgsl::cloud::RestoreChecklist checklist;
    // 归属(§B12.6 / P8):server_id 优先,名字冲突/身份不一致 ⇒ 需要用户决定
    ccgsl::cloud::BackupAttribution attribution;
    std::string attributionLine;
    CloudInitPlan cloudInit; // Validated recipe, never package-controlled commands or URLs.
    std::string cloudInitError;
    bool smartRestoreAvailable = false;
    std::string smartRestoreUnavailableReason;
    std::string selectionSummary;  // "备份内容:world, mods, config, server.jar"
    std::string previewText;       // §B12.3 步骤 5 的预览版(人读;不含凭据)
    std::vector<std::string> layerAuditLines;   // 第 1 层预演(真写在第 2 阶段)
    std::vector<std::string> layerChecklistLines;
    std::vector<std::string> rejectedLines;     // 包内非白名单键 ⇒ 拒绝落地
    std::vector<std::string> problems;
};

// 阶段二的结果 = §B10.3 的三段可见记录 + 启动前置校验。
struct RestoreOutcome {
    bool ok = false;
    std::string error;
    std::string targetServerName;
    bool targetWasNewServer = false;
    bool targetRegisteredExplicitly = false;
    long long entries = 0;
    int parts = 0;
    bool filesApplied = false;
    bool configApplied = false;
    CloudInitPlan cloudInit; // Retained for explicit retry without rereading package data.
    RestoreEnvironmentMode environmentMode = RestoreEnvironmentMode::Manual;
    bool environmentAttempted = false;
    bool environmentReady = false;
    bool environmentCanceled = false;
    std::string environmentSummary;
    std::vector<std::string> environmentMissing;
    // 硬约束 1/2 的执行事实(判据与日志读它;不是"注释里写了")
    bool createServerOk = false;
    bool createdByThisCall = false;
    bool applyStarted = false;
    bool rolledBackAfterApply = false; // 恒为 false:已落地的文件绝不回滚
    std::string orderConstraint;
    std::string registrationConstraint;
    std::string rollbackSafety;
    // 启动前校验(与 startServer 同源)
    bool preStartOk = false;
    std::vector<std::string> preStartMissing;
    std::string preStartSummary;
    // 可见记录
    std::vector<std::string> auditLines;
    std::vector<std::string> checklistLines;
    std::vector<std::string> rejectedLines;
    std::vector<std::string> coreFileMissing;
    std::string coreFileHandoff;   // 空 = 不缺
    std::string attributionLine;
    std::string visibleRecord;     // §B10.3 的三段记录(可复制/可归档)
};

// 阶段一:下载全部分卷 + 逐卷 sha 校验 + 读包内清单逐条核对 + 算"将要恢复什么"。
// **目标服务器目录一个字节都不动**(连新服务器的目录都还没建 —— 建目录属于阶段二,
// 硬约束 1 要求 createServer 在落地之前)。
bool prepareRestore(const std::string& backupId, const std::string& targetServerName,
                    bool targetIsNewServer, CloudProgress progress,
                    const std::atomic<bool>* cancel, RestorePreview& out, std::string& error);

// 用户取消(§B12.3 步骤 5 的"可取消"):会话目录清掉,一个字节都不应用。
void discardPreparedRestore(const RestorePreview& preview);

// 阶段二:登记(**硬约束 1 顺序铁律 + 硬约束 2 显式登记**)→ 逐卷落地 → 配置 →
// 出可见记录 → 启动前置校验。checklist 是用户在确认界面里逐项确认/改写后的那一份。
// Compatibility entry: absence of an explicit mode always means Manual.
bool applyPreparedRestore(const RestorePreview& preview,
                          const ccgsl::cloud::RestoreChecklist& checklist,
                          CloudProgress progress, const std::atomic<bool>* cancel,
                          RestoreOutcome& out, std::string& error);

// Explicit UI choice. Manual restores data/configuration only and never calls
// the environment provider. Smart requires a supported recipe before any target
// write; its preparation failure returns false while preserving restored data.
bool applyPreparedRestore(const RestorePreview& preview,
                          const ccgsl::cloud::RestoreChecklist& checklist,
                          RestoreEnvironmentMode environmentMode,
                          CloudProgress progress, const std::atomic<bool>* cancel,
                          RestoreOutcome& out, std::string& error);


// 临时目录(打包 staging 与恢复解压都在这里;自测用它断言"结束后已清空")。
std::string cloudBackupTempDir();

} // namespace cloud

using cloud::BackupPackageResult;
using cloud::CloudDiskPrecheck;
using cloud::CloudResumeResult;
using cloud::resumeBackupUpload;
using cloud::runBackupParts;
using cloud::CloudStorageCaps;
using cloud::cloudBackupTempDir;
using cloud::cloudPrecheckBackup;
using cloud::cloudVolumeAvailableBytes;
using cloud::fetchCloudStorageCaps;
using cloud::cloudServerMaxFileBytes;
using cloud::assertNoCredentialsInPackage;
using cloud::prepareBackupPackage;
using cloud::restoreBackup;
using cloud::runBackup;

} // namespace ccgsl
