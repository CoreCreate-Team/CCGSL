/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档:多分卷（拆包）与磁盘守卫。
 *
 * 职责（按 CLIENT-PLAN §1.1/§2.2，SPEC §16）：
 *   1. 崩溃残留回收：`sweepCloudBackupTemp()` —— 启动时清 `CloudBackupTemp/`，
 *      只删白名单、绝不删当前 pid 的、无标记项 >24h 才删、有标记但无法判定存活
 *      >6h 才删；不认识的名字只 WARN。
 *   2. owner 标记：每个临时目录/临时件带 `owner.json{pid,processStartTimeMs,createdAtMs}`
 *      ⇒ 清理器能判"这个 pid 现在还活着吗、是不是 PID 复用"。
 *   3. 规划与分组：`planBackupParts()`（Σ 计划必须精确等于总量、每卷 >0 且 ≤partBytes）。
 *   4. 逐卷打包：`packBackupPart()`（峰值 S + Z_part，打完一卷删一卷）。
 *
 * 为什么单独成文件:规划/分组/清理都是"纯本地 + 可注入时钟/pid"的逻辑,复用
 * 已有 `linkOrCopy`/`zipDirectoryEx`/`fileSha256AndMd5`,不与网络编排纠缠。
 *
 * 路径与编码铁律:全 UTF-8 `std::string`,落盘一律 `utf8ToWide` + `_wfopen_s`;
 * **禁止** `path::string()` / `std::ofstream`。
 */
#pragma once

#include <atomic>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

#include "CCGSLBackupFilter.h" // BackupSelection(SPEC 第 11 节冻结接口)
#include "CCGSLBackupManifest.h" // P3 包内清单的输入(ManifestBuildInput)
#include "CCGSLCloudInit.h"
#include "CCGSLCloudUpload.h"  // CloudProgress

namespace ccgsl {
namespace cloud {

// ---------------------------------------------------------------- owner 标记

// 每个临时目录/临时件旁边的 owner 标记文件名(固定 ASCII)。
constexpr auto kOwnerMarkerName = "owner.json";

// 在 dir 里写 owner.json(pid / 进程启动时刻 / 创建时刻)。目录不存在会创建。
bool cloudWriteOwnerMarker(const std::string& dir);

// 读 owner.json;不存在/解析失败返回 false。
bool cloudReadOwnerMarker(const std::string& dir, unsigned long& pid, long long& processStartMs,
                          long long& createdAtMs);

// 判断"pid 现在还活着,且确实是当初那个进程"(PID 复用防护:比对进程启动时刻,
// 容差 2s)。活者返回 true;判定不了返回 false 并把 why 写进 reason。
bool cloudProcessAliveAt(unsigned long pid, long long processStartMs, std::string& reason);

// ---------------------------------------------------------------- 崩溃残留回收

struct CloudTempSweepOptions {
    std::string tempDir;             // 缺省 dataPath("CCGSL/CloudBackupTemp")
    long long nowMs = 0;             // 0 = 真实时钟(自测注入)
    unsigned long currentPid = 0;    // 0 = GetCurrentProcessId()(自测注入)
    bool dryRun = false;             // true = 只统计不删
    // 本次会话新建的路径(规范化后比较)一律不删 —— 内存拉黑,防"自己删自己"。
    std::vector<std::string> protectPaths;
    long long youngKeepMs = 6LL * 3600 * 1000;   // 有标记但无法判定存活:超过才删
    long long noMarkerKeepMs = 24LL * 3600 * 1000; // 无标记:超过才删
};

struct CloudTempSweepResult {
    int scanned = 0;
    int removed = 0;
    int keptYoung = 0;
    int keptUnknownName = 0; // 不在白名单:只 WARN
    int keptInUse = 0;       // 标记显示"另一个活进程在用"
    int failed = 0;
    std::vector<std::string> removedNames;
    std::vector<std::string> warnings;
};

// 白名单:名字(或目录名)匹配这些形状才允许删。`unknownName` 由调用方/自测断言。
bool cloudTempNameWhitelisted(const std::string& name);

CloudTempSweepResult sweepCloudBackupTemp(const CloudTempSweepOptions& options);

// 启动期调用(**非阻塞**):detached 线程 + 延迟 + 重试;任何异常都不许逃逸
// (照 CCGSLUpdateService::cleanupStaging 的成熟形态)。App::App 里调一次。
void sweepCloudBackupTempAsync();

// ---------------------------------------------------------------- 工程边(非契约值)

// 这些是**我们的工程边**,不是服务端契约值;将来要用实测标定 ⇒ 必须**一处可改**。
// 落地时以服务端返回的 partBytes 为基准参与计算(见 planBackupParts / cloudPrecheckBackup)。
constexpr double kPartTargetRatio = 0.9;    // 目标分卷 = floor(partBytes × 0.9)(SPEC §16.10 建议)
constexpr double kSingleFileMargin = 0.98;  // 单文件独占一卷的安全边(留 zip 头/膨胀)
constexpr double kZipInflation = 1.01;      // 分卷 zip 相对原始字节的膨胀上界
constexpr long long kSafetyMinBytes = 512LL * 1024 * 1024; // 磁盘安全余量下限
constexpr double kSafetyRatio = 0.01;                        // 安全余量 = max(下限, S × 本值)
constexpr long long kLocalMinFreeBytes = 256LL * 1024 * 1024; // 临时卷至少留这么多空闲

// ---------------------------------------------------------------- 规划与分组

// 计划里的一个文件条目:srcRoot + rel 才能定位(**两棵树**:服务器目录 + serverconfig)。
struct BackupPlanEntry {
    std::string srcRoot; // 服务器目录 或 serverconfig/<name> 的根
    std::string rel;     // 相对该根的路径(UTF-8、正斜杠)
    long long size = 0;
    // 这一条来自哪棵树(P3 的包内清单要写出来;恢复路径按 tree 决定落点)。
    // kManifestTreeServer / kManifestTreeServerConfig(见 CCGSLBackupManifest.h)。
    std::string tree;
};

struct BackupPartPlan {
    int index = 1;                      // 从 1 起(服务端契约)
    std::vector<BackupPlanEntry> files; // 有序:按 rel 稳定排序
    long long rawBytes = 0;             // 该卷未压缩总量
    long long plannedZipBytes = 0;      // 计划值(= rawBytes;POST /backups 的计划值)
};

struct BackupPlan {
    bool ok = false;
    std::string error;
    long long totalBytes = 0;      // S
    long long largestFile = 0;
    long long targetPartBytes = 0; // T = floor(partBytes*0.9)
    int partCount = 0;             // N
    std::vector<BackupPartPlan> parts;
    long long excludedCount = 0;   // 被过滤器排除的条目数
    // ---- P3 包内清单的输入(plan 阶段一次算好;逐卷打包时原样写进各卷)----
    // 为什么不放在 packBackupPart 的参数表里:那会让"清单里写什么"散到所有调用点,
    // 而清单要的**归属(serverId)与选择**在规划阶段就已经确定(见 cloudManifestInputs)。
    // 单卷路径(CCGSLCloudBackup.cpp:prepareBackupPackage)与多卷路径共用同一个
    // cloudManifestInputs(),两处不会漂。
    ManifestBuildInput manifest;
    std::string cloudInitJson; // Frozen recipe bytes; part 1 only, retained in resume metadata.
    std::string cloudInitEntryName = kCloudInitEntryName;
    // Old v3 resumptions must reproduce their original archive and fingerprint.
    bool legacyCloudInitFingerprint = false;
};

inline bool cloudInitPlanEntryNameValid(const BackupPlan& plan)
{
    return plan.cloudInitEntryName == (plan.legacyCloudInitFingerprint
        ? kCloudInitLegacyEntryName : kCloudInitEntryName);
}

// Pure naming/version gate shared by the real resume reader and contract tests.
inline bool restoreCloudInitResumeNaming(const nlohmann::json& meta, BackupPlan& plan,
                                         std::string& error)
{
    if (!meta.is_object() || !meta.contains("version") || !meta["version"].is_number_integer()) {
        error = "续传元数据版本无效"; return false;
    }
    if (meta["version"] == 3 && !meta.contains("cloudInitEntryName")) {
        plan.cloudInitEntryName = kCloudInitLegacyEntryName;
        plan.legacyCloudInitFingerprint = true;
        return true;
    }
    if (meta["version"] == 4 && meta.contains("cloudInitEntryName")
        && meta["cloudInitEntryName"].is_string()
        && meta["cloudInitEntryName"].get<std::string>() == kCloudInitEntryName) {
        plan.cloudInitEntryName = kCloudInitEntryName;
        plan.legacyCloudInitFingerprint = false;
        return true;
    }
    error = "续传初始化清单名或版本无效";
    return false;
}

// 规划:dry-run 收集(不落 staging、不压缩) → 按 rel 稳定排序 → 累积成组。
// 硬约束(CLIENT-PLAN §1.1 + §7-M4):每卷 rawBytes > 0、Σ plannedZipBytes 精确等于
// totalBytes;单文件 > T 时独占一卷,超过 0.98*partBytes 直接拒绝并给可执行提示。
BackupPlan planBackupParts(const std::string& serverName, const BackupSelection& sel,
                           long long partBytes, int maxParts, CloudProgress progress,
                           bool bypassFilter, const std::atomic<bool>* cancel);

// P3:**包内清单的输入**一次算好(归属 serverId + 该服务器的 backup_content +
// 权威来源 + 用户自己的 include 清单)。单卷路径与多卷路径**共用这一份**。
// 只读:绝不在打包路径上触发迁移回写(needsPersist 在这里被忽略)。
// 注意 manifest.effective / partIndex / partCount / entries 由调用方填
// (它们是"本次调用"的事实,不是服务器的事实)。
ManifestBuildInput cloudManifestInputs(const std::string& serverName, const BackupSelection& sel);

// Whitelisted, read-only reconstruction facts; no machine paths or credentials.
CloudInitPlan cloudInitInputs(const std::string& serverName, const BackupSelection& sel);
bool loadCloudInitForServer(const std::string& serverName, CloudInitPlan& out, std::string& error);

// ---------------------------------------------------------------- 逐卷打包

struct BackupPartPackage {
    bool ok = false;
    std::string zipPath; // 打完的卷 zip(调用方负责用完即删)
    std::string sha256;
    std::string md5;
    long long sizeBytes = 0;
    std::string error;
};

// 只把该卷的文件 linkOrCopy 进独立 staging → zip → 双摘要。
// **确定性契约(第 12 次构建)**:被 zip 的源目录是 staging 的**子目录 `payload/`**;
// owner.json{pid,processStartTimeMs,createdAtMs} 留在 staging 根上、**不进包** ⇒
// "同一份内容两次打包 = 同样的字节、同样的 sha256、同样的字节数"。这条契约是续传
// "首次声明不变式"(见 CCGSLCloudUploadDetail.h 的 judgePartDeclaration)与秒传/去重的前提:
// 第 11 次构建的真机缺陷(700815 vs 700816 ⇒ 服务端 400 size_mismatch)根因就是 owner.json 进了包。
// **不负责删除**:zip 由调用方在"上传完该卷"后立刻删(峰值 = S + Z_part)。
BackupPartPackage packBackupPart(const BackupPlan& plan, int partIndex, CloudProgress progress,
                                 const std::atomic<bool>* cancel);

// ---------------------------------------------------------------- 续传元数据 v4(兼容冻结的旧 v3)

// 备份级 + 每卷的 meta(CLIENT-PLAN §1.4)。路径沿用既有约定:
//   dataPath("CCGSL/cloud_upload_<id>.meta")(与 v2 同名,version 字段区分)。
// v4 = {version:4,cloudInitEntryName,id,server,name,createdAtLocal,planFingerprint,sizePlanned,partsPlanned,
//       mode,sliceSizePlanned, parts:[{index,state,remoteName,sizePlanned,sizeBytes,sha256,md5,
//       uploadedBytes,doneSlices,zipFileName,files:[{srcRoot,rel,size}]}]}
// `files[]` 是 SPEC §16.11 步骤 5 明写的要求("只重打缺失的那一卷")。
std::string cloudPartsMetaPath(const std::string& id);
std::string cloudPlanFingerprint(const std::string& serverName, const BackupPlan& plan);
bool cloudWritePartsMeta(const std::string& id, const nlohmann::json& meta);
bool cloudReadPartsMeta(const std::string& id, nlohmann::json& meta);
bool cloudRemovePartsMeta(const std::string& id);
// 用计划造初始 meta(每卷 state=pending、files[] 齐全)；旧计划重存仍保留 v3。
nlohmann::json cloudPartsMetaFromPlan(const std::string& id, const std::string& serverName,
                                      const std::string& name, const BackupPlan& plan);
// 只读解析已冻结的本地续传计划；不联网、不重规划、不写回、不转换 recipe 字节。
bool cloudBackupPlanFromResumeMeta(const nlohmann::json& meta, BackupPlan& plan,
                                    std::string& error);
// 按 planFingerprint 找可续传的 meta(找不到返回空串);v2(旧)meta 不会被认领。
std::string cloudFindPartsMetaByFingerprint(const std::string& fingerprint);

// 临时路径(供自测断言峰值):staging 目录 / 卷 zip 名。
std::string cloudPartStageDir(const std::string& serverName, int partIndex);
// 某一卷的 staging 目录用的是"源根目录的**末段**"(见 packBackupPart 的实现)。
// 抽成函数是为了让"放弃并删除"那条路径算出**同一个**目录名(两处各写一份就会漂)。
std::string cloudPartStageServerName(const BackupPartPlan& part);
std::string cloudPartZipPath(int partIndex, const std::string& stamp);

} // namespace cloud

using cloud::BackupPartPackage;
using cloud::BackupPartPlan;
using cloud::BackupPlan;
using cloud::CloudTempSweepOptions;
using cloud::CloudTempSweepResult;
using cloud::packBackupPart;
using cloud::planBackupParts;
using cloud::sweepCloudBackupTemp;

} // namespace ccgsl
