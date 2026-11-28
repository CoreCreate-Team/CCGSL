/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档自动备份调度:独立 tick 线程(SPEC 第 11 节冻结接口)。
 *
 * 线程模型照 core/CCGSLScheduler.cpp:76-97:
 *   · 单条线程 + 每 tick **total** —— 任何异常都在 tick 内落地成日志,
 *     绝不允许逃逸(detached/工作线程里逃逸 = std::terminate 整个进程);
 *   · 停止 = 标志位 + join(不 detach,退出时干净收尾)。
 *
 * 触发(两者都配时以「每 N 分钟」为准):
 *   · dailyAt "HH:MM":当天还没跑过且已过该时刻 ⇒ 触发。开启时(空日期)会把
 *     "今天已跑"标记写成本日,避免"刚启用就立刻补跑一次"的意外;
 *   · intervalMinutes > 0:距上次运行 ≥ N 分钟 ⇒ 触发;首次启用同样先记时间戳,
 *     不会刚开就立刻跑。
 *
 * 触发时必须满足(SPEC 第 8 节验收):
 *   1) 未登录 ⇒ 跳过并把原因写进 lastRunText(不静默);
 *   2) 正在跑 ⇒ 跳过(不可重入);
 *   3) 跑完把结果写进历史(CloudBackupStore)与 lastRunText;
 *   4) 成功后按 keepCount 滚动删除最旧的(走 CloudBackupStore::deleteOnServer)。
 */
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "CCGSLBackupFilter.h" // BackupSelection

namespace ccgsl {
namespace cloud {

struct AutoBackupConfig {
    bool enabled = false;
    std::string dailyAt = "04:00";
    int intervalMinutes = 0;
    int keepCount = 7;
    std::vector<std::string> servers;
    BackupSelection sel;
};

class CloudScheduler
{
public:
    static CloudScheduler& instance();

    // 幂等:已在跑就是 no-op。
    void start();
    // 停线程并 join(幂等)。
    void stop();

    AutoBackupConfig config() const;
    bool setConfig(const AutoBackupConfig& cfg);

    std::string lastRunText() const;
    std::string nextRunText() const;

    // 额外(非冻结接口):手动触发一次(与定时触发同一条路径,自测/UI 可用)。
    // 返回 false 表示这次没跑(未启用/未登录/正在跑),error 给原因。
    bool triggerNow(std::string& error);
    bool runInProgress() const;

    // **仅自测**:在一次 runOnce 的执行体内注入一个"会抛"的钩子 —— 用来钉住
    // "任何异常都不许逃逸 tick 线程"这条硬约束(SPEC 第 11 节)。生产路径永不设置。
    void setTestRunFaultInjector(std::function<void()> injector);

private:
    CloudScheduler() = default;
    ~CloudScheduler();
    CloudScheduler(const CloudScheduler&) = delete;
    CloudScheduler& operator=(const CloudScheduler&) = delete;

    void loop();
    void tick();
    // 实际执行一次(调用方保证已在触发条件内);返回是否真的跑了备份。
    bool runOnce(const std::string& reason);
    // keepCount 滚动删除(只删服务端成功删掉的那些的本地记录)。
    void enforceKeepCount(const std::string& server, int keepCount,
                          std::vector<std::string>& notes);
    void persistLastRun(const std::string& text);

    mutable std::mutex m_mutex;
    AutoBackupConfig m_config;
    std::thread m_thread;
    std::atomic<bool> m_stop{ false };
    std::atomic<bool> m_running{ false };
    std::function<void()> m_faultInjector; // 仅自测(见 setTestRunFaultInjector)
};

} // namespace cloud

using cloud::AutoBackupConfig;
using cloud::CloudScheduler;

} // namespace ccgsl
