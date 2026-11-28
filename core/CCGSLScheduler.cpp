#include "pch.h"
#include "CCGSLScheduler.h"

#include "CCGSLCommon.h"
#include "CCGSLCron.h"
#include "CCGSLFileUtils.h"
#include "CCGSLI18n.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerManagerUtils.h"
#include "CCGSLServerProcess.h"

#include <regex>

namespace ccgsl {

namespace {

// 计划任务配置:存于受保护的 serverconfig/<name>/scheduler_config.json
// (外部导入/自定义路径的服务器目录不可写入,统一放 serverconfig)。
// 路径拼装走 ServerManagerUtils 的单份 helper(目录名不再此处硬编码)。
std::string taskFilePath(const std::string& serverName)
{
    return ccgsl::serverManagerDetail::serverConfigFilePath(serverName,
                                                            "scheduler_config.json");
}

// 旧位置(上一版目录名 ServersConfig/ 与服务器目录内),读取时回退兼容。
std::string legacyTaskFilePath(const std::string& serverName)
{
    return ccgsl::serverRootDir() + "/" + serverName + "/scheduler_config.json";
}

std::string legacyConfigDirTaskFilePath(const std::string& serverName)
{
    return std::string(ccgsl::serverManagerDetail::kLegacyServersConfigDir) + "/" + serverName
        + "/scheduler_config.json";
}

json readTasks(const std::string& serverName)
{
    std::string content = readFile(taskFilePath(serverName));
    if (content.empty()) {
        content = readFile(legacyConfigDirTaskFilePath(serverName));
    }
    if (content.empty()) {
        content = readFile(legacyTaskFilePath(serverName));
    }
    if (content.empty()) {
        return json::array();
    }
    try {
        auto root = json::parse(content);
        if (root.is_object() && root.contains("tasks") && root["tasks"].is_array()) {
            return root["tasks"];
        }
    } catch (...) {
    }
    return json::array();
}

std::vector<std::string> allServerNames()
{
    std::vector<std::string> names;
    for (const auto& v : CCGSLServerManager::instance().serverList()) {
        if (v.is_object() && !jget(v, "name", std::string()).empty()) {
            names.push_back(jget(v, "name", std::string()));
        }
    }
    return names;
}

} // namespace

CCGSLScheduler::CCGSLScheduler()
{
    // An exception escaping this detached thread would std::terminate the
    // whole app (corrupt task files, invalid regex patterns...): every tick
    // is therefore total.
    m_thread = std::thread([this] {
        while (!m_stop) {
            try {
                tick();
            } catch (const std::exception& e) {
                CCGSLLogger::instance().error("scheduler tick exception: " + std::string(e.what()));
            } catch (...) {
                CCGSLLogger::instance().error("scheduler tick unknown exception");
            }
            for (int i = 0; i < 25 && !m_stop; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        }
    });
    CCGSLServerProcess::instance().addQualifiedOutputListener(
        [this](const std::string& name, const std::wstring& text, const ServerInstanceToken& token) {
            onServerOutput(name, text, token);
        });
}

CCGSLScheduler::~CCGSLScheduler()
{
    m_stop = true;
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

CCGSLScheduler& CCGSLScheduler::instance()
{
    static CCGSLScheduler scheduler;
    return scheduler;
}

json CCGSLScheduler::tasks(const std::string& serverName) const
{
    // Caller owns the entity read lease (page or engine); do not recursively
    // take the shared_mutex here. Token lookup only uses the short identity lock.
    const auto token = CCGSLServerManager::instance().serverInstanceToken(serverName);
    if (!token) return json::array();
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_cache.find(serverName);
    const auto owner = m_cacheTokens.find(serverName);
    return it != m_cache.end() && owner != m_cacheTokens.end() && owner->second == token
        ? it->second : readTasks(serverName);
}

std::string CCGSLScheduler::saveTasks(const std::string& serverName, const json& tasks)
{
    // Caller retains its entity lease through this IO and cache publication.
    const auto token = CCGSLServerManager::instance().serverInstanceToken(serverName);
    if (!token) return "服务器正忙或已失效，未保存任务。";
    json root;
    root["tasks"] = tasks.is_array() ? tasks : json::array();
    if (!writeFile(taskFilePath(serverName), root.dump(2))) {
        return "无法写入任务配置";
    }
    // 旧位置文件迁移后删除(服务器目录保持纯净)。
    std::error_code ec;
    std::filesystem::remove(utf8ToWide(legacyTaskFilePath(serverName)), ec);
    ec.clear();
    std::filesystem::remove(utf8ToWide(legacyConfigDirTaskFilePath(serverName)), ec);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cache[serverName] = tasks;
    m_cacheTokens[serverName] = token;
    return std::string();
}

std::string CCGSLScheduler::validateTask(const json& task) const
{
    const std::string name = trim(jget(task, "name", std::string()));
    if (name.empty()) {
        return "请输入任务名称";
    }
    const std::string type = jget(task, "type", std::string());
    const json extra = jget(task, "extra_data", json::object());
    if (type == "interval") {
        const long long interval = jget(extra, "interval_seconds", 0LL);
        if (interval <= 0) {
            return "间隔必须大于 0 秒";
        }
        if (interval > 365LL * 24 * 3600) {
            return "间隔不能超过一年";
        }
    } else if (type == "once") {
        if (jget(extra, "run_at", 0LL) <= 0) {
            return "延时单次任务缺少执行时间";
        }
    } else {
        const std::string trigger = trim(type == "cron" ? jget(task, "cron", std::string())
                                                        : jget(task, "pattern", std::string()));
        if (trigger.empty()) {
            return "请输入匹配模式或 Cron 表达式";
        }
        if (type == "pattern") {
            try {
                std::regex re(trigger);
            } catch (const std::exception& e) {
                return std::string("正则表达式无效: ") + e.what();
            }
        } else {
            std::string err;
            if (!CCGSLCron::validate(trigger, &err)) {
                return "Cron 表达式无效: " + err;
            }
        }
    }
    if (jget(task, "action", std::string()) == "command" && trim(jget(task, "value", std::string())).empty()) {
        return "请输入要发送的指令";
    }
    return std::string();
}

std::string CCGSLScheduler::cronNextRun(const std::string& expr) const
{
    std::string err;
    if (!CCGSLCron::validate(expr, &err)) {
        return std::string();
    }
    const auto next = CCGSLCron::nextRun(expr, std::chrono::system_clock::now());
    if (next.time_since_epoch().count() == 0) {
        return std::string();
    }
    const std::time_t tt = std::chrono::system_clock::to_time_t(next);
    std::tm tm{};
    localtime_s(&tm, &tt);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm);
    return buf;
}

std::string CCGSLScheduler::nextRun(const json& task) const
{
    const auto fmt = [](const std::time_t tt) {
        std::tm tm{};
        localtime_s(&tm, &tt);
        char buf[32];
        std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
        return std::string(buf);
    };
    const std::string type = jget(task, "type", std::string());
    const json extra = jget(task, "extra_data", json::object());
    if (type == "interval") {
        const long long due = jget(extra, "next_due", 0LL);
        return due > 0 ? fmt(static_cast<std::time_t>(due)) : std::string();
    }
    if (type == "once") {
        if (jget(extra, "executed", false)) {
            return ccgsl::wideToUtf8(ccgsl::trs(L"已执行(")) + (jget(extra, "executed_at", 0LL) > 0
                ? fmt(static_cast<std::time_t>(jget(extra, "executed_at", 0LL))) : std::string()) + ")";
        }
        const long long at = jget(extra, "run_at", 0LL);
        return at > 0 ? fmt(static_cast<std::time_t>(at)) : std::string();
    }
    if (type == "cron") {
        return cronNextRun(jget(task, "cron", std::string()));
    }
    return std::string();
}

void CCGSLScheduler::tick()
{
    const auto names = allServerNames();
    const auto now = std::chrono::system_clock::now();
    const std::time_t tNow = std::chrono::system_clock::to_time_t(now);
    std::tm tmNow{};
    localtime_s(&tmNow, &tNow);
    const int64_t nowSecs = static_cast<int64_t>(tNow);

    for (const auto& name : names) {
        const auto token = CCGSLServerManager::instance().serverInstanceToken(name);
        auto lease = CCGSLServerManager::instance().acquireServerInstance(name, token);
        if (!lease) continue; // Busy/deleted: neither execute nor write dirty state.
        json list = tasks(name);
        if (!list.is_array() || list.empty()) {
            continue;
        }
        bool dirty = false;
        for (auto& v : list) {
            if (!v.is_object()) {
                continue;
            }
            if (!jget(v, "enabled", true)) {
                continue;
            }
            const std::string type = jget(v, "type", std::string());
            if (type == "cron") {
                const std::string expr = jget(v, "cron", std::string());
                const int64_t lastRun = jget(v, "last_run", 0LL);
                if (lastRun > 0 && nowSecs - lastRun < 60) {
                    continue; // same-minute de-dup
                }
                // Semantics fix: last_run=0 fires on current-minute match.
                if (CCGSLCron::matches(expr, tmNow)) {
                    executeTask(name, v, "Cron 定时触发");
                    v["last_run"] = nowSecs;
                    dirty = true;
                }
            } else if (type == "interval") {
                // 每间隔 X 执行一次:next_due 到点即执行并顺延。
                json extra = jget(v, "extra_data", json::object());
                long long due = jget(extra, "next_due", 0LL);
                const long long interval = jget(extra, "interval_seconds", 0LL);
                if (interval <= 0) {
                    continue;
                }
                if (due <= 0) {
                    due = nowSecs + interval; // 首次:创建后一个间隔再执行
                    extra["next_due"] = due;
                    v["extra_data"] = extra;
                    dirty = true;
                } else if (nowSecs >= due) {
                    executeTask(name, v, "间隔触发");
                    v["last_run"] = nowSecs;
                    extra["next_due"] = nowSecs + interval;
                    v["extra_data"] = extra;
                    dirty = true;
                }
            } else if (type == "once") {
                // 延时单次:到点执行一次,随后标记已执行并停用。
                json extra = jget(v, "extra_data", json::object());
                const long long at = jget(extra, "run_at", 0LL);
                if (at > 0 && nowSecs >= at) {
                    executeTask(name, v, "延时单次触发");
                    v["last_run"] = nowSecs;
                    extra["executed"] = true;
                    extra["executed_at"] = nowSecs;
                    v["extra_data"] = extra;
                    v["enabled"] = false;
                    dirty = true;
                }
            }
        }
        if (dirty) {
            saveTasks(name, list);
        }
    }
}

void CCGSLScheduler::onServerOutput(const std::string& name, const std::wstring& text,
                                     const ServerInstanceToken& sourceToken)
{
    // The token comes from the actual RunningServer, never a name-only lookup.
    // RCON responses/restart UI hints do not enter this listener.
    auto lease = CCGSLServerManager::instance().acquireServerInstance(name, sourceToken);
    if (!lease) return;
    json list = tasks(name);
    if (!list.is_array()) {
        return;
    }
    const std::string utf8Text = wideToUtf8(text);
    for (const auto& v : list) {
        if (!v.is_object() || !jget(v, "enabled", true) || jget(v, "type", std::string()) != "pattern") {
            continue;
        }
        try {
            std::regex re(jget(v, "pattern", std::string()));
            if (std::regex_search(utf8Text, re)) {
                executeTask(name, v, "输出匹配触发");
            }
        } catch (...) {
        }
    }
}

void CCGSLScheduler::executeTask(const std::string& serverName, const json& task,
                                 const std::string& reason)
{
    const std::string action = jget(task, "action", std::string());
    const std::string value = jget(task, "value", std::string());
    const std::string taskName = jget(task, "name", std::string());
    std::string message = "执行任务「" + taskName + "」(" + reason + "): ";
    if (action == "command") {
        CCGSLServerProcess::instance().sendCommand(serverName, value);
        message += "发送指令 " + value;
    } else if (action == "save") {
        CCGSLServerProcess::instance().sendCommand(serverName, "save-all");
        message += "保存存档";
    } else if (action == "stop") {
        CCGSLServerProcess::instance().stopServer(serverName);
        message += "关闭服务器";
    } else if (action == "start") {
        const std::string err = CCGSLServerProcess::instance().startServer(serverName);
        message += err.empty() ? "开启服务器" : "开启服务器失败: " + err;
    } else {
        message += "未知动作";
    }
    CCGSL_LOG_INFO(message);
}

} // namespace ccgsl
