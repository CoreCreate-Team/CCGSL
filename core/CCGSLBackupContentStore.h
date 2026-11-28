/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档 · 每服务器「备份内容选择」的落盘适配层(SPEC §B8.3 / §B8.5 / §B8.6,P2)
 *
 * 这一层**只做文件这一侧的薄事**:① 读该服务器的 CCGSLServerConfig.json;
 * ② 读旧全局 CCGSL/cloud_backups.json 的**原文**;③ 决定要不要一次性回写。
 * 「有没有这一项 / 缺了怎么办 / 怎么合并成 BackupSelection / 旧 8 开关怎么翻成
 * 每服务器一份」全部在 core/CCGSLBackupFilter.h(纯逻辑,macOS 上可单编回归)——
 * 这里**不许**再写第二份规则(抄一份的下场是两处规则漂移,见 CCGSLBackupFilter.h:13-15)。
 *
 * 三条实现纪律(每一条都有判据/不变量盯着):
 *   1. **读 → 改 → 写**:只碰 extra_data.backup_content 这一项,extra_data 的其它键
 *      整份带过去(从零构造 ServerConfig 再写会静默丢掉用户的选择 —— SPEC §B8.3
 *      点名的唯一风险;不变量由 ccgsl::cloud::extraDataPreserved() 判定,
 *      CCGSLServerManager::writeServerConfig 里还有一条响亮告警)。
 *   2. **缺字段不是「全不选」**:读不到 backup_content 时 present=false,调用方
 *      走的兜底是"旧全局 auto.sel → SPEC 契约默认值"(§B8.6 / 判据 8④)。
 *   3. **旧文件损坏要响亮**:cloud_backups.json 解析失败时**一个字节都不写**,
 *      只按契约默认值跑,并把 detail 交出去显示(不静默清空用户选择)。
 *
 * ⚠ 本文件是 Windows 侧代码(用 ccgsl::readFileEx/writeFile 的宽路径实现),
 *   **不能在 macOS 上编译**。本批(P2)只做到"备好接线口",真正的调用点(备份页
 *   首次进页面时迁移、卡片保存勾选、自动备份调度读同一份)属于 UI/调度批次。
 */
#pragma once

#include <string>
#include <vector>

#include "CCGSLBackupFilter.h"       // 纯逻辑层(BackupContent / resolveBackupSelection / …)
#include "CCGSLCloudBackupStore.h"   // CloudBackupStore::filePath()(云备份文件位置的单一来源)
#include "CCGSLFileUtils.h"          // readFileEx / writeFile
#include "CCGSLServerConfigLoad.h" // 缺口修复:读取来源 / 可否回写(纯逻辑判定)
#include "CCGSLServerManager.h"      // readServerConfig / readServerConfigEx / writeServerConfig
#include "CCGSLServerManagerUtils.h" // perServerConfigPath

namespace ccgsl {
namespace cloud {

// 读该服务器当前的 backup_content。缺这一项 ⇒ present=false(**不是「全不选」**)。
inline BackupContent loadBackupContentForServer(const std::string& serverName, std::string& error)
{
    // ★ 缺口修复:走带来源的读取。磁盘上那份读不出来(回退拷贝)时把**响亮原因**
    // 交给调用方显示 —— 卡片的只读提示就是这条链路(以前这里是静默的)。
    const cloud::ServerConfigLoad load =
        CCGSLServerManager::instance().readServerConfigEx(serverName);
    BackupContent c = readBackupContentFromServerConfig(load.cfg, error);
    if (error.empty() && !load.allowWriteBack) {
        error = load.detail; // 磁盘那份读不出来(用的是回退拷贝):响亮说出来
    }
    return c;
}

// 旧全局 cloud_backups.json 的原文。为什么不用 readFile():
//   readFile() 把"打不开"和"空文件"都返回空串,而 §C-6 要求这两件事的行为不同
//   (缺失 ⇒ 没有旧数据可迁;损坏 ⇒ 响亮且不写)。readFileEx 能区分。
inline bool readLegacyCloudBackupsText(std::string& out)
{
    return readFileEx(CloudBackupStore::filePath(), out);
}

// 卡片上改选择时的**唯一**落盘入口:读 → 改 → 写。返回 false = 读/写失败。
// 内容与落盘一致时不写(applyBackupContentToServerConfig 返回 false)——
// 幂等与"两次迁移字节相同"都靠这一条。
inline bool saveBackupContentForServer(const std::string& serverName, const BackupContent& content,
                                       std::string& error)
{
    CCGSLServerManager& manager = CCGSLServerManager::instance();
    // ★ 缺口修复:磁盘上那份配置读不出来时**一个字节都不写**。
    //   读路径会回退到全局列表里的同一份拷贝 ⇒ 拿它去"读→改→写"就等于用回退内容
    //   覆盖用户那份磁盘文件(用户原始的损坏文件被静默换掉、失去修复机会)。
    const cloud::ServerConfigLoad load = manager.readServerConfigEx(serverName);
    if (!load.allowWriteBack) {
        error = load.detail.empty()
            ? std::string("这份配置读不出来;已拒绝写入(不用回退拷贝覆盖你的文件)")
            : load.detail;
        return false;
    }
    const json cfg = load.cfg;
    if (!cfg.is_object() || cfg.empty()) {
        error = "读不到该服务器的配置:" + serverManagerDetail::perServerConfigPath(serverName);
        return false;
    }
    json edited = cfg; // ★ 读 → 改 → 写(绝不从零构造)
    if (!applyBackupContentToServerConfig(edited, content)) {
        error.clear();
        return true; // 内容一字未变 ⇒ 不落盘
    }
    // 本函数唯一允许修改 backup_content;其余已有 extra_data 仍逐键严格保护。
    // 不能拿旧 backup_content 自身参加原值比较,否则已有选择永远无法再次保存。
    json preservationBaseline = cfg;
    if (preservationBaseline.contains("extra_data")
        && preservationBaseline["extra_data"].is_object()) {
        preservationBaseline["extra_data"].erase(kBackupContentKey);
    }
    std::string lost;
    if (!extraDataPreserved(preservationBaseline, edited, lost)) {
        // 到这里说明本函数自己破坏了不变量(只可能是我改错了)—— 响亮拒绝写,别静默丢数据。
        error = "内部不变量被破坏(extra_data 会丢:" + lost + "),已拒绝写入";
        return false;
    }
    if (!manager.writeServerConfig(serverName, edited)) {
        error = "写回每服务器配置失败:" + serverManagerDetail::perServerConfigPath(serverName);
        return false;
    }
    error.clear();
    return true;
}

// 解析该服务器的权威选择(必要时做**一次性**迁移)。
//   worldDirs:level-name 家族(留空 ⇒ 用 Minecraft 默认的 world/_nether/_the_end;
//             目录模式的选择不依赖它,只有迁移产物的可读投影会用到它)。
// 返回 false 只在"读/写配置失败"时(此时 error 非空)。
// **只在 needsPersist 为真时回写**(§C-6:迁移只在 backup_content 缺失时发生;
// 形状坏 ⇒ 只读,绝不覆盖用户的未知选择)。
inline bool resolveBackupSelectionForServer(const std::string& serverName,
                                            const std::vector<std::string>& worldDirs,
                                            SelectionResolution& out, std::string& error)
{
    CCGSLServerManager& manager = CCGSLServerManager::instance();
    // ★ 缺口修复:读取来源可见。磁盘配置读不出来时:
    //   ① **保留回退**(调用方仍拿到一份可用配置 ⇒ 卡片照常显示,应用不会因此不可用);
    //   ② 交出去的结果里带响亮文案 + allowWriteBack=false(**禁止回写**)。
    const cloud::ServerConfigLoad load = manager.readServerConfigEx(serverName);
    const json cfg = load.cfg;
    if (!cfg.is_object() || cfg.empty()) {
        error = "读不到该服务器的配置:" + serverManagerDetail::perServerConfigPath(serverName);
        return false;
    }
    std::string legacyText;
    readLegacyCloudBackupsText(legacyText); // 读不到 ⇒ 空串 = 没有旧数据
    MigrationInputs in = migrationInputsFromServerConfig(cfg);
    in.worldDirs = worldDirs;
    out = resolveBackupSelection(cfg, legacyText, in);
    if (!load.allowWriteBack) {
        markSelectionConfigUnreadable(out, load.detail);
    }
    if (!out.needsPersist) {
        return true; // 已经迁过 / 没有旧数据 / 形状坏 / 读不出来 ⇒ 一个字节都不写
    }
    error.clear();
    return saveBackupContentForServer(serverName, out.content, error);
}

// 旧全局文件是不是"读到了但坏了"(给 UI 用一句话提示;判定仍在纯逻辑层)。
inline bool legacyCloudBackupsUnreadable()
{
    std::string text;
    if (!readLegacyCloudBackupsText(text)) {
        return false; // 文件不存在:不是"坏了"
    }
    BackupSelection dummy;
    std::string detail;
    return readLegacyAutoSelection(text, dummy, detail) == LegacyAutoSelState::Unreadable;
}

} // namespace cloud

using cloud::loadBackupContentForServer;
using cloud::readLegacyCloudBackupsText;
using cloud::resolveBackupSelectionForServer;
using cloud::saveBackupContentForServer;

} // namespace ccgsl
