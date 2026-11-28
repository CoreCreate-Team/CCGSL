/*
 * CCGSL - CoreCreateGameServerLauncher
 * Modrinth 项目/版本解析 + CurseForge 项目查询(附加包来源)。
 *
 * F-229:由 core/CCGSLMcpServer.cpp(3156 行)按变更轴机械拆分而来 ——
 * 实现逐字节搬移,类声明头 core/CCGSLMcpServer.h 未改动。
 */
#include "pch.h"

#include "CCGSLMcpServer.h"
#include "CCGSLMcpServerDetail.h"

#include "CCGSLCommon.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLSteamService.h"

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

ResolveModrinthResult resolveModrinthFile(const std::string& slug, const std::string& mc,
                                         const std::string& loader, const std::string& category)
{
    ResolveModrinthResult r;
    const std::wstring url = std::wstring(kModrinthApi) + L"/project/" + utf8ToWide(urlEncode(slug))
                             + L"/version";
    const json raw = syncGetJson(url);
    if (raw.is_object() && raw.contains("__error")) {
        r.error = jsonString(raw, "__error");
        return r;
    }
    if (!raw.is_array()) {
        r.error = "Modrinth 响应格式异常";
        return r;
    }
    const bool wantMod = (category == "mods");
    // 数组元素取值:jsonString 只支持 {对象,key},标量数组元素必须直接取,
    // 否则永远返回空,MC 版本/加载器匹配全部落空 → 乱装版本。
    const auto strElm = [](const json& v) -> std::string {
        return v.is_string() ? v.get<std::string>() : std::string();
    };
    // 目标加载器集合:mod 精确;插件按纸面家族宽松(paper/spigot/bukkit/purpur 互相兼容)。
    const auto loaderMatches = [wantMod, &loader, &strElm](const json& loaders) {
        if (!loaders.is_array()) {
            return false;
        }
        for (const auto& l : loaders) {
            const std::string ls = toLower(strElm(l));
            if (wantMod) {
                if (!loader.empty() && ls == loader) {
                    return true;
                }
                // 未推断出加载器时:文件只要面向任一 mod 加载器即算匹配(带 mc 兜底)。
                if (loader.empty()
                    && (ls == "forge" || ls == "neoforge" || ls == "fabric" || ls == "quilt")) {
                    return true;
                }
            } else {
                if (ls == "paper" || ls == "spigot" || ls == "bukkit" || ls == "purpur"
                    || ls == "folia" || ls == "velocity" || ls == "waterfall"
                    || ls == "bungeecord") {
                    return true;
                }
            }
        }
        return false;
    };
    const auto pickFile = [](const json& files) -> const json* {
        const json* chosen = nullptr;
        for (const auto& f : files) {
            if (!f.is_object() || jsonString(f, "url").empty()) {
                continue;
            }
            if (!chosen || f.value("primary", false)) {
                chosen = &f;
            }
        }
        return chosen;
    };
    const auto summary = [&strElm](const json& v) {
        std::string s = "v" + jsonString(v, "version_number") + "("
                        + jsonString(v, "version_type") + ",适配MC ";
        const json g = v.value("game_versions", json::array());
        if (g.is_array() && !g.empty()) {
            for (size_t i = 0; i < g.size() && i < 4; ++i) {
                if (i) {
                    s += "/";
                }
                s += strElm(g[i]);
            }
            if (g.size() > 4) {
                s += "…共" + std::to_string(g.size()) + "个";
            }
        } else {
            s += "未知";
        }
        return s + ")";
    };
    // 遍历版本(Modrinth 按发布时间倒序):收集 精确/次选 与 可用版本摘要。
    const json* firstGameFile = nullptr;      // mc+loader 任意 version_type 的首个文件对象
    const json* fallbackVersion = nullptr;   // 对应版本对象(提取依赖用)
    std::string avail;                        // 可用版本摘要(报错时附上,供 AI 决策)
    size_t availCount = 0;
    r.deps = json::array();
    for (const auto& v : raw) {
        if (!v.is_object() || !v.contains("files") || !v["files"].is_array()) {
            continue;
        }
        const json* file = pickFile(v["files"]);
        if (!file) {
            continue;
        }
        if (availCount < 6) {
            if (!avail.empty()) {
                avail += ", ";
            }
            avail += summary(v);
            ++availCount;
        }
        bool gameOk = mc.empty();
        if (!mc.empty()) {
            const json games = v.value("game_versions", json::array());
            if (games.is_array()) {
                for (const auto& g : games) {
                    if (strElm(g) == mc) {
                        gameOk = true;
                        break;
                    }
                }
            }
        }
        if (!gameOk || !loaderMatches(v.value("loaders", json::array()))) {
            continue;
        }
        if (toLower(jsonString(v, "version_type")) == "release") {
            r.url = jsonString(*file, "url");
            r.file = jsonString(*file, "filename");
            r.info = summary(v) + " games=" + v.value("game_versions", json::array()).dump()
                      + " loaders=" + v.value("loaders", json::array()).dump();
            // 收集 required 依赖(如 AE2→guideme):按上游锁定的 version_id 递归安装。
            const json deps = v.value("dependencies", json::array());
            if (deps.is_array()) {
                for (const auto& d : deps) {
                    if (d.is_object()
                        && toLower(jsonString(d, "dependency_type")) == "required") {
                        r.deps.push_back(json{
                            {"version_id", jsonString(d, "version_id")},
                            {"project_id", jsonString(d, "project_id")},
                            {"file_name", jsonString(d, "file_name")}});
                    }
                }
            }
            r.ok = true; return r;
        }
        if (!firstGameFile) {
            firstGameFile = file;
            fallbackVersion = &v;
            r.info = summary(v);
        }
    }
    if (firstGameFile) {
        r.url = jsonString(*firstGameFile, "url");
        r.file = jsonString(*firstGameFile, "filename");
        if (fallbackVersion && fallbackVersion->is_object()) {
            const json deps = fallbackVersion->value("dependencies", json::array());
            if (deps.is_array()) {
                for (const auto& d : deps) {
                    if (d.is_object()
                        && toLower(jsonString(d, "dependency_type")) == "required") {
                        r.deps.push_back(json{
                            {"version_id", jsonString(d, "version_id")},
                            {"project_id", jsonString(d, "project_id")},
                            {"file_name", jsonString(d, "file_name")}});
                    }
                }
            }
        }
        r.ok = (!r.url.empty() && !r.file.empty());
        return r;
    }
    // 严格失败:不装不兼容版本,附可用版本供 AI 换版本/换项目。
    r.error = "Modrinth 上没有同时适配 MC " + (mc.empty() ? std::string("(未指定)") : mc)
          + " 与加载器 " + (loader.empty() ? std::string("(未指定)") : loader)
          + " 的 " + (wantMod ? "模组" : "插件") + " 版本(slug=" + slug + ");"
          + (avail.empty() ? std::string() : "该项目可用版本: " + avail)
          + ";请更换项目、MC 版本或改用 url 直下。";
    return r;
}

// 按 version_id 解析依赖文件(上游锁定版本):GET /version/{id} → 主文件。
bool resolveModrinthVersionFile(const std::string& versionId, std::string& outUrl,
                                std::string& outFile, std::string& err)
{
    const std::wstring url = std::wstring(kModrinthApi) + L"/version/" + utf8ToWide(urlEncode(versionId));
    const json v = syncGetJson(url);
    if (!v.is_object() || v.contains("__error")) {
        err = "依赖版本解析失败: " + versionId;
        return false;
    }
    const json files = v.value("files", json::array());
    for (const auto& f : files) {
        if (f.is_object() && f.value("primary", false) && !jsonString(f, "url").empty()) {
            outUrl = jsonString(f, "url");
            outFile = jsonString(f, "filename");
            return true;
        }
    }
    for (const auto& f : files) {
        if (f.is_object() && !jsonString(f, "url").empty()) {
            outUrl = jsonString(f, "url");
            outFile = jsonString(f, "filename");
            return true;
        }
    }
    err = "依赖版本无文件: " + versionId;
    return false;
}

// project_id → slug(依赖回退匹配用)。
std::string projectSlugById(const std::string& id)
{
    const std::wstring url = std::wstring(kModrinthApi) + L"/project/" + utf8ToWide(urlEncode(id));
    const json raw = syncGetJson(url);
    return raw.is_object() ? jsonString(raw, "slug") : std::string();
}

// CurseForge 项目查询(经 cfwidget 无 key 代理;官网 API 有 Cloudflare 防护不可直连)。
// slug 或 projectId 二选一(slug 索引不全时可用数字项目 id)。
// 返回适配 mc/loader 的版本列表(含 mediafilez 直链),release 优先。
json curseforgeLookup(const std::string& slug, const std::string& projectId,
                      const std::string& mc, const std::string& loader)
{
    std::wstring url;
    if (!slug.empty()) {
        url = L"https://api.cfwidget.com/minecraft/mc-mods/" + utf8ToWide(urlEncode(slug));
    } else {
        url = L"https://api.cfwidget.com/" + utf8ToWide(projectId);
    }
    const json raw = syncGetJson(url, 30);
    if (raw.is_object() && raw.contains("__error")) {
        // 数据源 404(如 slug 在该源不存在)给可操作提示。
        const std::string inner = jsonString(raw, "__error");
        std::string hint;
        if (inner.find("404") != std::string::npos && !slug.empty()) {
            hint = "该 slug 在当前数据源不存在,可改用 cf_project_id 查询"
                   "(项目页 URL 里 /mc-mods/ 后的数字)";
        }
        return json{{"ok", false},
                    {"error", "CurseForge 查询失败: " + inner
                                   + (hint.empty() ? "" : "。" + hint)}};
    }
    if (!raw.is_object() || !raw.contains("files")) {
        return json{{"ok", false}, {"error", "未找到 CurseForge 项目: " + slug}};
    }
    const auto isLoaderWord = [](const std::string& s) {
        const std::string l = toLower(s);
        return l == "forge" || l == "neoforge" || l == "fabric" || l == "quilt";
    };
    const std::string wantLoader = toLower(loader);
    json vers = json::array();
    const json files = raw.value("files", json::array());
    for (const auto& f : files) {
        if (!f.is_object()) {
            continue;
        }
        const json fv = f.value("versions", json::array());
        std::vector<std::string> vs;
        if (fv.is_array()) {
            for (const auto& v : fv) {
                const std::string s = v.is_string() ? v.get<std::string>() : std::string();
                if (!s.empty() && s != "Client" && s != "Server") {
                    vs.push_back(s);
                }
            }
        }
        bool gameOk = mc.empty();
        for (const auto& s : vs) {
            if (s == mc) {
                gameOk = true;
            }
        }
        if (!gameOk) {
            continue;
        }
        bool loaderOk = wantLoader.empty();
        for (const auto& s : vs) {
            if (isLoaderWord(s)) {
                if (wantLoader.empty() || toLower(s) == wantLoader) {
                    loaderOk = true;
                }
            }
        }
        if (!loaderOk) {
            continue;
        }
        const int64_t fid = f.value("id", static_cast<int64_t>(0));
        vers.push_back(json{
            {"file_id", fid},
            {"name", jsonString(f, "name")},
            {"version", jsonString(f, "version")},
            {"type", jsonString(f, "type")},
            {"versions", fv},
            {"size", f.value("filesize", static_cast<int64_t>(0))},
            {"url", "https://mediafilez.forgecdn.net/files/" + std::to_string(fid / 1000)
                        + "/" + std::to_string(fid % 1000) + "/" + jsonString(f, "name")}});
        if (vers.size() >= kMaxVersionsListed) {
            break;
        }
    }
    if (vers.empty()) {
        return json{{"ok", false},
                    {"error", "CurseForge 项目 " + slug + " 没有适配 MC "
                                  + (mc.empty() ? std::string("(未指定)") : mc)
                                  + (loader.empty() ? std::string() : " + " + loader)
                                  + " 的版本;请用 web_search 确认正确的项目 slug"}};
    }
    // release 优先排序。
    std::stable_sort(vers.begin(), vers.end(), [](const json& a, const json& b) {
        const bool ar = jsonString(a, "type") == "release";
        const bool br = jsonString(b, "type") == "release";
        return ar && !br;
    });
    const json dl = raw.value("downloads", json::object());
    return json{{"ok", true}, {"slug", slug}, {"title", jsonString(raw, "title")},
                {"downloads_total", dl.is_object() ? dl.value("total", 0) : 0},
                {"versions", vers}};
}

// loader → Modrinth 搜索 facets 分类(派生自 ccgsl::modrinthLoaderFor 单一
// 实现;未识别时按纸面家族默认)。
std::string modrinthFacetCategory(const std::string& loader)
{
    const std::string c = ccgsl::modrinthLoaderFor(ccgsl::canonicalCoreType(loader));
    return c.empty() ? "paper" : c;
}

// MC 版本 + 加载器 → Modrinth facets 查询参数(单一实现)。
// 两个调用点(ccgsl.search_mods 工具与另一个 MCP 搜索入口)必须发出逐字节
// 相同的 facets:顺序固定 versions 在前、categories 在后,任一项为空则不出现
// 对应分组(空 = 两端都没给,返回空串由调用方决定不加该参数)。
std::string modrinthFacetsParam(const std::string& mcVersion, const std::string& loader)
{
    if (mcVersion.empty() && loader.empty()) {
        return std::string();
    }
    std::string facets = "[";
    if (!mcVersion.empty()) {
        facets += "[\"versions:" + mcVersion + "\"]";
    }
    if (!loader.empty()) {
        if (!mcVersion.empty()) {
            facets += ",";
        }
        facets += "[\"categories:" + modrinthFacetCategory(loader) + "\"]";
    }
    facets += "]";
    return facets;
}

} // namespace mcpdetail

} // namespace ccgsl
