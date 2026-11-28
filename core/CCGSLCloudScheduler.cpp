/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档自动备份调度实现。设计与边界见 CCGSLCloudScheduler.h 头部。
 */
#include "pch.h"
#include "CCGSLCloudScheduler.h"

#include "CCGSLBackupContentStore.h"    // 每服务器 backup_content 的读/迁移(§B8.6 第二行)
#include "CCGSLBackupTreeScan.h"         // worldDirsForServer
#include "CCGSLCloudBackup.h"
#include "CCGSLCloudBackupStore.h"
#include "CCGSLServerManager.h"
#include "CCGSLCloudUpload.h"
#include "CCGSLCloudUploadDetail.h"
#include "CCGSLEncoding.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLThreadApartment.h" // 线程公寓声明的唯一写法

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>

namespace ccgsl {
namespace cloud {

namespace {

constexpr int kTickSleepMs = 200;
constexpr int kTickSleeps = 25; // 200ms × 25 = 5s 一次判定

int64_t nowMs()
{
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count());
}

std::tm localNow()
{
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    return tm;
}

std::string dateText(const std::tm& tm)
{
    char buf[16] = { 0 };
    std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm);
    return std::string(buf);
}

std::string dateTimeText(const std::tm& tm)
{
    char buf[24] = { 0 };
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm);
    return std::string(buf);
}

// "HH:MM" → 自 00:00 起的分钟数;非法输入返回 -1。
int parseDailyMinutes(const std::string& hhmm)
{
    if (hhmm.size() != 5 || hhmm[2] != ':') {
        return -1;
    }
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    if (!digit(hhmm[0]) || !digit(hhmm[1]) || !digit(hhmm[3]) || !digit(hhmm[4])) {
        return -1;
    }
    const int h = (hhmm[0] - '0') * 10 + (hhmm[1] - '0');
    const int m = (hhmm[3] - '0') * 10 + (hhmm[4] - '0');
    if (h > 23 || m > 59) {
        return -1;
    }
    return h * 60 + m;
}

json configToJson(const AutoBackupConfig& cfg)
{
    json j;
    j["enabled"] = cfg.enabled;
    j["dailyAt"] = cfg.dailyAt;
    j["intervalMinutes"] = cfg.intervalMinutes;
    j["keepCount"] = cfg.keepCount;
    j["servers"] = cfg.servers;
    json sel;
    sel["includeWorlds"] = cfg.sel.includeWorlds;
    sel["includeMods"] = cfg.sel.includeMods;
    sel["includePlugins"] = cfg.sel.includePlugins;
    sel["includeConfig"] = cfg.sel.includeConfig;
    sel["includeLibraries"] = cfg.sel.includeLibraries;
    sel["includeVersions"] = cfg.sel.includeVersions;
    sel["includeCoreJar"] = cfg.sel.includeCoreJar;
    sel["includeRunningData"] = cfg.sel.includeRunningData;
    sel["extraIncludes"] = cfg.sel.extraIncludes;
    sel["extraExcludes"] = cfg.sel.extraExcludes;
    j["sel"] = sel;
    return j;
}

AutoBackupConfig configFromJson(const json& j)
{
    // 缺省值取 SPEC 第 11 节的冻结值(AutoBackupConfig 的成员初值),
    // 不从 JSON 缺字段处自己编一套。
    AutoBackupConfig cfg;
    if (!j.is_object()) {
        return cfg;
    }
    cfg.enabled = j.contains("enabled") && j["enabled"].is_boolean() ? j["enabled"].get<bool>()
                                                                    : cfg.enabled;
    cfg.dailyAt = jget(j, "dailyAt", cfg.dailyAt);
    cfg.intervalMinutes = jget(j, "intervalMinutes", cfg.intervalMinutes);
    cfg.keepCount = jget(j, "keepCount", cfg.keepCount);
    if (j.contains("servers") && j["servers"].is_array()) {
        cfg.servers.clear();
        for (const auto& v : j["servers"]) {
            if (v.is_string()) {
                cfg.servers.push_back(v.get<std::string>());
            }
        }
    }
    if (j.contains("sel") && j["sel"].is_object()) {
        const json& sel = j["sel"];
        const auto flag = [&sel](const char* key, bool def) {
            return sel.contains(key) && sel[key].is_boolean() ? sel[key].get<bool>() : def;
        };
        cfg.sel.includeWorlds = flag("includeWorlds", cfg.sel.includeWorlds);
        cfg.sel.includeMods = flag("includeMods", cfg.sel.includeMods);
        cfg.sel.includePlugins = flag("includePlugins", cfg.sel.includePlugins);
        cfg.sel.includeConfig = flag("includeConfig", cfg.sel.includeConfig);
        cfg.sel.includeLibraries = flag("includeLibraries", cfg.sel.includeLibraries);
        cfg.sel.includeVersions = flag("includeVersions", cfg.sel.includeVersions);
        cfg.sel.includeCoreJar = flag("includeCoreJar", cfg.sel.includeCoreJar);
        cfg.sel.includeRunningData = flag("includeRunningData", cfg.sel.includeRunningData);
        if (sel.contains("extraIncludes") && sel["extraIncludes"].is_array()) {
            cfg.sel.extraIncludes.clear();
            for (const auto& v : sel["extraIncludes"]) {
                if (v.is_string()) {
                    cfg.sel.extraIncludes.push_back(v.get<std::string>());
                }
            }
        }
        if (sel.contains("extraExcludes") && sel["extraExcludes"].is_array()) {
            cfg.sel.extraExcludes.clear();
            for (const auto& v : sel["extraExcludes"]) {
                if (v.is_string()) {
                    cfg.sel.extraExcludes.push_back(v.get<std::string>());
                }
            }
        }
    }
    return cfg;
}

} // namespace

CloudScheduler& CloudScheduler::instance()
{
    static CloudScheduler scheduler;
    return scheduler;
}

CloudScheduler::~CloudScheduler()
{
    stop();
}

AutoBackupConfig CloudScheduler::config() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_config;
}

bool CloudScheduler::setConfig(const AutoBackupConfig& cfg)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_config = cfg;
    }
    bool ok = CloudBackupStore::instance().setAutoConfig(configToJson(cfg));
    // 刚启用/刚改日程时,把"今天已跑"标记写成本日(保留上次运行时间戳):
    // 否则"每天 04:00"在 20:00 启用会立刻补跑一次 —— 用户没这个预期。
    const std::tm tm = localNow();
    const int64_t lastAt = CloudBackupStore::instance().lastRunAtMs();
    const std::string text = CloudBackupStore::instance().lastRunText();
    ok = CloudBackupStore::instance().setLastRun(lastAt == 0 ? nowMs() : lastAt, text,
                                                 dateText(tm))
        && ok;
    return ok;
}

void CloudScheduler::start()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_thread.joinable()) {
        return;
    }
    // 从落盘配置恢复(未配置过 ⇒ 用冻结缺省值:未启用)。
    if (const json stored = CloudBackupStore::instance().autoConfig(); stored.is_object()) {
        m_config = configFromJson(stored);
    }
    if (m_config.intervalMinutes > 0 && CloudBackupStore::instance().lastRunAtMs() == 0) {
        CloudBackupStore::instance().setLastRun(nowMs(), CloudBackupStore::instance().lastRunText(),
                                                CloudBackupStore::instance().lastRunDailyDate());
    }
    m_stop = false;
    m_thread = std::thread([this] { loop(); });
}

void CloudScheduler::stop()
{
    m_stop = true;
    // 不能在持锁时 join(tick 里会取同一把锁):先把 thread 移出来再 join。
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_thread.joinable()) {
            worker = std::move(m_thread);
        }
    }
    if (worker.joinable()) {
        worker.join();
    }
}

void CloudScheduler::loop()
{
    // 上传、下载前显式声明线程公寓，不依赖运行时提供隐式 MTA。
    try {
        (void)ccgsl::ensureThreadApartment();
    } catch (...) {
        // 罕见失败(非 RPC_E_CHANGED_MODE):线程上没有可用公寓。异常**绝不能**逃出
        // loop() —— 逃出去就是 std::terminate(整个进程),继续跑,真正的失败点会在
        // 第一次 WinRT 调用处以可读错误报出来,由下面的 tick catch 落地。
    }
    // 任何异常都不许逃逸:逃出去就是 std::terminate(整个进程),这在
    // "云端/磁盘出问题"的场景里恰恰是最该活下来的时刻。
    for (;;) {
        if (m_stop) {
            break;
        }
        try {
            tick();
        } catch (const winrt::hresult_error& e) {
            CCGSLLogger::instance().error("cloud scheduler tick hresult: "
                                          + winrt::to_string(e.message()));
        } catch (const std::exception& e) {
            CCGSLLogger::instance().error("cloud scheduler tick exception: "
                                          + std::string(e.what()));
        } catch (...) {
            CCGSLLogger::instance().error("cloud scheduler tick unknown exception");
        }
        for (int i = 0; i < kTickSleeps && !m_stop; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kTickSleepMs));
        }
    }
}

void CloudScheduler::tick()
{
    AutoBackupConfig cfg;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cfg = m_config;
    }
    if (!cfg.enabled) {
        return;
    }

    const std::tm tm = localNow();
    const std::string today = dateText(tm);
    const int64_t lastAt = CloudBackupStore::instance().lastRunAtMs();

    if (cfg.intervalMinutes > 0) {
        const int64_t due = static_cast<int64_t>(cfg.intervalMinutes) * 60 * 1000;
        if (lastAt == 0 || nowMs() - lastAt >= due) {
            runOnce("interval");
        }
        return;
    }

    const int daily = parseDailyMinutes(cfg.dailyAt);
    if (daily < 0) {
        return; // 时间格式不合法:静默不动(配置页负责校验)
    }
    if (CloudBackupStore::instance().lastRunDailyDate() == today) {
        return;
    }
    const int nowMinutes = tm.tm_hour * 60 + tm.tm_min;
    if (nowMinutes >= daily) {
        runOnce("daily");
    }
}

bool CloudScheduler::runInProgress() const
{
    return m_running.load();
}

void CloudScheduler::setTestRunFaultInjector(std::function<void()> injector)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_faultInjector = std::move(injector);
}

bool CloudScheduler::triggerNow(std::string& error)
{
    error.clear();
    AutoBackupConfig cfg;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cfg = m_config;
    }
    if (m_running.load()) {
        error = "already-running";
        return false;
    }
    if (!resolvedLoggedIn()) {
        error = "not-logged-in";
        return false;
    }
    if (cfg.servers.empty()) {
        error = "no-servers";
        return false;
    }
    // m_stop 是**tick 线程**的停止标志。手动触发(UI「立即备份」/自测)不能在
    // 调度器已停的情况下被它静默掐掉 —— 实测踩过:没 start() 就 triggerNow,
    // runOnce 里 `if (m_stop) break;` 会让每个服务器都被跳过,最后落一条
    // "ok=0 fail=0" 的假成功(nothing happened 却看似跑过)。
    const bool wasStopped = m_stop.exchange(false);
    const bool ok = runOnce("manual");
    if (wasStopped) {
        m_stop = true; // 恢复"调度器未运行"的状态
    }
    return ok;
}

void CloudScheduler::persistLastRun(const std::string& text)
{
    CloudBackupStore::instance().setLastRun(nowMs(), text, dateText(localNow()));
}

void CloudScheduler::enforceKeepCount(const std::string& server, int keepCount,
                                      std::vector<std::string>& notes)
{
    if (keepCount <= 0) {
        return; // 0/负数 = 不限制保留份数
    }
    const auto records = CloudBackupStore::instance().listByServer(server);
    if (static_cast<int>(records.size()) <= keepCount) {
        return;
    }
    for (size_t i = static_cast<size_t>(keepCount); i < records.size(); ++i) {
        std::string err;
        if (CloudBackupStore::instance().deleteOnServer(records[i].id, err)) {
            notes.push_back("pruned=" + cloudShortId(records[i].id));
            CCGSLLogger::instance().info("cloud scheduler pruned server=" + server + " id="
                                         + cloudShortId(records[i].id));
        } else {
            notes.push_back("prune-failed=" + cloudShortId(records[i].id) + "(" + err + ")");
        }
    }
}

bool CloudScheduler::runOnce(const std::string& reason)
{
    bool expected = false;
    if (!m_running.compare_exchange_strong(expected, true)) {
        persistLastRun("skipped(running)");
        CCGSLLogger::instance().info("cloud scheduler skipped: previous run still in progress");
        return false;
    }
    // 无论走哪条出口都要复位(RAII 守卫;异常也必须复位)。
    struct RunGuard {
        std::atomic<bool>& flag;
        explicit RunGuard(std::atomic<bool>& f) : flag(f) {}
        ~RunGuard() { flag = false; }
        RunGuard(const RunGuard&) = delete;
        RunGuard& operator=(const RunGuard&) = delete;
    } guard(m_running);

    try {
        AutoBackupConfig cfg;
        std::function<void()> fault;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            cfg = m_config;
            fault = m_faultInjector; // 仅自测:会抛的钩子必须被下面这些 catch 接住
        }
        if (fault) {
            fault();
        }
        if (!resolvedLoggedIn()) {
            // 未登录:跳过并**记原因**(不静默 —— 用户在云存档页要看到为什么没跑)。
            persistLastRun("skipped(not-logged-in)");
            CCGSLLogger::instance().info("cloud scheduler skipped: not logged in");
            return false;
        }
        if (cfg.servers.empty()) {
            persistLastRun("skipped(no-servers)");
            return false;
        }

        std::string summary = dateTimeText(localNow()) + " " + reason;
        int okCount = 0;
        int failCount = 0;
        for (const std::string& server : cfg.servers) {
            if (m_stop) {
                break;
            }
            std::string error;
            // ★ §B8.6 第二行:**自动备份读卡片同一份**。
            //   权威排序(backup_content → 旧全局 auto.sel → 契约默认值)只有一份实现,
            //   就是适配层的 resolveBackupSelectionForServer();这里的 cfg.sel(内存里那份
            //   auto 配置)只作为"读不出来时的最后兜底",不再当作第一权威。
            //   为什么这件事必须做:不做的话,用户在卡片上勾的是 world/mods,
            //   自动备份却按全局 8 开关打包 —— 两个真相源,而且用户看不出来。
            ccgsl::cloud::BackupSelection sel = cfg.sel;
            std::string selectionNote;
            {
                const std::string serverDirUtf8 =
                    CCGSLServerManager::instance().serverDir(server);
                ccgsl::cloud::SelectionResolution resolved;
                std::string resolveError;
                const std::vector<std::string> worlds =
                    ccgsl::cloud::worldDirsForServer(serverDirUtf8);
                if (resolveBackupSelectionForServer(server, worlds, resolved, resolveError)) {
                    sel = resolved.sel;
                    if (resolved.needsPersist || resolved.contentCorrupt
                        || resolved.legacyUnreadable) {
                        // 迁移/形状坏/旧文件坏:留痕(不静默;用户要在摘要里查得到)。
                        selectionNote = "selection(detail)";
                    }
                } else {
                    // 读不出这台服务器的配置 ⇒ 按**保守**处理并把原因写进摘要:
                    // 拿全局开关去猜"用户想备什么"正是在这里最不该做的事。
                    selectionNote = "selection(fallback:" + resolveError + ")";
                }
            }
            // 第 5 个参数按 SPEC 第 11 节的冻结签名传 std::string&(不是指针)。
            const bool ok = runBackup(server, "auto " + dateTimeText(localNow()), sel,
                                      CloudProgress(), error, nullptr);
            std::vector<std::string> notes;
            if (!selectionNote.empty()) {
                notes.push_back(selectionNote);
            }
            if (ok) {
                ++okCount;
                notes.push_back("ok");
                enforceKeepCount(server, cfg.keepCount, notes);
            } else {
                ++failCount;
                notes.push_back("failed(" + error + ")");
                CCGSLLogger::instance().warning("cloud scheduler backup failed server=" + server
                                                + " error=" + error);
            }
            summary += " | " + server + ":";
            for (size_t i = 0; i < notes.size(); ++i) {
                summary += (i == 0 ? "" : ",");
                summary += notes[i];
            }
        }
        summary += " | ok=" + std::to_string(okCount) + " fail=" + std::to_string(failCount);
        persistLastRun(summary);
        CCGSLLogger::instance().info("cloud scheduler run done ok=" + std::to_string(okCount)
                                     + " fail=" + std::to_string(failCount));
        return okCount > 0 && failCount == 0;
    } catch (const winrt::hresult_error& e) {
        persistLastRun("failed(hresult: " + winrt::to_string(e.message()) + ")");
    } catch (const std::exception& e) {
        persistLastRun(std::string("failed(") + e.what() + ")");
    } catch (...) {
        persistLastRun("failed(unknown)");
    }
    return false;
}

std::string CloudScheduler::lastRunText() const
{
    return CloudBackupStore::instance().lastRunText();
}

std::string CloudScheduler::nextRunText() const
{
    AutoBackupConfig cfg;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cfg = m_config;
    }
    if (!cfg.enabled) {
        return std::string();
    }
    const std::tm tm = localNow();
    const int64_t lastAt = CloudBackupStore::instance().lastRunAtMs();
    if (cfg.intervalMinutes > 0) {
        const int64_t next = (lastAt == 0 ? nowMs() : lastAt)
            + static_cast<int64_t>(cfg.intervalMinutes) * 60 * 1000;
        const std::time_t t = static_cast<std::time_t>(next / 1000);
        std::tm out{};
        localtime_s(&out, &t);
        return dateTimeText(out);
    }
    const int daily = parseDailyMinutes(cfg.dailyAt);
    if (daily < 0) {
        return std::string();
    }
    std::tm out = tm;
    out.tm_hour = daily / 60;
    out.tm_min = daily % 60;
    out.tm_sec = 0;
    const int nowMinutes = tm.tm_hour * 60 + tm.tm_min;
    const bool ranToday = CloudBackupStore::instance().lastRunDailyDate() == dateText(tm);
    if (nowMinutes >= daily || ranToday) {
        // 已过今天的点(或今天已跑):下一次是明天。
        const std::time_t t = std::mktime(&out);
        const std::time_t tomorrow = t + 24 * 3600;
        std::tm next{};
        localtime_s(&next, &tomorrow);
        return dateTimeText(next);
    }
    return dateTimeText(out);
}

} // namespace cloud
} // namespace ccgsl
