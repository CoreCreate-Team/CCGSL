/*
 * CCGSL - CoreCreateGameServerLauncher
 * AI 开服任务记录(任务中心可见 / 可取消 / 可清理,随服务器持久化)。
 *
 * 存于受保护的 serverconfig/<name>/ai_tasks.json(与 scheduler_config.json
 * 同目录、同一「每服务器配置」位置),顶层键 "ai_tasks"。
 *
 * 为什么不并进 scheduler_config.json(即为什么不扩展 CCGSLScheduler):
 *   1. CCGSLScheduler::saveTasks() 是**整文件重写**({"tasks": ...}) —— 第二个
 *      键会在下一次保存(删除计划任务 / tick 落 last_run)时被静默冲掉;
 *   2. 60s tick 遍历的正是那份 tasks 数组:如果把 AI 记录放进去,「AI 任务不会
 *      被调度器当计划任务执行」就只能靠"分支里记得跳过"这种约定;
 *      独立文件让它成为**结构性保证**。
 *   因此 core/CCGSLScheduler.{h,cpp} 零改动(逐字节未变)。
 *
 * 取消粒度(写清楚,不夸大):**步骤边界**。runner 在每步开始前与每步返回后查
 * 取消标志;正在进行的单个 MCP 工具调用**不中断**(例如正在进行的一次核心下载
 * 会跑完),之后不再启动下一步,任务落 cancelled。
 *
 * 线程模型:写侧在后台 worker 线程,读侧在 UI 线程;全部走 m_mutex,
 * 与 CCGSLScheduler 同一套「锁内读写 + 锁内落盘」的做法。
 */
#pragma once

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

class CCGSLAiTaskStore
{
public:
    static CCGSLAiTaskStore& instance();

    // 任务状态(落盘字符串,UI 侧映射为显示文本)。
    static constexpr auto kQueued = "queued";
    static constexpr auto kRunning = "running";
    static constexpr auto kCancelling = "cancelling";
    static constexpr auto kSucceeded = "succeeded";
    static constexpr auto kFailed = "failed";
    static constexpr auto kCancelled = "cancelled";

    // 建一条 queued 记录并立即落盘;返回任务 id(空串 = 写盘失败)。
    // payload 是执行依据(方案/操作卡的原始 JSON),供「重跑」用。
    std::string begin(const std::string& server, const std::string& kind,
                      const std::string& title, const json& payload);

    // 方案里的服务器名要等核心推荐之后才最终确定:归属变化时把记录改挂到
    // 新服务器的 ai_tasks.json(from == to 时什么都不做)。
    void rebind(const std::string& id, const std::string& from, const std::string& to);

    // 步骤推进(index 从 1 起;total = 总步数)。
    void setStep(const std::string& id, const std::string& server, int index, int total,
                 const std::wstring& step);

    // 收尾:ok=true → succeeded;ok=false → failed(error 为失败原因)。
    void finish(const std::string& id, const std::string& server, bool ok,
                const std::wstring& summary, const std::string& error);

    // 取消请求。有活 worker:置内存标志 + 状态落 cancelling(worker 收尾写
    // cancelled);无活 worker(重启后的残留):直接落 cancelled。
    // 返回 false 表示记录不存在。
    bool requestCancel(const std::string& id, const std::string& server);

    // worker 检查点:该任务是否已被请求取消。
    bool cancelled(const std::string& id) const;

    // 登记 / 注销「本进程里活着、正在跑这个任务」的 worker。
    // 注销之后 requestCancel 走"直接落 cancelled"那条路。
    void attachRunner(const std::string& id);
    void detachRunner(const std::string& id);

    // 某服务器的全部记录(新→旧)。载入时把上次进程留下的
    // queued/running/cancelling 僵尸记录改写成 failed(error=中断原因)。
    json list(const std::string& server);

    // 全部服务器的记录;servers 出参回填"记录里出现过的服务器名"
    // (含已不在服务器列表里的名字,免得历史记录凭空消失)。
    json listAll(std::vector<std::string>& servers);

    // 单条记录(找不到返回 null)。
    json get(const std::string& server, const std::string& id);

    // 清理:删除一条记录(任务中心「清除记录」)。返回 false = 没找到。
    bool remove(const std::string& server, const std::string& id);

    // 记录文件路径(判据/自测用;与 scheduler_config.json 同目录)。
    static std::string filePath(const std::string& server);

private:
    CCGSLAiTaskStore() = default;

    // 载入某服务器的记录并做僵尸清理(调用方持锁)。
    json loadLocked(const std::string& server);
    // 写回某服务器(调用方持锁)。
    bool saveLocked(const std::string& server, const json& records);
    // 取一条记录(调用方持锁;records 为出参)。
    bool findLocked(const std::string& server, const std::string& id, json& records,
                    size_t& index);

    mutable std::mutex m_mutex;
    std::map<std::string, json> m_cache;      // server → 记录数组
    std::set<std::string> m_live;             // 本进程活着的 worker 拥有的任务 id
    std::set<std::string> m_cancelRequested;  // 已被请求取消的任务 id
    uint64_t m_seq = 1;
};

} // namespace ccgsl
