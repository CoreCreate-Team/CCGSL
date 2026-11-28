#include "pch.h"
#include "CCGSLAiTaskStore.h"

#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLI18n.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManagerUtils.h"

#include <algorithm>
#include <chrono>
#include <ctime>

namespace ccgsl {

namespace {

constexpr auto kFileName = "ai_tasks.json";
constexpr auto kRootKey = "ai_tasks";
// 未绑定服务器的记录(例如只读的 AI 操作卡:工具参数里没有 server_name、
// 也没有"当前服务器")。放进 CCGSL/AI/(AI 会话数据本来就住这儿),
// 不往 serverconfig/ 里塞一个不是服务器的目录。
constexpr auto kGlobalBucketFile = "CCGSL/AI/ai_tasks.json";

// 记录文件:绑定服务器的与 scheduler_config.json 同目录(serverconfig/<name>/),
// 路径拼装同样走 ServerManagerUtils 的单份 helper(目录名不此处硬编码)。
std::string taskFilePath(const std::string& bucket)
{
    if (bucket.empty()) {
        return kGlobalBucketFile;
    }
    return serverManagerDetail::serverConfigFilePath(bucket, kFileName);
}

int64_t nowSecs()
{
    return static_cast<int64_t>(std::chrono::system_clock::to_time_t(
        std::chrono::system_clock::now()));
}

json readRecords(const std::string& serverName)
{
    const std::string content = readFile(taskFilePath(serverName));
    if (content.empty()) {
        return json::array();
    }
    try {
        const auto root = json::parse(content);
        if (root.is_object() && root.contains(kRootKey) && root[kRootKey].is_array()) {
            return root[kRootKey];
        }
    } catch (...) {
    }
    return json::array();
}

bool writeRecords(const std::string& serverName, const json& records)
{
    json root;
    root[kRootKey] = records.is_array() ? records : json::array();
    return writeFile(taskFilePath(serverName), root.dump(2));
}

// 记录排序键:新→旧(开始时间相同再按 id 倒序,保证同一秒内稳定)。
bool newerFirst(const json& a, const json& b)
{
    const int64_t ta = jget(a, "started_at", 0LL);
    const int64_t tb = jget(b, "started_at", 0LL);
    if (ta != tb) {
        return ta > tb;
    }
    return jget(a, "id", std::string()) > jget(b, "id", std::string());
}

} // namespace

CCGSLAiTaskStore& CCGSLAiTaskStore::instance()
{
    static CCGSLAiTaskStore store;
    return store;
}

std::string CCGSLAiTaskStore::filePath(const std::string& server)
{
    return taskFilePath(server);
}
json CCGSLAiTaskStore::loadLocked(const std::string& server)
{
    const auto it = m_cache.find(server);
    if (it != m_cache.end()) {
        return it->second;
    }
    json records = readRecords(server);
    if (!records.is_array()) {
        records = json::array();
    }
    // 僵尸清理:上次进程被杀/退出时留下的 queued|running|cancelling 已经没有
    // 任何 worker 在跑(本进程 m_live 里没有它)。不能假装它还在跑,也不能
    // 假装成功 —— 统一落 failed 并写明原因。
    bool dirty = false;
    for (auto& v : records) {
        if (!v.is_object()) {
            continue;
        }
        const std::string status = jget(v, "status", std::string());
        if (status != kQueued && status != kRunning && status != kCancelling) {
            continue;
        }
        if (m_live.count(jget(v, "id", std::string())) != 0) {
            continue;
        }
        v["status"] = kFailed;
        v["error"] = wideToUtf8(trs(L"应用退出导致中断(未完成)"));
        v["finished_at"] = nowSecs();
        dirty = true;
    }
    if (dirty) {
        writeRecords(server, records);
    }
    m_cache[server] = records;
    return records;
}

bool CCGSLAiTaskStore::saveLocked(const std::string& server, const json& records)
{
    if (!writeRecords(server, records)) {
        return false;
    }
    m_cache[server] = records;
    return true;
}

bool CCGSLAiTaskStore::findLocked(const std::string& server, const std::string& id,
                                  json& records, size_t& index)
{
    records = loadLocked(server);
    for (size_t i = 0; i < records.size(); ++i) {
        if (records[i].is_object() && jget(records[i], "id", std::string()) == id) {
            index = i;
            return true;
        }
    }
    return false;
}

std::string CCGSLAiTaskStore::begin(const std::string& server, const std::string& kind,
                                    const std::string& title, const json& payload)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t ts = nowSecs();
    const std::string id = "ai-" + std::to_string(ts) + "-" + std::to_string(m_seq++);
    json rec = json::object();
    rec["id"] = id;
    rec["server"] = server;
    rec["source"] = "ai";          // 发起者:AI(任务中心显示「发起:AI」)
    rec["kind"] = kind;            // plan = 开服方案;op = AI 操作卡
    rec["title"] = title;
    rec["status"] = kQueued;
    rec["step"] = "";
    rec["step_index"] = 0;
    rec["step_total"] = 0;
    rec["started_at"] = ts;
    rec["finished_at"] = 0;
    rec["error"] = "";
    rec["summary"] = "";
    rec["payload"] = payload.is_null() ? json::object() : payload;

    json records = loadLocked(server);
    records.push_back(rec);
    m_live.insert(id);   // 立即登记:本进程已有一个 worker 将拥有它
    if (!saveLocked(server, records)) {
        // 落盘失败:不谎报成功,把记录撤掉并把 id 归零。
        m_live.erase(id);
        return std::string();
    }
    return id;
}

void CCGSLAiTaskStore::rebind(const std::string& id, const std::string& from,
                              const std::string& to)
{
    if (from == to || from.empty() || to.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    json fromRecords;
    size_t index = 0;
    if (!findLocked(from, id, fromRecords, index)) {
        return;
    }
    json rec = fromRecords[index];
    fromRecords.erase(index);
    if (!saveLocked(from, fromRecords)) {
        return;
    }
    rec["server"] = to;
    json toRecords = loadLocked(to);
    toRecords.push_back(rec);
    saveLocked(to, toRecords);
}

void CCGSLAiTaskStore::setStep(const std::string& id, const std::string& server, int index,
                               int total, const std::wstring& step)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    json records;
    size_t i = 0;
    if (!findLocked(server, id, records, i)) {
        return;
    }
    records[i]["status"] = kRunning;
    records[i]["step"] = wideToUtf8(step);
    records[i]["step_index"] = index;
    records[i]["step_total"] = total;
    saveLocked(server, records);
}

void CCGSLAiTaskStore::finish(const std::string& id, const std::string& server, bool ok,
                              const std::wstring& summary, const std::string& error)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    json records;
    size_t i = 0;
    if (!findLocked(server, id, records, i)) {
        return;
    }
    const bool wasCancelled = m_cancelRequested.count(id) != 0;
    if (wasCancelled) {
        // 取消优先于"恰好也失败了":用户看到的应当是「已取消」,
        // 并且不再展示那条把任务带走的失败原因。
        records[i]["status"] = kCancelled;
        records[i]["summary"] = wideToUtf8(trs(L"任务已取消。"));
        records[i]["error"] = "";
    } else {
        records[i]["status"] = ok ? kSucceeded : kFailed;
        records[i]["summary"] = wideToUtf8(summary);
        records[i]["error"] = error;
    }
    records[i]["finished_at"] = nowSecs();
    records[i]["step"] = "";
    m_cancelRequested.erase(id);
    saveLocked(server, records);
}

bool CCGSLAiTaskStore::requestCancel(const std::string& id, const std::string& server)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    json records;
    size_t i = 0;
    if (!findLocked(server, id, records, i)) {
        return false;
    }
    const std::string status = jget(records[i], "status", std::string());
    if (status == kSucceeded || status == kFailed || status == kCancelled) {
        return false; // 已结束:取消无意义
    }
    m_cancelRequested.insert(id);
    if (m_live.count(id) != 0) {
        // 有活 worker:先落 cancelling,由 worker 在下一个步骤边界收尾为 cancelled。
        records[i]["status"] = kCancelling;
        records[i]["step"] = wideToUtf8(trs(L"已请求取消:当前步骤跑完后停止…"));
        saveLocked(server, records);
        return true;
    }
    // 无活 worker(重启残留等):直接落 cancelled。
    records[i]["status"] = kCancelled;
    records[i]["finished_at"] = nowSecs();
    records[i]["summary"] = wideToUtf8(trs(L"任务已取消。"));
    records[i]["error"] = "";
    saveLocked(server, records);
    return true;
}

bool CCGSLAiTaskStore::cancelled(const std::string& id) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_cancelRequested.count(id) != 0;
}

void CCGSLAiTaskStore::attachRunner(const std::string& id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_live.insert(id);
}

void CCGSLAiTaskStore::detachRunner(const std::string& id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_live.erase(id);
}

json CCGSLAiTaskStore::list(const std::string& server)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    json records = loadLocked(server);
    if (records.is_array()) {
        std::stable_sort(records.begin(), records.end(), newerFirst);
    }
    return records;
}

json CCGSLAiTaskStore::listAll(std::vector<std::string>& servers)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    json all = json::array();
    // 记录里出现过的桶 ∪ 调用方给的服务器名 ∪ 全局桶(未绑定服务器的记录):
    // 历史记录不会因为服务器被改名/删除而从任务中心凭空消失
    // (m_cache 的键就是已知的归属名)。
    std::vector<std::string> names;
    names.push_back(std::string());   // 全局桶
    for (const auto& n : servers) {
        if (std::find(names.begin(), names.end(), n) == names.end()) {
            names.push_back(n);
        }
    }
    for (const auto& kv : m_cache) {
        if (std::find(names.begin(), names.end(), kv.first) == names.end()) {
            names.push_back(kv.first);
        }
    }
    for (const auto& name : names) {
        json records = loadLocked(name);
        if (!records.is_array()) {
            continue;
        }
        for (auto& r : records) {
            if (r.is_object()) {
                all.push_back(r);
            }
        }
    }
    if (all.is_array()) {
        std::stable_sort(all.begin(), all.end(), newerFirst);
    }
    return all;
}

json CCGSLAiTaskStore::get(const std::string& server, const std::string& id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    json records;
    size_t i = 0;
    if (!findLocked(server, id, records, i)) {
        return json();
    }
    return records[i];
}

bool CCGSLAiTaskStore::remove(const std::string& server, const std::string& id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    json records;
    size_t i = 0;
    if (!findLocked(server, id, records, i)) {
        return false;
    }
    records.erase(i);
    m_live.erase(id);
    m_cancelRequested.erase(id);
    saveLocked(server, records);
    CCGSL_LOG_INFO("AI 任务记录已清除: " + server + "/" + id);
    return true;
}

} // namespace ccgsl
