#include "pch.h"
#include "CCGSLAssetRepo.h"

#include "CCGSLCommon.h"
#include "CCGSLLogger.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <thread>

namespace ccgsl {

using json = nlohmann::json;

namespace {
constexpr auto kRawBase = "https://gitee.com/shanghai-xinchuang-and-network/ccgsl-egg/raw/master/";
constexpr auto kApiContents = "https://gitee.com/api/v5/repos/shanghai-xinchuang-and-network/ccgsl-egg/contents/";
// 平台清单(单文件,raw 可取):每行一个 file_name,另有 windows/linux/macos
// 三列 yes/no。仓库的 api/v5 目录接口会被限流成 403,枚举平台目录这条路
// 已经不可靠,清单改成主路径。
constexpr auto kManifestPath = "eggs/PLATFORM-MANIFEST.csv";
constexpr int64_t kRetryMs = 60000;

using GetTextFn = std::function<std::string(const std::string&)>;
using ListDirFn = std::function<std::vector<std::string>(const std::string&)>;

std::string csvTrim(const std::string& s)
{
    size_t b = 0;
    size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) {
        ++b;
    }
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r'
                     || s[e - 1] == '\n')) {
        --e;
    }
    return s.substr(b, e - b);
}

std::string csvLower(const std::string& s)
{
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

// 逐字符 CSV 解析(不用 getline + split:清单里有带引号的字段,如
// host_game = "Palworld (proton, modded)" —— 朴素按逗号切会把 windows 列
// 整体错位一格,那两行的 egg 会被静默漏掉)。引号内的逗号/换行不当分隔符,
// "" 还原成一个引号;CRLF 的 \r 直接丢弃。
std::vector<std::vector<std::string>> parseCsvRows(const std::string& text)
{
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> row;
    std::string cell;
    bool inQuotes = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (inQuotes) {
            if (c == '"') {
                if (i + 1 < text.size() && text[i + 1] == '"') {
                    cell += '"';
                    ++i;
                } else {
                    inQuotes = false;
                }
            } else {
                cell += c;
            }
            continue;
        }
        if (c == '"') {
            inQuotes = true;
            continue;
        }
        if (c == ',') {
            row.push_back(cell);
            cell.clear();
            continue;
        }
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            row.push_back(cell);
            cell.clear();
            rows.push_back(row);
            row.clear();
            continue;
        }
        cell += c;
    }
    if (!cell.empty() || !row.empty()) { // 末行没有换行结尾
        row.push_back(cell);
        rows.push_back(row);
    }
    return rows;
}

// 从 PLATFORM-MANIFEST.csv 取 <platform>=yes 的 file_name 列表。
// 容错口径(清单是外部文件,随时可能变形状):UTF-8 BOM、CRLF、空行、
// 字段数不足的行、表头大小写/空白、yes 的大小写、非 .json 的名字。
std::vector<std::string> manifestFileNames(const std::string& csv, const std::string& platform)
{
    std::vector<std::string> names;
    std::string text = csv;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF
        && static_cast<unsigned char>(text[1]) == 0xBB
        && static_cast<unsigned char>(text[2]) == 0xBF) {
        text.erase(0, 3);
    }
    const std::vector<std::vector<std::string>> rows = parseCsvRows(text);
    if (rows.empty()) {
        return names;
    }
    // 表头按列名定位(不写死列序:清单以后插列也不会错位)。
    size_t nameCol = static_cast<size_t>(-1);
    size_t platCol = static_cast<size_t>(-1);
    const std::string want = csvLower(csvTrim(platform));
    for (size_t i = 0; i < rows[0].size(); ++i) {
        const std::string h = csvLower(csvTrim(rows[0][i]));
        if (h == "file_name") {
            nameCol = i;
        } else if (h == want) {
            platCol = i;
        }
    }
    if (nameCol == static_cast<size_t>(-1) || platCol == static_cast<size_t>(-1)) {
        return names;
    }
    for (size_t r = 1; r < rows.size(); ++r) {
        const std::vector<std::string>& f = rows[r];
        if (f.size() <= nameCol || f.size() <= platCol) {
            continue; // 字段缺失的行:放过,不当作 yes
        }
        if (csvLower(csvTrim(f[platCol])) != "yes") {
            continue;
        }
        const std::string n = csvTrim(f[nameCol]);
        if (n.size() > 5 && n.compare(n.size() - 5, 5, ".json") == 0) {
            names.push_back(n);
        }
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

// 从 PLATFORM-MANIFEST.csv 取「这个 egg 在 Windows 上要靠转译层才跑得起来」的信息:
// <平台>=yes、且 runs_windows_binary_via(wine/proton/mono)非空的行,
// file_name → 转译层名。表头同样**按列名定位**(不写死列序),容错口径与
// manifestFileNames 完全一致(BOM/CRLF/空行/字段缺失/大小写/空白)。
//
// 为什么单独一个函数而不是塞进 manifestFileNames:枚举路径已经被 f230 的
// 17 条本地断言逐字节钉住了(那份测试把 manifestFileNames 原文抽出来单 TU 编译),
// 改它的签名/正文等于同时改「名单口径」和「标记口径」两件事。
std::map<std::string, std::string> manifestTranscode(const std::string& csv,
                                                     const std::string& platform)
{
    std::map<std::string, std::string> out;
    std::string text = csv;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF
        && static_cast<unsigned char>(text[1]) == 0xBB
        && static_cast<unsigned char>(text[2]) == 0xBF) {
        text.erase(0, 3);
    }
    const std::vector<std::vector<std::string>> rows = parseCsvRows(text);
    if (rows.empty()) {
        return out;
    }
    size_t nameCol = static_cast<size_t>(-1);
    size_t platCol = static_cast<size_t>(-1);
    size_t viaCol = static_cast<size_t>(-1);
    const std::string want = csvLower(csvTrim(platform));
    for (size_t i = 0; i < rows[0].size(); ++i) {
        const std::string h = csvLower(csvTrim(rows[0][i]));
        if (h == "file_name") {
            nameCol = i;
        } else if (h == want) {
            platCol = i;
        } else if (h == "runs_windows_binary_via") {
            viaCol = i;
        }
    }
    if (nameCol == static_cast<size_t>(-1) || platCol == static_cast<size_t>(-1)
        || viaCol == static_cast<size_t>(-1)) {
        return out; // 清单里没有这一列:不给任何标记(宁可不标,不可乱标)
    }
    for (size_t r = 1; r < rows.size(); ++r) {
        const std::vector<std::string>& f = rows[r];
        if (f.size() <= nameCol || f.size() <= platCol || f.size() <= viaCol) {
            continue;
        }
        if (csvLower(csvTrim(f[platCol])) != "yes") {
            continue;
        }
        const std::string via = csvLower(csvTrim(f[viaCol]));
        if (via.empty()) {
            continue;
        }
        const std::string n = csvTrim(f[nameCol]);
        if (n.size() > 5 && n.compare(n.size() - 5, 5, ".json") == 0) {
            out[n] = via; // 同一 file_name 后出现的行覆盖前面的(清单不该有重复)
        }
    }
    return out;
}

// 拉取 egg 内容:平台 egg 名单以 raw 的 PLATFORM-MANIFEST.csv 为准(按
// <平台>=yes 过滤 file_name),逐个 raw 拉 JSON;清单不可用时才回退枚举
// 平台目录。缺失游戏由 builtinGames 按 AppID 兜底。
// transcodeOut(可空):同一份清单顺手解析出的 file_name → wine/proton/mono,
// 供 Steam 卡片打「需转译层」标记用 —— 与名单同源,所以不会出现"名单里有、
// 标记查不到"的错位。
std::map<std::string, std::string> loadEggs(const GetTextFn& getText, const ListDirFn& listDir,
                                            std::map<std::string, std::string>* transcodeOut)
{
    std::map<std::string, std::string> eggMap;
    // 仓库已按平台分目录(eggs/windows|linux|macos,各平台列表不同)。旧的扁平
    // eggs/ 现在只剩三个平台目录 + PLATFORM-MANIFEST.csv + eggs-full-bundle.json
    // —— 再按老路径枚举会把 manifest 当成 egg 解析,结果一个游戏都取不到。
    // 整包 eggs-full-bundle.json 已被仓库内容审查拦下(返回"可能含违规信息"),
    // 不再依赖它。
    const std::string platform = CCGSLAssetRepo::platformFolder();
    const std::string dir = "eggs/" + platform;
    std::vector<std::string> names;

    // ① 主路径:清单文件。Gitee 的目录接口(api/v5/contents)实测返回
    //    403 Rate Limit Exceeded ⇒ listDir 空 ⇒ 旧实现直接回退内置小列表,
    //    界面上就是「Steam 游戏只有这么少」。清单是单个 raw 文件,不受限流影响。
    //    清单里的 runs_windows_binary_via(wine/proton/mono)说明该 egg 在
    //    Windows 上要转译层才能跑 —— 本轮(用户拍板「加标记,不过滤」)把它解析出来
    //    交给 UI 打小字标记;**不**参与过滤。
    try {
        const std::string csv = getText(CCGSLAssetRepo::rawUrl(kManifestPath));
        names = manifestFileNames(csv, platform);
        CCGSL_LOG_INFO("assetrepo: 清单 " + std::string(kManifestPath) + " 命中 "
                       + std::to_string(names.size()) + " 个 " + platform + " egg");
        if (transcodeOut) {
            *transcodeOut = manifestTranscode(csv, platform);
            CCGSL_LOG_INFO("assetrepo: 清单里需转译层的 " + platform + " egg "
                           + std::to_string(transcodeOut->size()) + " 个");
        }
    } catch (...) {
        CCGSL_LOG_WARNING("assetrepo: 清单 " + std::string(kManifestPath)
                          + " 拉取失败,回退目录枚举");
    }
    if (names.empty()) {
        CCGSL_LOG_WARNING("assetrepo: 清单无可用 " + platform + " 条目,回退目录枚举 " + dir);
    }

    // ② 兜底:枚举平台目录(清单拉取失败/解析不出条目时)。
    if (names.empty()) {
        for (const auto& n : listDir(dir)) {
            if (n.size() > 5 && n.compare(n.size() - 5, 5, ".json") == 0) {
                names.push_back(n);
            }
        }
        CCGSL_LOG_INFO("assetrepo: 目录枚举 " + dir + " → "
                       + std::to_string(names.size()) + " 个");
    }
    if (names.empty()) {
        CCGSL_LOG_WARNING("assetrepo: " + dir + " 无可用 egg 清单,UI 将回退内置列表");
        return eggMap;
    }
    CCGSL_LOG_INFO("assetrepo: 准备并发抓取 " + std::to_string(names.size()) + " 个 egg("
                   + platform + ")");
    // 每次打开 Steam 页都要重抓,而平台目录里有上百个 egg:串行拉会拖成几十秒,
    // 用 6 个 worker 并发(每个 worker 自己 init_apartment,HttpClient 是 agile)。
    std::mutex m;
    std::atomic<size_t> next{ 0 };
    const size_t workerCount = std::min<size_t>(6, names.size());
    std::vector<std::thread> pool;
    pool.reserve(workerCount);
    for (size_t i = 0; i < workerCount; ++i) {
        pool.emplace_back([&]() {
            try {
                winrt::init_apartment(winrt::apartment_type::multi_threaded);
            } catch (...) {
            }
            for (;;) {
                const size_t idx = next.fetch_add(1);
                if (idx >= names.size()) {
                    return;
                }
                try {
                    const std::string utf8 =
                        getText(CCGSLAssetRepo::rawUrl(dir + "/" + names[idx]));
                    if (!utf8.empty()) {
                        std::lock_guard<std::mutex> lk(m);
                        eggMap[names[idx]] = utf8;
                    }
                } catch (...) {
                }
            }
        });
    }
    for (auto& t : pool) {
        t.join();
    }
    return eggMap;
}

// 拉取图标清单:优先 raw 清单文件(API 目录接口会被限流/403);
// 失败回退 API 目录清单。两者都失败时 iconUrl 调用方走
// guessIconUrl 命名规则猜测。
std::map<std::string, std::string> loadIcons(const GetTextFn& getText, const ListDirFn& listDir)
{
    std::map<std::string, std::string> iconMap;
    try {
        std::string utf8 = getText(CCGSLAssetRepo::rawUrl("SteamIcons-list.json"));
        // 容错:去掉可能的 UTF-8 BOM(nlohmann 不识别 BOM)。
        if (utf8.size() >= 3 && static_cast<unsigned char>(utf8[0]) == 0xEF
            && static_cast<unsigned char>(utf8[1]) == 0xBB
            && static_cast<unsigned char>(utf8[2]) == 0xBF) {
            utf8.erase(0, 3);
        }
        const json root = json::parse(utf8);
        if (root.is_object() && root.contains("icons") && root["icons"].is_array()) {
            for (const auto& e : root["icons"]) {
                if (e.is_string()) {
                    const std::string n = e.get<std::string>();
                    if (!n.empty()) {
                        iconMap[n] = CCGSLAssetRepo::rawUrl("SteamIcons/" + n);
                    }
                }
            }
        }
    } catch (...) {
    }
    if (iconMap.empty()) {
        for (const auto& n : listDir("SteamIcons")) {
            iconMap[n] = CCGSLAssetRepo::rawUrl("SteamIcons/" + n);
        }
    }
    return iconMap;
}

} // namespace

std::string CCGSLAssetRepo::rawBase()
{
    return kRawBase;
}

std::string CCGSLAssetRepo::rawUrl(const std::string& path)
{
    return std::string(kRawBase) + path;
}

std::string CCGSLAssetRepo::apiContentsUrl(const std::string& dir)
{
    return std::string(kApiContents) + dir;
}

CCGSLAssetRepo& CCGSLAssetRepo::instance()
{
    static CCGSLAssetRepo repo;
    return repo;
}

void CCGSLAssetRepo::ensureLoaded()
{
    if (m_loaded.load() || m_loading.load()) {
        return;
    }
    // 失败重试节流:60 秒内不重复发起。
    const long long nowMs = static_cast<long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (nowMs - m_lastAttemptMs < kRetryMs) {
            return;
        }
        m_lastAttemptMs = nowMs;
    }
    m_loading = true;
    std::thread([this]() {
        load();
        m_loading = false;
    }).detach();
}

bool CCGSLAssetRepo::ready() const
{
    return m_loaded.load();
}

std::string CCGSLAssetRepo::platformFolder()
{
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

void CCGSLAssetRepo::refresh()
{
    if (m_loading.load()) {
        return; // 正在抓:不重复发起(下次页面打开会再抓)
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_lastAttemptMs = 0; // 解除失败重试节流:这次是用户主动打开页面
    }
    m_loading = true;
    std::thread([this]() {
        load();
        m_loading = false;
    }).detach();
}

void CCGSLAssetRepo::reload()
{
    if (m_loading.load()) {
        return;
    }
    m_loaded = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_lastAttemptMs = 0; // 解除失败重试节流
    }
    ensureLoaded();
}

std::string CCGSLAssetRepo::eggText(const std::string& fileName) const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    const auto it = m_eggs.find(fileName);
    return it == m_eggs.end() ? std::string() : it->second;
}

std::vector<std::string> CCGSLAssetRepo::eggNames() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    std::vector<std::string> names;
    names.reserve(m_eggs.size());
    for (const auto& entry : m_eggs) {
        names.push_back(entry.first);
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::string CCGSLAssetRepo::eggTranscode(const std::string& fileName) const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    const auto it = m_transcode.find(fileName);
    return it == m_transcode.end() ? std::string() : it->second;
}

std::string CCGSLAssetRepo::iconUrl(const std::vector<std::string>& candidates) const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    for (const auto& c : candidates) {
        const auto it = m_icons.find(c);
        if (it != m_icons.end()) {
            return it->second;
        }
    }
    return std::string();
}

std::string CCGSLAssetRepo::guessIconUrl(const std::string& key) const
{
    if (key.empty()) {
        return std::string();
    }
    std::lock_guard<std::mutex> lk(m_mutex);
    // 清单可用时按清单精确匹配(不存在的图标不猜,保持首字母占位);
    // 清单为空(API 被限流/清单拉取失败)才按命名规则猜。
    if (!m_icons.empty()) {
        return std::string();
    }
    // SteamIcons 命名规则固定为 egg-<stem>.jpg,key 即 egg 文件名 stem。
    return rawUrl("SteamIcons/" + key + ".jpg");
}

void CCGSLAssetRepo::setReadyCallback(ReadyCallback cb)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    m_readyCb = std::move(cb);
}

void CCGSLAssetRepo::setFailedCallback(ReadyCallback cb)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    m_failedCb = std::move(cb);
}

void CCGSLAssetRepo::load()
{
    const auto t0 = std::chrono::steady_clock::now();
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(kHttpUserAgent);

        const auto getText = [&](const std::string& url) -> std::string {
            const auto text = client.GetStringAsync(
                winrt::Windows::Foundation::Uri(utf8ToWide(url))).get();
            return winrt::to_string(text);
        };
        const auto listDir = [&](const std::string& dir) {
            std::vector<std::string> names;
            try {
                const std::string utf8 = getText(apiContentsUrl(dir));
                const json arr = json::parse(utf8);
                if (arr.is_array()) {
                    for (const auto& e : arr) {
                        if (!e.is_object()) {
                            continue;
                        }
                        const std::string name = e.value("name", "");
                        const std::string type = e.value("type", "");
                        if (!name.empty() && type == "file") {
                            names.push_back(name);
                        }
                    }
                }
            } catch (...) {
            }
            return names;
        };

        std::map<std::string, std::string> transcodeMap;
        std::map<std::string, std::string> eggMap = loadEggs(getText, listDir, &transcodeMap);
        std::map<std::string, std::string> iconMap = loadIcons(getText, listDir);

        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_eggs = std::move(eggMap);
            m_icons = std::move(iconMap);
            m_transcode = std::move(transcodeMap);
        }
        m_loaded = true;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        CCGSL_LOG_INFO("assetrepo: loaded " + std::to_string(m_eggs.size()) + " eggs, "
                       + std::to_string(m_icons.size()) + " icons in "
                       + std::to_string(ms) + " ms");

        ReadyCallback cb;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            cb = m_readyCb;
        }
        if (cb) {
            try {
                cb();
            } catch (...) {
            }
        }
    } catch (...) {
        CCGSL_LOG_WARNING("assetrepo: load failed");
        ReadyCallback cb;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            cb = m_failedCb;
        }
        if (cb) {
            try {
                cb();
            } catch (...) {
            }
        }
    }
}

} // namespace ccgsl
