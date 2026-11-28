/*
 * CCGSL - CoreCreateGameServerLauncher
 * 创云(CoreYun)后端客户端 + 核心/加载器/推荐知识:
 * HTTP 客户端、JDK 下载地址、核心与构建列表、加载器识别与推荐。
 *
 * F-229:由 core/CCGSLMcpServer.cpp(3156 行)按变更轴机械拆分而来 ——
 * 实现逐字节搬移,类声明头 core/CCGSLMcpServer.h 未改动。
 */
#include "pch.h"

#include "CCGSLMcpServer.h"
#include "CCGSLMcpServerDetail.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Web.Http.h>

#include "CCGSLCommon.h"
#include "CCGSLCoreMirrors.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLDownloadEntries.h"
#include "CCGSLFileUtils.h"
#include "CCGSLCoreYunFileSelection.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <io.h>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

namespace ccgsl {

namespace mcpdetail {

// MCP 和下载页共用官方镜像基地址。
std::wstring coreyunBaseW()
{
    return utf8ToWide(coreMirrorsApiBase());
}

// 同步 HTTP GET(JSON 响应)。MCP 服务线程调用。
json syncGetJson(const std::wstring& url, int timeoutSec)
{
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"Mozilla/5.0 CCGSL-MCP/1.0");
        auto async = client.GetAsync(winrt::Windows::Foundation::Uri(url));
        if (async.wait_for(std::chrono::seconds(timeoutSec))
            != winrt::Windows::Foundation::AsyncStatus::Completed) {
            async.Cancel();
            return json{{"__error", "请求超时"}};
        }
        const auto resp = async.GetResults();
        if (!resp.IsSuccessStatusCode()) {
            return json{{"__error",
                         "HTTP " + std::to_string(static_cast<int>(resp.StatusCode()))}};
        }
        const auto body = resp.Content().ReadAsStringAsync().get();
        try {
            return json::parse(winrt::to_string(body));
        } catch (...) {
            return json{{"__error", "响应解析失败"}};
        }
    } catch (const std::exception& e) {
        return json{{"__error", e.what()}};
    }
}

json coreyunTypes()
{
    return syncGetJson(coreyunBaseW() + L"/types");
}

// 同步 POST JSON(WinRT HttpClient)。MCP 服务线程调用。
json syncPostJson(const std::wstring& url, const json& body, int timeoutSec)
{
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"Mozilla/5.0 CCGSL-MCP/1.0");
        winrt::Windows::Web::Http::HttpStringContent content(
            winrt::hstring(utf8ToWide(body.dump())),
            winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8,
            L"application/json");
        auto async = client.PostAsync(winrt::Windows::Foundation::Uri(url), content);
        if (async.wait_for(std::chrono::seconds(timeoutSec))
            != winrt::Windows::Foundation::AsyncStatus::Completed) {
            async.Cancel();
            return json{{"__error", "请求超时"}};
        }
        const auto resp = async.GetResults();
        if (!resp.IsSuccessStatusCode()) {
            return json{{"__error",
                         "HTTP " + std::to_string(static_cast<int>(resp.StatusCode()))}};
        }
        const auto respBody = resp.Content().ReadAsStringAsync().get();
        try {
            return json::parse(winrt::to_string(respBody));
        } catch (...) {
            return json{{"__error", "响应不是 JSON"}};
        }
    } catch (const std::exception& e) {
        return json{{"__error", e.what()}};
    } catch (...) {
        return json{{"__error", "请求失败"}};
    }
}

// 芯创云 OpenList JDK 解析(与软件内 Java 页同一数据源):
// /JAVA-JDK → 大版本目录 → windows 平台目录(优先 x64)→ zip → fs/get 签名直链。
// 任一步失败返回空字符串(调用方回退 Adoptium 官方源)。
std::string coreyunJdkZipUrl(int major)
{
    constexpr auto kFsList = L"https://openlist.coreyun.net/api/fs/list";
    constexpr auto kFsGet = L"https://openlist.coreyun.net/api/fs/get";
    const auto listArgs = [](const std::string& path) {
        return json{{"path", path}, {"page", 1}, {"per_page", 200}, {"refresh", false}};
    };
    auto contentOf = [](const json& v) {
        return v.is_object() && !v.contains("__error")
                   ? v.value("data", json::object()).value("content", json::array())
                   : json::array();
    };
    std::string verDir;
    for (const auto& e : contentOf(syncPostJson(kFsList, listArgs("/JAVA-JDK")))) {
        if (!e.is_object() || !e.value("is_dir", false)) {
            continue;
        }
        const std::string name = jsonString(e, "name");
        if (toLower(name).rfind("jdk", 0) != 0) {
            continue;
        }
        const size_t dash = name.find('-');
        const std::string tail = dash == std::string::npos ? name : name.substr(dash + 1);
        std::string num;
        for (const char ch : tail) {
            if (ch >= '0' && ch <= '9') {
                num += ch;
            } else if (!num.empty()) {
                break;
            }
        }
        int ver = 0;
        try {
            ver = std::stoi(num);
        } catch (...) {
        }
        if (ver == major) {
            verDir = "/JAVA-JDK/" + name;
            break;
        }
    }
    if (verDir.empty()) {
        return std::string();
    }
    std::string platDir;
    std::string platFallback;
    for (const auto& e : contentOf(syncPostJson(kFsList, listArgs(verDir)))) {
        if (!e.is_object() || !e.value("is_dir", false)) {
            continue;
        }
        const std::string low = toLower(jsonString(e, "name"));
        if (low.find("windows") == std::string::npos) {
            continue;
        }
        if (low.find("x64") != std::string::npos || low.find("amd64") != std::string::npos
            || low.find("x86_64") != std::string::npos) {
            platDir = jsonString(e, "name");
        } else if ((low.find("64") != std::string::npos || low.find("x86") != std::string::npos)
                   && platFallback.empty()) {
            platFallback = jsonString(e, "name");
        }
    }
    if (platDir.empty()) {
        platDir = platFallback;
    }
    if (platDir.empty()) {
        return std::string();
    }
    std::string pick;
    std::string pickFallback;
    for (const auto& e : contentOf(syncPostJson(kFsList, listArgs(verDir + "/" + platDir)))) {
        if (!e.is_object() || e.value("is_dir", false)) {
            continue;
        }
        const std::string name = jsonString(e, "name");
        if (name.empty()) {
            continue;
        }
        if (endsWith(toLower(name), ".zip")) {
            pick = name;
            break;
        }
        if (pickFallback.empty()) {
            pickFallback = name;
        }
    }
    if (pick.empty()) {
        pick = pickFallback;
    }
    if (pick.empty()) {
        return std::string();
    }
    const json g = syncPostJson(kFsGet,
                                json{{"path", verDir + "/" + platDir + "/" + pick},
                                     {"password", ""}});
    if (g.is_object() && !g.contains("__error")) {
        const std::string raw = jsonString(g.value("data", json::object()), "raw_url");
        if (!raw.empty()) {
            return raw;
        }
    }
    return std::string();
}

json coreyunVersions(const std::string& type)
{
    return syncGetJson(coreyunBaseW() + L"/types/" + utf8ToWide(type) + L"/versions");
}

json coreyunBuilds(const std::string& type, const std::string& mcVersion)
{
    // 分页拉全量:count 为构建总数,单页 25,按 offset 逐页合并
    // (各页顺序即新→旧);首请求失败原样返回错误,后续页失败用已拉到的部分。
    json out = json::object();
    json all = json::array();
    size_t offset = 0;
    size_t total = 0;
    for (;;) {
        json page = syncGetJson(coreyunBaseW() + L"/types/" + utf8ToWide(type)
                                + L"/versions/" + utf8ToWide(mcVersion)
                                + L"?offset=" + std::to_wstring(offset) + L"&limit=25");
        if (!page.is_object()) {
            if (offset == 0) {
                return page;
            }
            break;
        }
        if (total == 0 && page.contains("count") && page["count"].is_number_integer()) {
            total = static_cast<size_t>(page["count"].get<long long>());
        }
        const json builds = page.value("builds", json::array());
        const size_t n = builds.is_array() ? builds.size() : 0;
        if (builds.is_array()) {
            for (const auto& b : builds) {
                all.push_back(b);
            }
        }
        offset += n;
        if (n == 0 || (total > 0 && offset >= total)) {
            break;
        }
    }
    // Keep request identity for existing internal one-argument consumers.
    // The original per-build/file metadata remains intact until selection.
    out["type"] = type;
    out["game_version"] = mcVersion;
    out["builds"] = all;
    return out;
}

// CoreYun 构建列表 → 归一化 [{build, file, size, url}]。
json normalizeBuilds(const json& raw, const std::string& type,
                     const std::string& mcVersion, std::string* selectionError)
{
    json out = json::array();
    if (selectionError) selectionError->clear();
    if (!raw.is_object() || !raw.contains("builds") || !raw["builds"].is_array()) {
        return out;
    }
    const auto requestedType = type.empty() ? jsonString(raw, "type") : type;
    const auto requestedMc = mcVersion.empty() ? jsonString(raw, "game_version") : mcVersion;
    if (requestedType.empty() || requestedMc.empty()) {
        if (selectionError) *selectionError = "核心类型或游戏版本信息不完整，请刷新后重试。";
        return out;
    }
    for (const auto& b : raw["builds"]) {
        if (!b.is_object()) {
            continue;
        }
        const auto selected = selectCoreYunWindowsCoreFile(b, requestedType, requestedMc);
        if (!selected.ok()) {
            const std::string reason = coreYunFileSelectionMessage(selected.status);
            if (selectionError && selectionError->empty()) *selectionError = reason;
            CCGSL_LOG_WARNING("MCP coreyun skipped build: " + reason);
            continue;
        }
        // Preserve the selected file's public hash/platform/kind metadata while
        // retaining the existing build/file/size/url normalization contract.
        json normalized = selected.file;
        normalized["build"] = jsonString(b, "build").empty() ? jsonString(b, "folder") : jsonString(b, "build");
        normalized["file"] = jsonString(selected.file, "file");
        normalized["size"] = jget(selected.file, "size", static_cast<long long>(0));
        normalized["url"] = jsonString(selected.file, "url");
        out.push_back(std::move(normalized));
    }
    return out;
}

// 文本里第一个 X.Y(.Z) 版本号。
std::string firstVersionIn(const std::string& text)
{
    static const std::regex re(R"(\d{1,2}\.\d{1,2}(?:\.\d{1,2})?)");
    std::smatch m;
    return std::regex_search(text, m, re) ? m[0].str() : std::string();
}

// 核心类型 → CoreYun 类型键(缓存的 types 列表内大小写不敏感匹配)。
//
// 缓存只在**成功**时写入(F-197)。原来用函数内 `static std::once_flag` +
// `static json`:coreyunTypes() 在超时 / 非 2xx / 解析失败时返回
// {"__error": …}(见 syncGetJson),这个错误对象同样被 call_once 永久固化,
// 而下面的判定只看 contains("types") 不看 __error —— 于是**首次请求失败**之后,
// "加载器 → 类型键"的动态匹配在本进程内永远退化为静态兜底表,且 once_flag
// 无法重置、没有任何失效或重试入口。
// 现在:只有拉到的对象确实带 types 数组才写缓存,失败一律不写 → 下次调用自然重试;
// 成功仍然只拉取一次。判定与读取都在同一把锁内,所以跨 MCP 分发线程
// (stdin 与 HTTP 客户端线程)的并发仍然收敛成一次请求,也没有数据竞争
// (与 call_once 相同的收敛语义,只是不再固化失败)。
// 单调毫秒(退避窗口用;不受系统时间调整影响)。
long long steadyMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string coreyunTypeKey(const std::string& loader)
{
    // F-197:缓存只在**成功**时写入(失败可重试,不再用 call_once 固化失败);
    // 但"每次调用都重试"在持续断网时要付一次 30 秒超时的代价,所以失败后加
    // **退避窗口**:窗口内直接用兜底表,不再打网络;窗口过去后自然重试。
    static constexpr long long kRetryBackoffMs = 30000;
    static std::mutex typesMutex;
    static json typesCache = json();
    static bool typesLoaded = false;
    static long long lastFailureMs = 0;  // 0 = 还没有失败过
    const std::string want = toLower(loader);
    std::lock_guard<std::mutex> lock(typesMutex);
    const long long now = steadyMs();
    const bool inBackoff = !typesLoaded && lastFailureMs != 0
                           && now - lastFailureMs < kRetryBackoffMs;
    if (!typesLoaded && !inBackoff) {
        json fetched = coreyunTypes();
        if (fetched.is_object() && fetched.contains("types") && fetched["types"].is_array()) {
            typesCache = std::move(fetched);
            typesLoaded = true;
            lastFailureMs = 0;
        } else {
            lastFailureMs = now;  // 失败:记时间,窗口内不再重试
        }
    }
    if (typesCache.is_object() && typesCache.contains("types")
        && typesCache["types"].is_array()) {
        for (const auto& t : typesCache["types"]) {
            if (!t.is_object()) {
                continue;
            }
            const std::string name = toLower(jsonString(t, "name"));
            const std::string key = jsonString(t, "type");
            if (name == want || toLower(key) == want
                || (want == "purpur" && name.find("purpur") != std::string::npos)) {
                return key;
            }
        }
    }
    // 常见映射兜底。
    static const std::map<std::string, std::string> kFallback = {
        {"paper", "PAPER"}, {"purpur", "PURPUR"}, {"spigot", "SPIGOT"},
        {"folia", "FOLIA"}, {"forge", "FORGE"}, {"neoforge", "NEOFORGE"},
        {"fabric", "FABRIC"}, {"quilt", "QUILT"}, {"velocity", "VELOCITY"},
        {"waterfall", "WATERFALL"}, {"bungeecord", "BUNGEECORD"},
    };
    const auto it = kFallback.find(want);
    return it == kFallback.end() ? std::string() : it->second;
}

// 推荐加载器:按需求文本 / 显式指定推导。
std::string inferLoader(const std::string& requirements, const std::string& explicitLoader)
{
    if (!explicitLoader.empty()) {
        const std::string canonical = ccgsl::canonicalCoreType(explicitLoader);
        return canonical.empty() ? toLower(trim(explicitLoader)) : canonical;
    }
    const std::string t = toLower(requirements);
    if (t.find("neoforge") != std::string::npos || t.find("neo forge") != std::string::npos) return "neoforge";
    if (t.find("fabric") != std::string::npos) return "fabric";
    if (t.find("forge") != std::string::npos) return "forge";
    if (t.find("folia") != std::string::npos) return "folia";
    if (t.find("purpur") != std::string::npos) return "purpur";
    if (t.find("mod") != std::string::npos || t.find("模组") != std::string::npos
        || t.find("整合包") != std::string::npos) {
        return "forge"; // 提到模组但未指定加载器时默认 Forge(生态最全)
    }
    return "paper"; // 默认插件服
}

// 插件/模组推荐知识库(按核心类型)。
json recommendAddons(const std::string& coreType)
{
    const std::string t = toLower(coreType);
    json list = json::array();
    const auto add = [&list](const std::string& name, const std::string& purpose,
                             const std::string& category, const std::string& source) {
        list.push_back(json{{"name", name}, {"purpose", purpose},
                            {"category", category}, {"source", source}});
    };
    // 分组来自 ccgsl::coreRecommendGroupOf(单一实现,规则在 CCGSLCoreRules.h):
    // 改前这里逐字列了 5 份家族名单,与 recommendReasons 那份已经漂移。
    const std::string group = ccgsl::coreRecommendGroupOf(t);
    if (group == "folia") {
        add("Chunky", "世界预生成,减轻玩家跑图卡顿(Folia 专用版)", "plugin", "modrinth");
        add("LuckPerms", "权限管理", "plugin", "modrinth");
        add("MiniPlaceholders", "占位符扩展", "plugin", "modrinth");
    } else if (group == "paper") {
        add("EssentialsX", "基础指令/经济/传送等必备插件", "plugin", "modrinth");
        add("LuckPerms", "权限组管理", "plugin", "modrinth");
        add("Vault", "经济 API(多数插件依赖)", "plugin", "modrinth");
        add("CoreProtect", "方块/容器操作记录与回滚", "plugin", "modrinth");
        add("ViaVersion", "允许新版本客户端进入", "plugin", "modrinth");
        add("Chunky", "世界预生成,减轻玩家跑图卡顿", "plugin", "modrinth");
    } else if (group == "forge") {
        add("JEI / EMI", "物品配方查询", "mod", "curseforge");
        add("JourneyMap / Xaero's Map", "小地图与大地图", "mod", "curseforge");
        add("FTB Chunks", "领地与区块认领", "mod", "curseforge");
        add("Chunky", "世界预生成", "mod", "modrinth");
        add("Spark", "性能剖析", "mod", "modrinth");
    } else if (group == "fabric") {
        add("Fabric API", "Fabric 模组基础依赖", "mod", "modrinth");
        add("Lithium", "服务端性能优化", "mod", "modrinth");
        add("FerriteCore", "内存占用优化", "mod", "modrinth");
        add("Chunky", "世界预生成", "mod", "modrinth");
        add("Spark", "性能剖析", "mod", "modrinth");
    } else if (group == "proxy") {
        add("ViaVersion", "跨版本转发(各后端需装)", "plugin", "modrinth");
        add("Geyser", "基岩版玩家接入 Java 版", "plugin", "modrinth");
        add("LuckPerms", "群组级权限(需后端配合)", "plugin", "modrinth");
    }
    return list;
}

// 推荐理由(与加载器/玩家数相关的中文说明)。
std::vector<std::string> recommendReasons(const std::string& loader, int playerCount)
{
    std::vector<std::string> r;
    const std::string t = toLower(loader);
    // 插件平台服务端(paper/purpur/pufferfish/leaves/spigot/folia/canvas)——
    // 改前这里只列 paper/purpur/spigot/folia,与上面的推荐列表已经漂移:
    // pufferfish/leaves 能拿到插件推荐,却拿不到"插件服生态成熟"的理由(F-198)。
    if (ccgsl::isPluginServerCore(t)) {
        r.push_back("插件服生态成熟,管理功能齐全,适合大多数生存/小游戏服务器");
        if (t == "purpur") {
            r.push_back("Purpur 在 Paper 基础上提供更多可配置项与性能优化");
        }
        if (t == "folia") {
            r.push_back("Folia 多线程分区化,适合大型服务器");
        }
        if (playerCount >= kPlayerCountForChunky) {
            r.push_back("玩家较多,建议配合 Chunky 预生成世界");
        }
    } else if (t == "forge" || t == "neoforge") {
        r.push_back("Forge 模组生态最丰富,适合重度模组玩法");
    } else if (t == "fabric" || t == "quilt") {
        r.push_back("Fabric 轻量高效,模组更新快");
    }
    if (playerCount <= 0) {
        r.push_back("玩家数未指定,按 10 人以内配置内存");
    }
    return r;
}

// 下载核心构建(多个工具共用):返回 {ok, file, path, existed} 或 {ok:false, error}。
json downloadCoreImpl(const std::string& type, const std::string& mc, const std::string& build)
{
    if (type.empty() || mc.empty() || build.empty()) {
        return json{{"ok", false}, {"error", "缺少 type/mc_version/build"}};
    }
    const json raw = coreyunBuilds(type, mc);
    std::string selectionError;
    const json builds = normalizeBuilds(raw, type, mc, &selectionError);
    std::string file;
    std::string url;
    for (const auto& b : builds) {
        if (jsonString(b, "build") == build) {
            file = jsonString(b, "file");
            url = jsonString(b, "url");
            break;
        }
    }
    if (url.empty()) {
        // A specifically requested but unsafe/ambiguous build should explain
        // the selection failure instead of being disguised as a missing build.
        for (const auto& row : jsonArray(raw, "builds")) {
            const auto label = jsonString(row, "build").empty() ? jsonString(row, "folder") : jsonString(row, "build");
            if (label != build) continue;
            const auto selected = selectCoreYunWindowsCoreFile(row, type, mc);
            if (!selected.ok()) return json{{"ok", false}, {"error", coreYunFileSelectionMessage(selected.status)}};
        }
        if (builds.empty() && !selectionError.empty())
            return json{{"ok", false}, {"error", selectionError}};
        return json{{"ok", false}, {"error", "未找到该构建"}};
    }
    const std::string dest = dataPath("CCGSL/Downloads/" + file);
    std::error_code ec;
    // dataPath 返回值可能含非 ASCII(应用装在中文目录)→ 必须转宽 path。
    std::filesystem::create_directories(fsPath(dataPath("CCGSL/Downloads")), ec);
    if (fileExists(dest) && fileSize(dest) > 0) {
        CCGSLDownloadEntries::instance().addCoreEntry(
            file, json{{"size", fileSize(dest)},
                       {"time", std::chrono::system_clock::now().time_since_epoch().count()},
                       {"core_type", type},
                       {"mc_version", mc},
                       {"build", build}});
        return json{{"ok", true}, {"file", file}, {"path", dest}, {"existed", true}};
    }
    HttpFileSpec spec;
    spec.url = url;
    spec.target = dest;
    spec.displayName = file;
    std::string err;
    if (!httpDownloadFile(spec, &err)) {
        return json{{"ok", false}, {"error", err}};
    }
    CCGSLDownloadEntries::instance().addCoreEntry(
        file, json{{"size", fileSize(dest)},
                   {"time", std::chrono::system_clock::now().time_since_epoch().count()},
                   {"core_type", type},
                   {"mc_version", mc},
                   {"build", build}});
    return json{{"ok", true}, {"file", file}, {"path", dest}};
}

} // namespace mcpdetail

} // namespace ccgsl
