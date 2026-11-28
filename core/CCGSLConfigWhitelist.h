/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档 · CCGSL 侧配置的**备份白名单** + **三层补齐**(SPEC P6)
 *
 * 用户原话:"让用户重新映射或者自动补齐环境,或者保持默认" ⇒ 本文件把这句话落成
 * 三层的**可判据**分派(见下),并把「哪些 CCGSL 配置进包、哪些绝不进包」写成
 * **表**(不是散文),供打包路径与判据共用同一份。
 *
 * ## 一、白名单(要备份什么 / 不备份什么)
 * 表 = ccgslConfigKeyTable();三个判定:
 *   - BackUp     : 进包(每一条都写清"为什么它是**可携带**的")
 *   - NeverBackUp: 绝不进包(机器相关路径 / 本机记账 / 运行期状态 / 凭据类)
 *   - **未登记键 = 默认拒绝**(白名单语义):表里没有的键一律不进包,并记进审计。
 * 凭据(令牌/口令/密钥)另有一条**形状级**兜底:任何键名命中 secret 形状、或任何
 * 字符串值出现 `token=`/`Bearer ` 这类形态 ⇒ 判为违规(负向断言 = "令牌不进包")。
 *
 * ## 二、三层补齐(用户原话的逐项落地)
 *   第 0 层 保持默认 KeepDefault:包内没有这一项 ⇒ 保持本机默认值,**不猜、不问、不写**。
 *   第 1 层 自动补齐 AutoFill  :**只覆盖"能用本机既有信息或建目录完成"的项**
 *                                (本机已存在的路径 / 本机全局设置里登记的 JDK)。
 *                                每一项都留审计:补齐了什么、依据是什么、原值是什么。
 *   第 2 层 用户重映射 UserRemap:需要用户决定的项 ⇒ 出**启动前清单**,逐项确认/改写。
 *                                `needsUserDecision=true` 必须为真(判据钉住:
 *                                需要用户决定的项**不许**被静默按默认处理)。
 *
 * ## 三、硬边界(SPEC §Σ.9 的裁定;不要在这三层里找核心游戏文件)
 * 核心 jar 本体 / `libraries/` / `versions/` **不属于**"自动补齐"范围(与 §B10.1
 * "不自动静默下载或安装任何东西"一致)。它们只有三条路:
 *   ① 按包内清单落地**同名**文件(包里有就落,清单里没有就不落);
 *   ② **检测并响亮报告**缺失;
 *   ③ 交给 CCGSL **既有的服务器安装/修复流程**,且**必须由用户显式触发**
 *      (可见、可取消、有预确认清单)。
 * 由 classifyRestoreSubject() + coreFileBoundaryContract() 钉住:核心文件在这三层里
 * **一层都查不到**,判据会红。
 *
 * ## 四、已验证范围(不许升格)
 * "恢复完直接启动"的**已验证范围仅限同一台机器 / 同一服务器目录**(核心文件本就在
 * 本地、恢复只覆盖同名文件);**跨设备未验证**。因此本层的第 2 层(用户重映射)在
 * 跨设备时是**必经路径**,不许写成"换设备也能直接启动"。
 *
 * 本文件是**纯逻辑**(不 include winrt/Windows/<filesystem>)⇒ 判据在 macOS 上跑。
 */
#pragma once

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "CCGSLJsonSafe.h"
#include "nlohmann/json.hpp"

namespace ccgsl {
namespace cloud {

// ---------------------------------------------------------------- 白名单

enum class ConfigKeyDecision { BackUp, NeverBackUp };

struct ConfigKeyRule {
    const char* keyPath;   // 点分路径:"name" / "extra_data.backup_content"
    ConfigKeyDecision decision;
    const char* reason;    // 人话(可显示;不含凭据)
    const char* source;    // 依据出处(代码事实优先)
};

// 表(单一来源:打包投影、恢复拒绝、判据都读它)。count 出参 = 表长。
const ConfigKeyRule* ccgslConfigKeyTable(std::size_t& count);

// 某个键(点分路径)的判定。表里没有 ⇒ NeverBackUp + "未登记键(白名单默认拒绝)"。
ConfigKeyRule ccgslConfigKeyDecision(const std::string& keyPath);

// 键名/值是否命中**凭据形状**(令牌、口令、密钥……)。纯形状判定,不看白名单。
// 判据与打包闸门共用这一份(抄一份就漂)。
bool looksLikeSecretKeyName(const std::string& keyName);
bool looksLikeSecretValue(const std::string& value);

struct ConfigProjectionResult {
    ccgsl::json projected = ccgsl::json::object(); // 只含白名单键(嵌套只在该层投影)
    std::vector<std::string> backedUpKeys;         // 实际进包的键(审计)
    std::vector<std::string> droppedKeys;          // 被白名单挡下的键(审计;不含值)
    std::vector<std::string> secretKeys;           // 命中凭据形状的键(响亮;不含值)
};

// 把每服务器配置投影成"可进包的那一份"。
//   - 只保留白名单里 decision==BackUp 的键;extra_data 只保留它下面登记的键;
//   - **值原样**带过去(不做脱敏改写:该丢的整条丢,免得留下半截值);
//   - 审计里**只写键名**,不写值(值可能是凭据)。
ConfigProjectionResult projectServerConfigForBackup(const ccgsl::json& serverConfigJson);

// 一般化的"这份 JSON 里有没有凭据形状"(递归;数组/嵌套对象都查)。
// 用途:① 投影后的负向断言;② 包内清单的负向断言(见 CCGSLBackupManifest.h)。
struct SecretScanResult {
    bool ok = true;
    std::vector<std::string> violations; // 形如 "extra_data.cloud_token(键名形状)";不回显值
};
SecretScanResult scanJsonForSecrets(const ccgsl::json& root,
                                    const std::string& where = std::string());

// 负向断言的**唯一入口**:投影里不许出现令牌/口令(键名形状 + 值形状)。
// 失败即"这一份配置不许进包"(fail-closed,与既有凭据闸门同一纪律)。
SecretScanResult auditNoSecretsInConfigProjection(const ccgsl::json& projected);

// 打包路径的入口:把一份**每服务器配置的原文**变成"可进包的那一份"。
//   ok=true  :原文是合法对象 ⇒ text = 白名单投影后的 JSON(dump(2),确定性);
//   ok=false :原文读不出来(非法 JSON / 根不是对象)⇒ text **原样保留**,
//             error 写清原因。**为什么不拒绝整个备份**:配置坏了是用户本来就该看到的
//             问题,不该连带让他备份不了世界存档;原样进包的字节仍要过既有的凭据闸门
//             (fail-closed),而审计里会响亮记下"这一条没做白名单投影"。
struct ConfigEntryProjection {
    bool ok = false;
    std::string text;                          // ok=false 时 = 原文
    std::vector<std::string> backedUpKeys;
    std::vector<std::string> droppedKeys;      // 含"未登记键(默认拒绝)"
    std::vector<std::string> secretKeys;       // 命中凭据形状的键(不含值)
    std::string error;                         // ok=false 时的原因(响亮)
    std::string auditLine() const;             // 一行审计(给日志;不含值)
};
ConfigEntryProjection projectServerConfigTextForBackup(const std::string& originalText);

// ---------------------------------------------------------------- 三层补齐

enum class RestoreLayer {
    KeepDefault, // 第 0 层:保持默认(不猜、不问、不写)
    AutoFill,    // 第 1 层:自动补齐(本机既有事实/建目录;留审计)
    UserRemap,   // 第 2 层:用户重映射(启动前清单逐项确认/改写)
};

const char* restoreLayerName(RestoreLayer layer); // 用户可见的名字(人话)

// 本机既有事实(调用方喂;本层不碰文件系统 ⇒ macOS 可判)。
// **"本机既有信息"就是这一份**:自动补齐只允许用这里的事实或"建目录"来完成,
// 不许猜(猜出来的路径比缺失更难查)。
struct LocalFacts {
    // 本机已存在的路径(文件或目录;UTF-8、可带反斜杠,判定时归一)。
    std::vector<std::string> existingPaths;
    // 全局设置里登记的**本机** JDK 路径(空 = 没有这个事实)。
    std::string registeredJavaPath;
    // 目标服务器目录 / 其 serverconfig 目录在不在(建目录是第 1 层允许的动作)。
    bool serverDirExists = false;
    bool serverConfigDirExists = false;
    // 本机这台服务器**已经**有的 server_id / 名字 / 是否已有自己的 backup_content;
    // 以及它现在用的 java_path / 外部控制器目录(空 = 没有)。
    std::string localServerId;
    std::string localServerName;
    bool localHasBackupContent = false;
    std::string localJavaPath;
    std::string localExternalDir;
    // 本机这台服务器配置里**已有的值**(点分键路径 → 值文本)。用途:
    //   ① 审计留痕要写"原值是什么"(用户能看到这一项原来是什么、被补成了什么);
    //   ② "本机已有可用值"这类判定读它(补齐 ≠ 覆盖别的东西)。
    std::vector<std::pair<std::string, std::string>> localValues;
    bool pathExists(const std::string& p) const;
    std::string localValueOf(const std::string& keyPath) const; // 空 = 本机没有这一项
};

struct RestoreItemPlan {
    std::string keyPath;
    RestoreLayer layer = RestoreLayer::KeepDefault;
    bool needsUserDecision = false; // layer==UserRemap ⇒ 必须 true
    bool writesValue = false;       // 真会写盘(层 1 自动;层 2 用户确认后)
    std::string packagedValue;      // 包内原值(空 = 包内没这一项)
    std::string localValue;         // 本机现值
    std::string proposedValue;      // 建议落地值(层 2 = 建议值,用户可改写)
    std::string evidence;           // 层 1:依据是什么;层 2:要用户决定什么
};

struct RestorePlan {
    std::vector<RestoreItemPlan> items;
    std::vector<std::string> auditLines;     // 层 1 的审计留痕(用户可见)
    std::vector<std::string> checklistLines; // 层 2 的启动前清单(逐项确认/改写)
    std::vector<std::string> rejectedKeys;   // 包内出现**非白名单**键 ⇒ 拒绝落地并响亮
    std::vector<std::string> coreFileReports;// 硬边界:核心文件(缺失/交既有流程)
    bool needsUserChecklist() const { return !checklistLines.empty(); }
    const RestoreItemPlan* find(const std::string& keyPath) const;
};

// 分派:包内投影(packaged,即 projectServerConfigForBackup 的产物)+ 本机事实 ⇒ 逐项三层。
RestorePlan planCcgslConfigRestore(const ccgsl::json& packaged, const LocalFacts& facts);

// 一项的判定结果(层 + 建议值 + 依据/提问点)。
struct RestoreDecision {
    RestoreLayer layer = RestoreLayer::KeepDefault;
    bool needsUserDecision = false;
    std::string proposedValue; // 层 1 = 补齐后的值;层 2 = 建议值(用户可改写)
    std::string evidence;      // 层 1 = 依据;层 2 = 要用户决定什么
};

// "该项该走哪层"的**单一判定**(planner 与 checker 都走它,不许两处各写一套)。
//   packagedPresent = 包内有没有这一项。
// 三层语义(判据逐条断言):
//   第 0 层:本机已经有可用值,或包内没有且本机不需要这一项 ⇒ **保持默认**(不猜不问不写)。
//   第 1 层:包内有值且**本机既有事实**支持它(本机已存在那个路径 / 本机登记的 JDK),
//           或包内没有但**本机既有信息能补齐** ⇒ 自动写 + 审计留痕。
//   第 2 层:需要用户决定的项(机器相关路径在本机没有对应事实、且补不出来;身份/映射;
//           覆盖用户既有选择)⇒ 启动前清单逐项确认/改写。
RestoreDecision requiredRestoreDecision(const std::string& keyPath, bool packagedPresent,
                                        const ccgsl::json& packaged, const LocalFacts& facts);

// 会红的断言:需要用户决定的项**不许**被静默按默认处理。
// 做法:对表里每个键重新算 requiredRestoreLayer,凡是 UserRemap 的,
// 计划里必须是 UserRemap + needsUserDecision=true + 有清单行;否则 problem 非空。
bool checkNoSilentDefaultForUserDecisions(const RestorePlan& plan, const ccgsl::json& packaged,
                                          const LocalFacts& facts, std::string& problem);

// ---------------------------------------------------------------- 硬边界:核心游戏文件

enum class RestoreSubject {
    PayloadFile,   // 走三层/清单落地的那一类
    CoreGameFile,  // 核心 jar / libraries/ / versions/ ⇒ **不在这三层里**
};

struct ClassifiedSubject {
    RestoreSubject subject = RestoreSubject::PayloadFile;
    const char* reason = "";
};

// 按包内路径分类。核心 jar = 包内**根级**的 *.jar(libraries/ versions/ 为前缀)。
ClassifiedSubject classifyRestoreSubject(const std::string& packageEntryPath);

// 核心文件的处置契约(§Σ.9):四条必须同时为真,判据逐条断言。
struct CoreFileBoundary {
    bool inThreeLayers = false;              // **不在**这三层里
    bool loudReport = true;                  // 检测并响亮报告
    bool handOffToExistingInstallFlow = true;// 交给既有安装/修复流程
    bool requiresExplicitUserTrigger = true; // 必须由用户显式触发
    bool visibleAndCancellable = true;       // 可见、可取消
    bool preConfirmList = true;              // 有预确认清单
};
CoreFileBoundary coreFileBoundaryContract();

// 响亮报告文案(缺了哪些核心文件 + 下一步交给谁 + 必须用户显式触发 + 可取消)。
// 只是文案:不含凭据、不承诺"自动下载"。
std::string coreFileHandoffNotice(const std::vector<std::string>& missingCoreFiles);

// 已落地的清单条目里,哪些属于核心游戏文件(P4 的核对入口)。
std::vector<std::string> coreGameFilesInManifestEntries(
    const std::vector<std::string>& packageEntryPaths);

} // namespace cloud

using cloud::auditNoSecretsInConfigProjection;
using cloud::classifyRestoreSubject;
using cloud::ConfigKeyDecision;
using cloud::ConfigKeyRule;
using cloud::ConfigProjectionResult;
using cloud::coreFileBoundaryContract;
using cloud::coreFileHandoffNotice;
using cloud::CoreFileBoundary;
using cloud::LocalFacts;
using cloud::planCcgslConfigRestore;
using cloud::RestoreLayer;
using cloud::RestorePlan;
using cloud::RestoreSubject;
using cloud::scanJsonForSecrets;

} // namespace ccgsl
