/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档本地历史/配置落盘实现。文件位置与理由见 CCGSLCloudBackupStore.h 头部。
 */
#include "pch.h"
#include "CCGSLCloudBackupStore.h"
#include "CCGSLCloudDeleteResult.h"

#include "CCGSLCloudUploadDetail.h"
#include "CCGSLCommon.h"
#include "CCGSLEncoding.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"

#include <algorithm>
#include <filesystem>

namespace ccgsl {
namespace cloud {

namespace {

constexpr auto kRootKeyBackups = "backups";
constexpr auto kRootKeyAuto = "auto";
constexpr int kFileVersion = 1;
constexpr size_t kMaxRenameChars = 80;

CloudBackupRecord recordFromJson(const json& v)
{
    CloudBackupRecord r;
    if (!v.is_object()) {
        return r;
    }
    r.id = jget(v, "id", std::string());
    r.name = jget(v, "name", std::string());
    r.server = jget(v, "server", std::string());
    r.state = jget(v, "state", std::string());
    r.createdAt = jget(v, "createdAt", std::string());
    r.sizeBytes = jget(v, "sizeBytes", 0LL);
    r.sha256 = jget(v, "sha256", std::string());
    // 分卷字段(SPEC §16.5.6/§16.5.7):顶层 `partCount`/`partsReady` 优先;
    // 兼容"顶层 parts 是数字(完整响应里的卷数)"与"顶层 parts 是数组(详情)"两种形态。
    r.partCount = jget(v, "partCount", 0);
    r.partsReady = jget(v, "partsReady", 0);
    if (v.contains("parts")) {
        const auto& p = v["parts"];
        if (p.is_number_integer()) {
            if (r.partCount == 0) {
                r.partCount = p.get<int>();
            }
        } else if (p.is_array()) {
            if (r.partCount == 0) {
                r.partCount = static_cast<int>(p.size());
            }
            if (r.partsReady == 0) {
                for (const auto& e : p) {
                    if (jget(e, "state", std::string()) == "ready") {
                        ++r.partsReady;
                    }
                }
            }
        }
    }
    return r;
}

json recordToJson(const CloudBackupRecord& r)
{
    json v;
    v["id"] = r.id;
    v["name"] = r.name;
    v["server"] = r.server;
    v["state"] = r.state;
    v["createdAt"] = r.createdAt;
    v["sizeBytes"] = r.sizeBytes;
    v["sha256"] = r.sha256;
    v["partCount"] = r.partCount;
    v["partsReady"] = r.partsReady;
    return v;
}

// 改名校验(SPEC 4.2:1..80 字符,去控制字符)—— 与服务端同形,先在客户端挡住。
std::string sanitizeName(const std::string& raw)
{
    std::string out;
    for (const char c : raw) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F) {
            continue;
        }
        out.push_back(c);
    }
    while (!out.empty() && (out.front() == ' ' || out.front() == '\t')) {
        out.erase(out.begin());
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) {
        out.pop_back();
    }
    if (out.size() > kMaxRenameChars) {
        // 按字节截断可能切在多字节字符中间:退回到"不截断则由服务端拒绝"更安全,
        // 所以这里只在纯 ASCII 时截断。
        bool ascii = true;
        for (const char c : out) {
            if (static_cast<unsigned char>(c) >= 0x80) {
                ascii = false;
                break;
            }
        }
        if (ascii) {
            out.resize(kMaxRenameChars);
        }
    }
    return out;
}

// 新→旧:createdAt 是 RFC3339(字典序=时间序);空时间戳排最后。
bool newerFirst(const CloudBackupRecord& a, const CloudBackupRecord& b)
{
    if (a.createdAt != b.createdAt) {
        if (a.createdAt.empty()) {
            return false;
        }
        if (b.createdAt.empty()) {
            return true;
        }
        return a.createdAt > b.createdAt;
    }
    return a.id > b.id;
}

} // namespace

CloudBackupStore& CloudBackupStore::instance()
{
    static CloudBackupStore store;
    return store;
}

std::string CloudBackupStore::filePath()
{
    return dataPath("CCGSL/cloud_backups.json");
}

json CloudBackupStore::loadLocked() const
{
    const std::string content = readFile(filePath());
    if (content.empty()) {
        json root = json::object();
        root["version"] = kFileVersion;
        root[kRootKeyBackups] = json::array();
        root[kRootKeyAuto] = json::object();
        return root;
    }
    try {
        json root = json::parse(content);
        if (!root.is_object()) {
            root = json::object();
        }
        if (!root.contains(kRootKeyBackups) || !root[kRootKeyBackups].is_array()) {
            root[kRootKeyBackups] = json::array();
        }
        if (!root.contains(kRootKeyAuto) || !root[kRootKeyAuto].is_object()) {
            root[kRootKeyAuto] = json::object();
        }
        return root;
    } catch (...) {
        // 坏文件:当作空,但**不删**(用户可能想手工救回来);下一次写会覆盖。
        json root = json::object();
        root["version"] = kFileVersion;
        root[kRootKeyBackups] = json::array();
        root[kRootKeyAuto] = json::object();
        return root;
    }
}

bool CloudBackupStore::saveLocked(const json& root) const
{
    const std::string path = filePath();
    std::error_code ec;
    std::filesystem::create_directories(
        std::filesystem::path(utf8ToWide(path)).parent_path(), ec);
    // 原子写:同目录临时文件 + MoveFileExW REPLACE_EXISTING。
    const std::string tmp = path + ".tmp";
    if (!writeFile(tmp, root.dump(2))) {
        return false;
    }
    if (!MoveFileExW(utf8ToWide(tmp).c_str(), utf8ToWide(path).c_str(),
                     MOVEFILE_REPLACE_EXISTING)) {
        std::filesystem::remove(std::filesystem::path(utf8ToWide(tmp)), ec);
        return false;
    }
    return true;
}

std::vector<CloudBackupRecord> CloudBackupStore::list() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const json root = loadLocked();
    std::vector<CloudBackupRecord> out;
    for (const auto& v : root[kRootKeyBackups]) {
        const CloudBackupRecord r = recordFromJson(v);
        if (!r.id.empty()) {
            out.push_back(r);
        }
    }
    std::stable_sort(out.begin(), out.end(), newerFirst);
    return out;
}

std::vector<CloudBackupRecord> CloudBackupStore::listByServer(const std::string& server) const
{
    std::vector<CloudBackupRecord> out;
    for (const auto& r : list()) {
        if (r.server == server) {
            out.push_back(r);
        }
    }
    return out;
}

bool CloudBackupStore::find(const std::string& id, CloudBackupRecord& out) const
{
    for (const auto& r : list()) {
        if (r.id == id) {
            out = r;
            return true;
        }
    }
    return false;
}

bool CloudBackupStore::upsertLocal(const CloudBackupRecord& rec)
{
    if (rec.id.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    json root = loadLocked();
    json arr = json::array();
    bool replaced = false;
    for (const auto& v : root[kRootKeyBackups]) {
        const CloudBackupRecord existing = recordFromJson(v);
        if (existing.id == rec.id) {
            arr.push_back(recordToJson(rec));
            replaced = true;
        } else {
            arr.push_back(v);
        }
    }
    if (!replaced) {
        arr.push_back(recordToJson(rec));
    }
    root[kRootKeyBackups] = arr;
    root["version"] = kFileVersion;
    return saveLocked(root);
}

bool CloudBackupStore::removeLocal(const std::string& id)
{
    if (id.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    json root = loadLocked();
    json arr = json::array();
    bool removed = false;
    for (const auto& v : root[kRootKeyBackups]) {
        if (recordFromJson(v).id == id) {
            removed = true;
            continue;
        }
        arr.push_back(v);
    }
    if (!removed) {
        return false;
    }
    root[kRootKeyBackups] = arr;
    return saveLocked(root);
}

bool CloudBackupStore::refreshFromServer(std::string& error)
{
    error.clear();
    const std::string baseUrl = resolvedBaseUrl();
    const std::string token = resolvedToken();
    if (baseUrl.empty()) {
        error = "cloud base url not configured";
        return false;
    }
    if (token.empty()) {
        error = "not logged in";
        return false;
    }
    // ---- 分页:跟随服务端 `next` 游标(上限 kMaxListPages 页)----
    //
    // 审计点名(第 16 次构建):本函数发 `?limit=200` 却**完全不读 `next`**,而真服务端
    // 在截断时返回**非空游标**(api/backups.go 的 backupListResponse{Items,Next};
    // cloudsave.List 在 `end < len(visible)` 时给 `encodeCursor(...)`)⇒ **超过 200 份
    // 备份会静默截断**(本地历史只看到首页)。这里跟随游标并把每一页并起来;
    // 页数上限是**显式**保护(服务端若回了指向自己的游标,不许把 UI 线程拖死):
    // 到上限就报错,而不是默默少给数据。
    //
    // 游标形状:服务端是 `base64.RawURLEncoding`(URL 安全、无填充)⇒ 原样拼进 query 即可。
    // 自测桩用的是"明文 cursor=N"(服务端 decodeCursor 对非 base64 输入有明文兼容分支),
    // 所以客户端**不许**对游标做二次编码/解码 —— 原样透传是唯一正确做法。
    constexpr int kListPageSize = 200;   // 与服务端 List 的上限一致(limit>200 会被夹到 200)
    constexpr int kMaxListPages = 50;    // 上限保护:200 × 50 = 10000 份
    json items = json::array();
    std::string cursor;
    for (int page = 0; page < kMaxListPages; ++page) {
        std::string path = "/backups?limit=" + std::to_string(kListPageSize);
        if (!cursor.empty()) {
            path += "&cursor=" + cursor;
        }
        const CloudHttpReply reply = cloudHttpSend(
            "GET", cloudApiUrl(baseUrl, path), cloudJsonHeaders(token), std::string(),
            std::string(), kRequestTimeoutDefaultMs, nullptr);
        if (!reply.transportOk) {
            error = reply.error;
            return false;
        }
        if (reply.status != 200) {
            error = cloudHttpErrorText(reply);
            return false;
        }
        // ---- 缺 `items` ⇒ **错误**,绝不用空数组覆盖并落盘本地历史 ----
        // 审计点名(第 16 次构建):原来"items 键存在"是"响应合法"的唯一判据,而**假分支
        // 仍然往下走** ⇒ 任何让服务端少发这个键的形态(代理改写、错误页 200、老服务端)
        // 都会把本地历史**静默清空**。形状是破坏性的,所以现在直接当错误返回,
        // 不写盘、不动本地记录。
        bool haveItems = false;
        try {
            const json root = json::parse(reply.body);
            if (root.is_object() && root.contains("items") && root["items"].is_array()) {
                for (const auto& v : root["items"]) {
                    items.push_back(v);
                }
                haveItems = true;
            }
            if (root.is_object() && root.contains("next") && root["next"].is_string()) {
                cursor = root["next"].get<std::string>();
            } else {
                cursor.clear();
            }
        } catch (const std::exception& e) {
            // 解析的是**远端响应体**:nlohmann 的 `what()` 会回显 `last read: '…'`
            // 处的输入片段 ⇒ 直接拼它等于让远端往界面文案里塞文本。只保留位置。
            error = std::string("bad list response: ") + jsonParseErrorSummary(e);
            return false;
        }
        if (!haveItems) {
            error = "bad list response: missing items array (不会清空本地历史)";
            return false;
        }
        if (cursor.empty()) {
            break;
        }
        if (page + 1 == kMaxListPages) {
            // 到上限还有游标 ⇒ 明确报错(**不**静默截断)
            error = "list pagination exceeded " + std::to_string(kMaxListPages) + " pages";
            return false;
        }
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    json root = loadLocked();
    json arr = json::array();
    for (const auto& v : items) {
        const CloudBackupRecord r = recordFromJson(v);
        if (!r.id.empty()) {
            arr.push_back(recordToJson(r));
        }
    }
    root[kRootKeyBackups] = arr;
    root["version"] = kFileVersion;
    if (!saveLocked(root)) {
        error = "cannot write local history";
        return false;
    }
    return true;
}

bool CloudBackupStore::renameOnServer(const std::string& id, const std::string& newName,
                                      std::string& error)
{
    error.clear();
    const std::string name = sanitizeName(newName);
    if (name.empty()) {
        error = "empty name";
        return false;
    }
    const std::string baseUrl = resolvedBaseUrl();
    const std::string token = resolvedToken();
    if (baseUrl.empty() || token.empty()) {
        error = baseUrl.empty() ? "cloud base url not configured" : "not logged in";
        return false;
    }
    json body;
    body["name"] = name;
    const CloudHttpReply reply = cloudHttpSend(
        "PATCH", cloudApiUrl(baseUrl, "/backups/" + id), cloudJsonHeaders(token), body.dump(),
        "application/json; charset=utf-8", kRequestTimeoutDefaultMs, nullptr);
    if (!reply.transportOk) {
        error = reply.error;
        return false;
    }
    if (reply.status != 200 && reply.status != 204) {
        error = cloudHttpErrorText(reply);
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    json root = loadLocked();
    json arr = json::array();
    bool found = false;
    for (const auto& v : root[kRootKeyBackups]) {
        CloudBackupRecord r = recordFromJson(v);
        if (r.id == id) {
            r.name = name;
            found = true;
        }
        arr.push_back(recordToJson(r));
    }
    if (!found) {
        // 服务端有、本地没有(例如别处新建的):补一条最小记录,别让改名结果丢失。
        CloudBackupRecord r;
        r.id = id;
        r.name = name;
        arr.push_back(recordToJson(r));
    }
    root[kRootKeyBackups] = arr;
    saveLocked(root);
    return true;
}

bool CloudBackupStore::deleteOnServer(const std::string& id, std::string& error,
                                      CloudDeleteReceipt* receiptOut)
{
    error.clear();
    if (receiptOut) *receiptOut = CloudDeleteReceipt{};
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_lastDeleteNote.clear();
        m_lastRemoteDeleteState = "unknown";
    }
    const std::string baseUrl = resolvedBaseUrl();
    const std::string token = resolvedToken();
    if (baseUrl.empty() || token.empty()) {
        error = baseUrl.empty() ? "cloud base url not configured" : "not logged in";
        return false;
    }
    const CloudHttpReply reply = cloudHttpSend(
        "DELETE", cloudApiUrl(baseUrl, "/backups/" + id), cloudAuthHeaders(token),
        std::string(), std::string(), kRequestTimeoutDefaultMs, nullptr);
    if (!reply.transportOk) {
        error = reply.error;
        return false;
    }
    // 404 = 服务端已经没有了:同样视为"删除成功",本地照删(幂等)。
    if (reply.status != 200 && reply.status != 202 && reply.status != 204 && reply.status != 404) {
        error = cloudHttpErrorText(reply);
        return false;
    }
    // The note is optional display context; remoteDelete is separate machine state.
    // A released quota must not be reported as completed physical deletion.
    const auto receipt = decodeCloudDeleteReceipt(reply.status, reply.body);
    if (receiptOut) *receiptOut = receipt;
    if (!receipt.accepted) {
        error = "删除结果无效，请刷新备份列表。";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_lastDeleteNote = receipt.note;
        m_lastRemoteDeleteState = receipt.remoteDelete;
    }
    removeLocal(id);
    return true;
}

json CloudBackupStore::autoConfig() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return loadLocked()[kRootKeyAuto];
}

bool CloudBackupStore::setAutoConfig(const json& cfg)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    json root = loadLocked();
    root[kRootKeyAuto] = cfg.is_object() ? cfg : json::object();
    return saveLocked(root);
}

bool CloudBackupStore::setLastRun(long long atMs, const std::string& text,
                                  const std::string& dailyDate)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    json root = loadLocked();
    json cfg = root[kRootKeyAuto].is_object() ? root[kRootKeyAuto] : json::object();
    cfg["lastRunAtMs"] = atMs;
    cfg["lastRunText"] = text;
    cfg["lastRunDailyDate"] = dailyDate;
    root[kRootKeyAuto] = cfg;
    return saveLocked(root);
}

std::string CloudBackupStore::lastDeleteNote() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lastDeleteNote;
}

std::string CloudBackupStore::lastRemoteDeleteState() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lastRemoteDeleteState;
}

std::string CloudBackupStore::lastRunText() const
{
    const json cfg = autoConfig();
    return jget(cfg, "lastRunText", std::string());
}

long long CloudBackupStore::lastRunAtMs() const
{
    const json cfg = autoConfig();
    return jget(cfg, "lastRunAtMs", 0LL);
}

std::string CloudBackupStore::lastRunDailyDate() const
{
    const json cfg = autoConfig();
    return jget(cfg, "lastRunDailyDate", std::string());
}

} // namespace cloud
} // namespace ccgsl
