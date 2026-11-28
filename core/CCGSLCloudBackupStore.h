/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档:本地历史 + 自动备份配置落盘(独立文件,SPEC 第 11 节冻结接口)。
 *
 * 落盘位置:**dataPath("CCGSL/cloud_backups.json")**
 * 为什么是这个位置(定一个并写清理由):
 *   1) **不许进 scheduler_config.json**:那个文件是 CCGSLScheduler::saveTasks()
 *      的**整文件重写**产物({"tasks": ...})——第二个顶层键会在下一次保存
 *      (删除计划任务 / tick 落 last_run)时被静默冲掉;而且它的 60s tick
 *      遍历的正是那份 tasks 数组,放进去就等于"云备份记录会被当计划任务执行"。
 *      这与 core/CCGSLAiTaskStore.h:8-14 记的是同一个坑,所以同样独立成文件。
 *   2) **不是每服务器文件**:云备份历史是**全局一份**(云存档页要跨服务器列表、
 *      keepCount 滚动删除也是按服务器名字段筛),自动备份配置同样全局一份
 *      (一个日程 + 一个服务器名清单)。放进 serverconfig/<name>/ 会变成 N 份
 *      互相打架的副本。
 *   3) CCGSL/ 本就是"应用自己的状态"所在(CCGSL/Logs、CCGSL/Downloads、
 *      CCGSL/AI、C1 的 CCGSL/cloud_account.bin),与用户服务器目录解耦。
 *
 * 写盘:整文件原子写(同目录临时文件 + MoveFileExW REPLACE_EXISTING)。
 * 线程模型:UI 线程读、tick 线程与上传线程写 —— 全部走 m_mutex,
 * 与 CCGSLAiTaskStore 同一套「锁内读写 + 锁内落盘」。
 */
#pragma once

#include <mutex>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"
#include "CCGSLCloudDeleteResult.h"

namespace ccgsl {
namespace cloud {

using json = nlohmann::json;

struct CloudBackupRecord {
    std::string id;
    std::string name;
    std::string server;
    std::string state;
    std::string createdAt;
    long long sizeBytes = 0;
    std::string sha256;
    // 多分卷(SPEC §16):分卷数与该份备份里已 ready 的分卷数。
    // 单卷备份(旧路径)是 partCount<=1 / partsReady<=1;UI 用它们决定是否显示
    // "3/5 卷就绪"这类进度。**只读投影**,不参与任何决策。
    int partCount = 0;
    int partsReady = 0;
};

class CloudBackupStore
{
public:
    static CloudBackupStore& instance();

    // 本地缓存的全部记录(新→旧按 createdAt 字段字符串倒序,缺时间戳的排最后)。
    std::vector<CloudBackupRecord> list() const;

    // GET /backups?limit=200 → 覆盖本地缓存并落盘。
    bool refreshFromServer(std::string& error);

    // PATCH /backups/{id}(改名 1..80 字符)与 DELETE /backups/{id};成功后同步本地。
    bool renameOnServer(const std::string& id, const std::string& newName, std::string& error);
    bool deleteOnServer(const std::string& id, std::string& error,
                        CloudDeleteReceipt* receipt = nullptr);

    // 本地增改 / 删除(不触网;runBackup 成功后用它落历史)。
    bool upsertLocal(const CloudBackupRecord&);
    bool removeLocal(const std::string& id);

    // 单条查询(找不到返回 false)。
    bool find(const std::string& id, CloudBackupRecord& out) const;

    // 最近一次成功删除时,服务端 DELETE 响应里的 `note` 原文(无则空串)。
    // 用途(SPEC 第 11 节增量修订):localdisk 后端是真删、空间真释放;pan123
    // 后端只是移进回收站 —— UI 要显示服务端给的原话,空串时才回退文档级提示。
    std::string lastDeleteNote() const;
    // done / pending / unknown; do not display the token itself to users.
    std::string lastRemoteDeleteState() const;

    // 该服务器的记录(新→旧):keepCount 滚动删除按它挑最旧的。
    std::vector<CloudBackupRecord> listByServer(const std::string& server) const;

    // 独立文件路径(判据/自测用)。
    static std::string filePath();

    // ---- 自动备份配置(与历史同文件的不同顶层键,见文件头说明) ----
    json autoConfig() const;
    bool setAutoConfig(const json& cfg);
    // 调度结果落盘:上次触发时间/文本/当日标记(DDailyAt 的一天一次判定)。
    bool setLastRun(long long atMs, const std::string& text, const std::string& dailyDate);
    std::string lastRunText() const;
    long long lastRunAtMs() const;
    std::string lastRunDailyDate() const;

private:
    CloudBackupStore() = default;

    json loadLocked() const;
    bool saveLocked(const json& root) const;

    mutable std::mutex m_mutex;
    std::string m_lastDeleteNote; // 见 lastDeleteNote()
    std::string m_lastRemoteDeleteState = "unknown";
    // ⚠ 第 16 次构建:这里曾经有一个 `m_lastTrashedBytes`,由 `DELETE /backups/{id}` 的
    // 回执填充 —— 而那个端点**从不发 `trashedBytes`**(它只在 `/api/v1/me` 的 meResponse),
    // 且该字段**没有任何访问器**(写进去没人读的死字段)。已整体删除。
};

} // namespace cloud

using cloud::CloudBackupRecord;
using cloud::CloudBackupStore;

} // namespace ccgsl
