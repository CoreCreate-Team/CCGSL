/*
 * CCGSL - CoreCreateGameServerLauncher
 * Per-server scheduled tasks. 60s cron tick + output pattern matching.
 * Semantics fix kept: last_run=0 now fires on the current minute match.
 */
#pragma once

#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <atomic>

#include "nlohmann/json.hpp"
#include "CCGSLServerManager.h"

namespace ccgsl {

using json = nlohmann::json;

class CCGSLScheduler
{
public:
    static CCGSLScheduler& instance();

    json tasks(const std::string& serverName) const;
    std::string saveTasks(const std::string& serverName, const json& tasks);
    std::string validateTask(const json& task) const;
    std::string cronNextRun(const std::string& expr) const; // "yyyy-MM-dd HH:mm" or ""
    // 任务下次执行时间(cron/interval/once 通用;已执行的 once 返回 "已执行")。
    std::string nextRun(const json& task) const;

private:
    CCGSLScheduler();
    ~CCGSLScheduler();

    void tick();
    void onServerOutput(const std::string& name, const std::wstring& text,
                        const ServerInstanceToken& sourceToken);
    void executeTask(const std::string& serverName, const json& task, const std::string& reason);

    mutable std::mutex m_mutex;
    std::map<std::string, json> m_cache;
    std::map<std::string, ServerInstanceToken> m_cacheTokens;
    std::thread m_thread;
    std::atomic<bool> m_stop{ false };
};

} // namespace ccgsl
