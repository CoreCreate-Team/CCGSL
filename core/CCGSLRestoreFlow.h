/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档 · **恢复流程**(SPEC P4):七步状态机 + 两条硬约束 + 包内清单逐条校验 +
 *            冲突/缺失分类报告 + 第 2 层交互式启动前清单 + 缺失核心文件的响亮报告
 *
 * 这一层是**纯逻辑**:只吃调用方喂进来的事实(路径、清单文本、布尔),不做任何
 * I/O、不 include winrt/Windows/<filesystem>(与 core/CCGSLBackupManifest.h /
 * core/CCGSLConfigWhitelist.h 同一条纪律)⇒ 判据能在 macOS 上直接跑出红/绿
 * (scripts/run_pure_logic_p4p8.sh)。
 *
 * ## 一、七步(SPEC §B10.4「在空设备上把备份恢复成一个新服务器」)
 *   步骤 1 选定备份 + 定名(**必须**过 CCGSLServerManager::validate)
 *   步骤 2 下载包内清单 → 得到目标服务器名 / 选择 / 配置块 / 环境块
 *   步骤 3 ★ 显式登记服务器到全局列表(**硬约束 2**;必须在 restore 之前)
 *   步骤 4 restoreBackup(backupId, 新服务器名)
 *   步骤 5 应用配置块(第 0/1/2 层)
 *   步骤 6 启动前置校验(第 2 层的闸门;与 startServer **同源**)
 *   步骤 7 「启动」按钮
 * 外加 SPEC §B12.3(用户裁定 C4)要求的两个**可观察**阶段:
 *   · 下载全部分卷 + 逐卷 sha 校验(校验通过前目标目录一个字节都不动);
 *   · **下载后、应用前**展示"将要恢复什么"并要求确认(可取消)。
 * ⇒ 状态机因此有 9 个阶段,与上面七步的对应关系写在 restoreStepSpecRef() 里,
 *   一步都不少(判据 6-a/6-b 逐条钉住这个对应关系)。
 *
 * ## 二、两条硬约束(SPEC §B10.4 原文点名;后果最严重的一处)
 *   硬约束 1 · **顺序铁律:先 createServer 成功 → 再 restoreBackup**。
 *     createServer 的失败回滚会执行 remove_all(serverDir(name))
 *     (core/CCGSLServerManager.cpp:368-370,非外部模式分支)。反过来做,而
 *     createServer 在任何一步失败 ⇒ 回滚会把**刚恢复的整棵目录删掉**,用户看到
 *     "恢复完成"之后服务器凭空消失。落地:checkHardConstraint1Order() +
 *     enterRestoreStep(ApplyFiles) 的闸门(两处都判,不许绕)。
 *   硬约束 2 · **恢复完成后必须显式登记,不能指望自动登记**。
 *     repairServerList() 只在启动时跑一次(AppInit.cpp:276-277 →
 *     core/CCGSLFileUtils.cpp:470-479),而且全局列表文件不存在时它只写一个空列表
 *     就返回(:415-418)⇒ **当次会话绝不会自动登记**。落地:
 *     checkHardConstraint2ExplicitRegistration() +
 *     enterRestoreStep(RegisterTargetServer) 的闸门。
 *
 * ## 三、缺失核心文件:响亮报告 + 交接(SPEC §Σ.9.1 第 2 条)
 *   核心游戏文件(核心 jar / `libraries/` / `versions/`)**不属于**"自动补齐"范围
 *   (§B10.1 的硬边界:自动补齐不含静默下载或安装任何东西)。恢复路径只做两件事:
 *     ① 按包内清单落地**同名**文件(既有 mergeUnpackedDir 语义:只覆盖写、从不删除);
 *     ② **检测并响亮报告**缺失的核心文件,交给 CCGSL **既有的服务器安装/修复流程**,
 *        且**必须由用户显式触发**(可见、可取消、有预确认清单)。
 *   落地:classifyRestorePayload() 的 missingCoreFiles + buildCoreFileHandoff();
 *   文案硬要求(判据 7-e..7-i):含"缺失"、"安装/修复"、"由你(用户)触发"、"可取消";
 *   **不许**出现"已自动下载/将自动下载/静默"这类承诺;也**不许**出现
 *   "可以直接启动/已准备就绪"(SPEC §B11 判据 11h 的负向正则)。
 *
 * ## 四、已验证范围(不许升格 —— 判据 9-e 钉住)
 *   "恢复完直接启动"**仅**在同一台机器 / 同一服务器目录下已实测成立;
 *   **跨设备未验证**。本层因此把"跨设备"判成第 2 层必经路径,并在报告里显式
 *   标注 scopeUnverified。
 */

#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "CCGSLBackupManifest.h"   // BackupManifest(包内清单)
#include "CCGSLConfigWhitelist.h"  // RestoreLayer / RestorePlan / LocalFacts
#include "CCGSLJsonSafe.h"
#include "nlohmann/json.hpp"

namespace ccgsl {
namespace cloud {

// ================================================================ 一、七步状态机

// 9 个可观察阶段(≠ 7 步:§B12.3 的两个阶段插在中间,见 restoreStepSpecRef)。
enum class RestoreStep {
    SelectBackupAndName = 1, // §B10.4 步骤 1(定名 + validate)
    DownloadAndVerify,       // §B12.3 步骤 3(逐卷下载 + 逐卷 sha 校验)
    ReadManifest,            // §B10.4 步骤 2 / §B12.3 步骤 4(读清单 + 核对 + 归属)
    ConfirmBeforeApply,      // §B12.3 步骤 5(★ 下载后确认;可取消)
    RegisterTargetServer,    // §B10.4 步骤 3(★ 硬约束 2)
    ApplyFiles,              // §B10.4 步骤 4 / §B12.3 步骤 6
    ApplyConfig,             // §B10.4 步骤 5 / §B12.3 步骤 7
    Report,                  // §B12.3 步骤 8(§B10.3 的三段可见记录)
    PreStartCheckAndLaunch,  // §B10.4 步骤 6 + 7(启动前置校验 →「启动」)
};

const char* restoreStepName(RestoreStep step);   // 用户可见的中文名
const char* restoreStepSpecRef(RestoreStep step);// 出处(B10.4-x / B12.3-y),判据用它钉七步
inline constexpr int kRestoreStepCount = 9;

struct RestoreStepDecision {
    bool ok = false;
    std::string reason;   // 不允许时的**明确原因**(给用户看)
};

// 恢复过程的**唯一**状态(一切跳步都由 enterRestoreStep 判,不许调用方自己改 step)。
struct RestoreRunState {
    RestoreStep step = RestoreStep::SelectBackupAndName;
    bool targetIsNewServer = false;   // 目标是"恢复为新服务器"(§B10.4),否则是已有服务器
    bool nameValidated = false;       // 新名过了 CCGSLServerManager::validate(步骤 1)
    bool userConfirmed = false;       // §B12.3 步骤 5 的"要求确认"已给出
    bool cancelled = false;           // 用户取消(取消后**不应用**、不登记)
    // 硬约束 1 的事实(顺序铁律)
    bool createServerAttempted = false;
    bool createServerOk = false;      // createServer 返回空串 = 成功
    bool createdByThisCall = false;   // 是**本次调用**创建的
    bool targetExists = false;        // serverExists(新名) == true
    bool restoreStartedBeforeCreateServer = false; // 违规事实(变异体会置真)
    // 硬约束 2 的事实(显式登记)
    bool registeredExplicitly = false;        // mkdir + 写全局列表 + 写 serverconfig
    bool reliedOnRepairServerList = false;    // 指望启动时自动登记 ⇒ 违规
    bool targetInServerListAfterRestore = false;
    bool serverConfigFileWritten = false;
    // 内容阶段的事实
    bool manifestVerified = false;
    bool applyStarted = false;
    bool filesApplied = false;
    bool configApplied = false;
    bool restoreFailedAfterApplyStarted = false; // 9k:失败后退回,但**已恢复的文件仍在**
    bool applyRolledBackServerDir = false;       // 绝不允许发生(硬约束 1 的反面)
    // 核心文件(硬边界)
    bool coreFileHandoffShown = false;
    bool coreFileHandoffTriggeredByUser = false;
};

// 推进到 next 的**唯一入口**:必须"下一步"、且各类闸门全过。
RestoreStepDecision enterRestoreStep(RestoreRunState& st, RestoreStep next);

// 取消(可见/可取消):ApplyFiles 之前取消 ⇒ 什么都没动;之后取消 ⇒ 不回滚已落地文件。
RestoreStepDecision cancelRestoreRun(RestoreRunState& st);

// 七步映射自检:每一步都能查到出处,且 9 个阶段覆盖 §B10.4 的 7 步一个不少。
struct RestoreStepMapEntry {
    RestoreStep step;
    const char* name;
    const char* specRef;
};
std::vector<RestoreStepMapEntry> restoreStepMap();

// ================================================================ 二、两条硬约束

struct HardConstraintResult {
    bool ok = false;
    std::string violation; // 违反了什么(人话;不含值)
    const char* specRef = "";
};

// 硬约束 1:先 createServer 成功 → 再 restoreBackup。
// fail-closed:任何一项事实不成立 ⇒ ok=false(不许"大概是吧"就放行)。
HardConstraintResult checkHardConstraint1Order(const RestoreRunState& st);

// 硬约束 2:恢复完成后必须**显式登记**(不指望 repairServerList)。
HardConstraintResult checkHardConstraint2ExplicitRegistration(const RestoreRunState& st);

// 9k 的口径:restore 失败时**已恢复的文件仍在**(证明没有先 restore 再 createServer)。
struct RollbackSafetyFacts {
    bool createServerBeforeRestore = false;
    bool applyStarted = false;
    bool restoreFailedAfterApply = false;
    bool serverDirRemovedAfterApply = false; // remove_all(serverDir) 是否发生过
};
HardConstraintResult checkRecoveredFilesSurviveRestoreFailure(const RollbackSafetyFacts& f);

// ================================================================ 三、包内清单逐条校验

// 一卷:实际下载到的第几卷 + 从它里面读回来的清单 + 该卷的实际条目名。
struct RestorePartInput {
    int downloadedIndex = 0;          // 1-based(服务端 detail 的 part.index)
    BackupManifest manifest;          // parseBackupManifest(readZipEntry(...))
    std::vector<std::string> zipEntryNames; // listZipEntries(该卷)
};

struct RestorePackageVerification {
    bool ok = false;
    std::string error;                       // 首要原因(响亮)
    int downloadedParts = 0;
    int declaredPartCount = 0;               // 各卷清单里写的 part_count(必须一致)
    long long manifestEntries = 0;            // 各卷清单条目数之和
    long long manifestEntriesBytes = 0;
    std::vector<std::string> problems;       // 全部问题(判据逐条断言)
    std::vector<std::string> partInconsistent;   // part_index/part_count 对不上
    std::vector<std::string> missing;            // 清单里有、包里没有
    std::vector<std::string> extra;              // 包里有、清单没登记
    std::vector<std::string> sizeMismatch;       // 名字在、字节数不符
    std::vector<std::string> contentUnavailable; // 内容不可用(清单读不出/无条目/选择为空)
    bool manifestPresent = false;
    bool selectionUsable = false;                // 本次生效的选择可用(至少一棵树/一个开关)
};

// 逐条校验(条数 / 大小 / part_index+part_count / 内容可用性 / 清单 vs 包内条目)。
// sizeOfPart(partIndex, path) 可为空 ⇒ 只比条目名(不判大小)。
RestorePackageVerification verifyRestorePackage(
    const std::vector<RestorePartInput>& parts,
    const std::function<long long(int partIndex, const std::string& path)>& sizeOfPart);

// ================================================================ 四、冲突/缺失分类

// 目标目录里"已有条目"的事实(调用方喂;本层不碰文件系统)。
struct RestoreTargetFacts {
    // 目标服务器目录里已存在的**相对路径**(UTF-8、正斜杠;目录带不带尾斜杠都归一)。
    std::vector<std::string> existingPaths;
    bool targetDirExists = false;
    bool isSameMachineAndDir = false; // 同一台机器/同一目录(§Σ.9.2 的已验证范围)
};

struct RestoreFileClassification {
    // 会被**覆盖**的(包里有、目标也有同名)
    std::vector<std::string> sameNameOverwrites;
    // 目标里没有 ⇒ 新增落地
    std::vector<std::string> newFiles;
    // 目标里已有、包里没有 ⇒ **不删**(既有语义:合并只覆盖写)
    std::vector<std::string> localOnlyKept;
    // 包内带来的核心游戏文件(显式勾选备份过才会有)
    std::vector<std::string> presentCoreFiles;
    // ★ 缺失的核心游戏文件(包里没有 **且** 目标目录也没有)⇒ 响亮报告 + 交接
    std::vector<std::string> missingCoreFiles;
    // 三类条目的计数(报告用)
    long long overwriteCount = 0;
    long long newCount = 0;
    long long localOnlyCount = 0;
};

// 分类。coreFileName 为空时按 "server.jar" 兜底(与 core/CCGSLServerProcessStart.cpp
// 的 core_file_name 口径一致:核心 jar = 服务器根级那个 .jar)。
RestoreFileClassification classifyRestorePayload(
    const std::vector<std::string>& packageEntryPaths, const RestoreTargetFacts& target,
    const std::string& coreFileName);

// 报告文案(§B10.3 的"恢复了什么"那一段的落地形态;不含凭据)。
std::string restoreClassificationReportText(const RestoreFileClassification& c,
                                            const std::string& targetServerName);

// ================================================================ 五、核心文件的响亮报告 + 交接

struct CoreFileHandoff {
    bool needed = false;                  // 缺核心文件 ⇒ true
    std::vector<std::string> missing;     // 缺了哪些(核心 jar / libraries/ / versions/)
    std::string headline;                 // 响亮的一段(用户可见)
    std::string actionLabel;              // 交接入口的按钮文案(必须"显式触发")
    std::string nextStep;                 // 交给谁(既有的安装/修复流程)
    // 五条契约(§Σ.9.1 第 2 条 + §B10.1):缺一条判据就红。
    bool requiresExplicitUserTrigger = true;
    bool visibleAndCancellable = true;
    bool preConfirmList = true;
    bool silentDownload = false;          // 恒 false:绝不静默下载
    bool claimsDirectStart = false;       // 恒 false:不许承诺"可以直接启动"
    bool crossDeviceUnverified = true;    // 跨设备**未验证**(不许升格)
};

// 缺哪些核心文件 ⇒ 报告 + 交接。空列表 ⇒ needed=false(什么都不说)。
CoreFileHandoff buildCoreFileHandoff(const std::vector<std::string>& missingCoreFiles,
                                     const std::string& coreFileName);

// 交接动作是否**真的由用户显式触发**过(闸门:没触发过就不许调既有安装/修复流程)。
struct HandoffGateResult {
    bool ok = false;
    std::string reason;
};
HandoffGateResult checkCoreFileHandoffGate(const CoreFileHandoff& h, bool userTriggered,
                                           bool cancelled);

// 既有安装/修复流程的入口名(单一来源:UI 与判据读同一份,避免两处漂)。
const char* existingInstallRepairFlowName();

// 交接入口的按钮文案(单一来源:UI 与 CoreFileHandoff 共读一份,不许两处各写一套)。
std::string coreFileHandoffActionLabel();

// §B12.7(C-17 裁定 (c)):恢复确认页必须**再显示一次**的"运维者可见"明示。
// 单一来源:确认页的预览文案与判据读同一份(像 filterSummary() 那样"UI 与自测读同一句话")。
const char* restoreVisibilityNotice();

// ================================================================ 六、第 2 层交互式启动前清单

struct ChecklistItem {
    std::string keyPath;
    std::string packagedValue;  // 包内原值
    std::string localValue;     // 本机原值
    std::string suggestedValue; // 建议值(层 2 = 建议;用户可改写)
    std::string question;       // 提问点(要用户决定什么)
    // ---- 用户交互结果(可确认 / 可改写)----
    bool decided = false;
    bool accepted = false;      // 用了建议值
    bool rewritten = false;     // 用户手写成了别的值
    std::string chosenValue;    // 最终要写的值(accepted ⇒ suggestedValue)
    // ---- 启动闸门(C-14 裁定 (a):与 startServer 同源的三项)----
    bool blocksLaunch = false;
    std::string blockReason;
};

struct RestoreChecklist {
    std::vector<ChecklistItem> items;
    std::string headline;
    bool empty() const { return items.empty(); }
    bool allDecided() const;
    int undecidedCount() const;
};

// 从三层计划 + 归属判定 + 核心文件交接构造启动前清单(逐项可确认/可改写)。
RestoreChecklist buildRestoreChecklist(const RestorePlan& plan,
                                       const std::vector<std::string>& coreFileMissing,
                                       const std::string& coreFileName);

// 逐项确认/改写。keyPath 不在清单里 ⇒ false(不许凭空加项)。
bool decideChecklistItem(RestoreChecklist& c, const std::string& keyPath,
                         const std::string& value, bool acceptSuggested);

// "全部按建议值"一次确认(仍逐项留痕;空值项不算决定成功 ⇒ fail-closed)。
bool decideAllChecklistItems(RestoreChecklist& c);

// 确认后真正要写回的值(点分键路径 → 值文本)。
std::vector<std::pair<std::string, std::string>> checklistWrites(const RestoreChecklist& c);

// 启动闸门:还有未决定的**启动必需项** ⇒ 拦住启动,并给**明确原因**(§B10.0 第 2 层)。
struct LaunchGateResult {
    bool allow = false;
    std::string reason;     // 不许启动时的明确原因(例:"本机没有可用的 Java")
    bool needsChecklist = false;
};
LaunchGateResult checkLaunchGate(const RestoreChecklist& c);

// ================================================================ 七、启动前置校验(与 startServer 同源)

// 事实由调用方喂(从 CCGSLServerManager/文件系统读)——本层不碰盘。
struct PreStartFacts {
    std::string coreFileName;
    bool coreFileExists = false;
    std::string javaPath;
    bool javaExists = false;
    bool eulaAccepted = false;
    bool needsEula = true;             // 代理端/基岩版不需 EULA(CoreProfile::needsEula)
    bool forgeInstallerRunning = false;
    bool coreIsForgeInstaller = false;
};
struct PreStartCheck {
    bool ok = false;
    std::vector<std::string> missing;  // 每项的**原因**(与 startServer 的返回串同源)
    std::string summary;
};
// 与 core/CCGSLServerProcessStart.cpp:60-116 的判定**同源**:文案逐字一致,
// 不另写一套(本仓纪律:"抄一份的下场是两处漂",core/CCGSLBackupFilter.h:13-15)。
PreStartCheck restorePreStartCheck(const PreStartFacts& f);

// ================================================================ 八、P8 改名归因

enum class BackupAttributionKind {
    SameServer,          // 同一台(名字相同 + 身份一致)
    RenamedSameServer,   // 同一台(名字变了,server_id 一致)⇒ **不误判为另一台**
    OtherServer,         // 明确是另一台(两边 server_id 都登记了且不同)
    UnknownIdentity,     // 身份不可判(包内没登记 server_id,名字也不匹配)
};

struct BackupAttribution {
    BackupAttributionKind kind = BackupAttributionKind::UnknownIdentity;
    bool sameServer = false;
    bool needsUserDecision = false;  // ⇒ 第 2 层(不静默选择)
    std::string reason;              // 人话(用户可见)
    std::string detail;              // 判据细节(键名级的依据,不含值以外的敏感物)
    std::string identitySource;      // "server_id" / "name" / "former_name" / "none"
};

// 归属判定(SPEC §B12.6 + §B11 判据 9a-9f)。
//   · 包内 server_id 非空 且 == 本机 server_id ⇒ 同一台(名字不同 ⇒ RenamedSameServer)
//   · 两边 server_id 都非空 且 不同 ⇒ OtherServer + needsUserDecision(第 2 层)
//   · 名字相同 但 server_id 不一致 ⇒ 名字冲突 ⇒ needsUserDecision(不静默选择)
//   · 包内没登记 server_id ⇒ 退化到名字:当前名 ∪ 曾用名命中 ⇒ 同一台(改名)
//   · 都不命中 ⇒ UnknownIdentity + needsUserDecision
BackupAttribution attributeBackupToServer(const std::string& manifestServerId,
                                          bool manifestServerIdRegistered,
                                          const std::string& manifestServerName,
                                          const std::string& localServerId,
                                          const std::string& localServerName,
                                          const std::vector<std::string>& localFormerNames,
                                          const std::string& targetServerName);

// **新建**服务器(恢复为新服务器 / 空设备)时的身份判定:包内 server_id 能不能直接沿用?
//   用户已经**显式选择**"恢复为新服务器" ⇒ 身份不是"不可判",不必再问一遍;
//   但两种情况仍然要问/要说清:
//     ① 包内登记了 server_id,而**本机另一台**服务器已占用同一个 id(真冲突,不许静默);
//     ② 包内没登记 server_id(旧包)⇒ 沿用"未登记"这个事实,**绝不新造**一个 id。
struct NewServerIdentity {
    bool adoptPackagedId = false;   // 沿用包内 server_id
    bool needsUserDecision = false; // ⇒ 第 2 层(用户确认)
    std::string reason;
};
// localIds:本机**其它**服务器的 (名字, server_id)(只用于查"同一个 id 被别人占了")。
NewServerIdentity decideNewServerIdentity(const std::string& manifestServerId,
                                          bool manifestServerIdRegistered,
                                          const std::vector<std::pair<std::string, std::string>>&
                                              localIds);

// 卡片分组用:这条云端记录算不算"这台服务器的备份"(当前名 ∪ 曾用名)。
bool backupRecordBelongsToServer(const std::string& recordServer,
                                 const std::string& currentName,
                                 const std::vector<std::string>& formerNames);

// 未归属的备份名(在别的设备改过名 / 本机别名表丢了,§B11 判据 9c:不许静默消失)。
std::vector<std::string> unassignedBackupNames(const std::vector<std::string>& recordServers,
                                               const std::string& currentName,
                                               const std::vector<std::string>& formerNames);

// "一键归到这台服务器"(§B11 判据 9d):把旧名 append 进 extra_data.server_names[]。
// 幂等(已在里面就不重复 append);oldName 等于当前名 ⇒ 不记(那不是"曾用名")。
bool appendFormerServerName(ccgsl::json& serverConfig, const std::string& oldName);

// 同一件事,但直接作用在 **extra_data 对象**上(改名路径用:那里拿到的是
// ServerConfig.extraData,不是整份配置)。currentName 用来挡"把当前名当曾用名记"。
bool appendFormerServerNameInExtraData(ccgsl::json& extraData, const std::string& oldName,
                                      const std::string& currentName);

// 从配置里读曾用名表(数组;非数组/缺失 ⇒ 空)。
std::vector<std::string> readFormerServerNames(const ccgsl::json& serverConfig);

// 用户可见的归属一句话(报告/弹窗共用;不含凭据)。
std::string backupAttributionText(const BackupAttribution& a, const std::string& manifestServerName,
                                  const std::string& targetServerName);

// ================================================================ 九、恢复运行的汇总结果

struct RestoreRunSummary {
    bool ok = false;
    std::string targetServerName;
    bool targetWasNewServer = false;
    long long entries = 0;
    int parts = 0;
    std::string attributionLine;
    std::vector<std::string> auditLines;      // 第 1 层:自动补齐了什么(原值 → 新值 + 依据)
    std::vector<std::string> checklistLines;  // 第 2 层:需要用户确认的项
    std::vector<std::string> rejectedLines;   // 拒绝落地(非白名单 / 凭据形状)
    std::vector<std::string> coreFileLines;   // 缺失核心文件的报告
    std::vector<std::string> problems;        // 校验问题(响亮)
    bool needsUserChecklist = false;
    bool coreFileHandoffNeeded = false;
    bool crossDeviceUnverified = true;
};

// 三段可见记录(§B10.3)的落地文案:恢复了什么 / 自动补齐了哪几项 / 需要你确认什么。
std::string restoreVisibleRecordText(const RestoreRunSummary& s);

// ================================================================ 十、落盘路径的判定(单一来源)

// 解压产物里的一条相对路径**该落到哪里**。为什么必须抽成纯函数:
//   打包有**两条路**,同样一棵 serverconfig 树写出**两种路径形状** ——
//     单卷:serverconfig/<源名>/CCGSLServerConfig.json(带前缀,见 CCGSLCloudBackup.cpp 的 collectDir)
//     多卷:CCGSLServerConfig.json(只有末段,见 CCGSLCloudParts.cpp 的 Collector::walk 传 rel="")
//   而恢复侧原来按"路径字面"落地 ⇒ 多卷包的那份配置落进了**服务器目录**
//   (SPEC 口径:用户服务器文件夹是 CCGSL 的零写入区),单卷包被套成
//   serverconfig/<新名>/<源名>/…(应用读的是 serverconfig/<新名>/CCGSLServerConfig.json)。
//   两条都让"第 1 层自动补齐"**没有落盘**,而可见记录照旧按计划写出"已补齐"—— 文案与落盘打架。
// 判定只认路径形状、不认盘上状态 ⇒ 可以在 macOS 上直接跑红/绿。
struct RestoreLandingPlan {
    enum class Area {
        ServerDir,            // 落进 <serverDir>/<rel>
        PerServerConfigDir,   // 落进 serverconfig/<目标名>/<rel>(**不是**服务器目录)
    };
    Area area = Area::ServerDir;
    std::string rel;                 // 所属 Area 内的相对路径(已归一:反斜杠→正斜杠)
    // true ⇒ 这一条正是"每服务器配置本体",必须走 P6 的三层合并(绝不整份覆盖);
    // 同目录下的其它文件(false)按原样落地。
    bool perServerConfigBody = false;
};

// rel 是**解压产物相对路径**(可带 serverconfig/ 前缀,也可以只有末段)。
RestoreLandingPlan planRestoreLanding(const std::string& rel);

// 每服务器配置本体的文件名(单一来源:打包侧的末段判定、恢复侧的三层合并判定都读它)。
const char* perServerConfigFileName();

} // namespace cloud

using cloud::appendFormerServerName;
using cloud::appendFormerServerNameInExtraData;
using cloud::attributeBackupToServer;
using cloud::BackupAttribution;
using cloud::BackupAttributionKind;
using cloud::backupAttributionText;
using cloud::backupRecordBelongsToServer;
using cloud::buildCoreFileHandoff;
using cloud::buildRestoreChecklist;
using cloud::cancelRestoreRun;
using cloud::checkCoreFileHandoffGate;
using cloud::checkHardConstraint1Order;
using cloud::coreFileHandoffActionLabel;
using cloud::checkHardConstraint2ExplicitRegistration;
using cloud::checkLaunchGate;
using cloud::checkRecoveredFilesSurviveRestoreFailure;
using cloud::ChecklistItem;
using cloud::checklistWrites;
using cloud::classifyRestorePayload;
using cloud::CoreFileHandoff;
using cloud::decideAllChecklistItems;
using cloud::decideChecklistItem;
using cloud::decideNewServerIdentity;
using cloud::NewServerIdentity;
using cloud::enterRestoreStep;
using cloud::existingInstallRepairFlowName;
using cloud::restoreVisibilityNotice;
using cloud::HandoffGateResult;
using cloud::HardConstraintResult;
using cloud::kRestoreStepCount;
using cloud::LaunchGateResult;
using cloud::perServerConfigFileName;
using cloud::planRestoreLanding;
using cloud::RestoreLandingPlan;
using cloud::PreStartCheck;
using cloud::PreStartFacts;
using cloud::readFormerServerNames;
using cloud::RestoreChecklist;
using cloud::restoreClassificationReportText;
using cloud::RestoreFileClassification;
using cloud::RestorePackageVerification;
using cloud::RestorePartInput;
using cloud::restorePreStartCheck;
using cloud::RestoreRunState;
using cloud::RestoreRunSummary;
using cloud::RestoreStep;
using cloud::RestoreStepDecision;
using cloud::RestoreStepMapEntry;
using cloud::restoreStepMap;
using cloud::restoreStepName;
using cloud::restoreStepSpecRef;
using cloud::RestoreTargetFacts;
using cloud::restoreVisibleRecordText;
using cloud::RollbackSafetyFacts;
using cloud::unassignedBackupNames;
using cloud::verifyRestorePackage;

} // namespace ccgsl
