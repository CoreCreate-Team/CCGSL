/*
 * CCGSL - CoreCreateGameServerLauncher
 * 附加包安装:解析来源 → 下载 → 落盘 → 递归处理依赖。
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
#include "CCGSLServerManager.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLFileUtils.h"
#include "CCGSLBedrock.h"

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

// ccgsl.install_addon 工具实现(从注册 lambda 拆出的独立函数,便于阅读
// 与测试):基岩附加包分流 / Modrinth slug 解析+递归依赖 / CurseForge 回退。
// ---- F-209:installAddonImpl(221 行)按变化轴拆成 4 段 + 一个只装数据的结构体 ----
// 段①校验 / 段②基岩版分流 / 段③来源解析(含 CurseForge 回退)/ 段④递归依赖。
// 这四段原先共享 6 个局部量(url/file/chosenInfo/installed/err/category),段③写、
// 段④读;逐个当参数传会变成 12 个参数的长参数表(本项目 B9 清过的"数据泥团"),
// 所以收成下面这个**只装数据、没有成员函数**的结构体。
namespace {

struct AddonInstall {
    std::string name;       // 服务器名(段①填)
    std::string category;   // mods / plugins(段③填)
    std::string url;        // 解析出的下载直链(段③填)
    std::string file;       // 解析出的文件名(段③填)
    std::string chosenInfo; // 选中版本的可读描述,原样回给调用方(段③填)
    std::string err;        // 解析/依赖阶段的错误出口
    json installed = json::array(); // 依赖自动安装记录(depth>0 或 version_id 项)
};

// 段①:参数与存在性校验。返回 null = 通过;非 null = 该直接回给调用方的响应。
json validateAddonArgs(const json& args, AddonInstall& st)
{
    st.name = jsonString(args, "server_name");
    if (st.name.empty()) {
        return json{{"ok", false}, {"error", "缺少 server_name"}};
    }
    if (!CCGSLServerManager::instance().serverExists(st.name)) {
        return json{{"ok", false}, {"error", "服务器不存在: " + st.name}};
    }

    return json();
}

// 段②:基岩版行为包/资源包分流。返回 true = 已处理完,响应在 out 里。
bool tryInstallBedrockAddon(const json& args, const std::string& name, json& out)
{
    // ---- 基岩版行为包/资源包(.mcpack/.mcaddon):下载后按 manifest 分流安装 ----
    if (toLower(jsonString(args, "category")) != "bedrock_addon") {
        return false;   // 不是基岩版附加包:交给下面 mod/plugin 那条路
    }
    {
        std::string url = jsonString(args, "url");
        std::string fileName = jsonString(args, "file_name");
        if (url.empty() && fileName.empty()) {
            out = json{{"ok", false},
                        {"error", "缺少 url 或 file_name(基岩版附加包直链)"}};
            return true;
        }
        if (fileName.empty()) {
            const size_t slash = url.find_last_of('/');
            fileName = slash == std::string::npos ? "addon.mcpack" : url.substr(slash + 1);
        }
        if (!endsWith(toLower(fileName), ".mcpack")
            && !endsWith(toLower(fileName), ".mcaddon")
            && !endsWith(toLower(fileName), ".zip")) {
            out = json{{"ok", false},
                        {"error", "基岩版附加包仅支持 .mcpack/.mcaddon/.zip"}};
            return true;
        }
        const std::string dest = dataPath("CCGSL/Downloads/" + fileName);
        if (!fileExists(dest) || fileSize(dest) == 0) {
            HttpFileSpec spec;
            spec.url = url;
            spec.target = dest;
            spec.displayName = fileName;
            std::string dlErr;
            if (!httpDownloadFile(spec, &dlErr)) {
                out = json{{"ok", false}, {"error", "附加包下载失败: " + dlErr}};
                return true;
            }
        }
        bool ok = false;
        json res = ccgsl::bedrockInstallPack(name, dest, jsonString(args, "world"), ok);
        // 原文这两条分支返回的是同一个 res(if (!ok) return res; return res;)⇒ 化简成一条。
        out = res;
        return true;
    }
}

// 段④:递归安装一个 slug 及其 required 依赖(原 installOne lambda 本体)。
// 独立成函数是为了让段③只剩"解析";递归/去重/深度上限的策略都收在这里。
// 与原 lambda 的**逐行差异只有**下面的"st. 前缀"与调用点补参数,
// 见 f209_byte_check.py 的改写清单(清单外的任何一行差异都会 FAIL)。
bool installAddonOne(const std::string& slugIn, int depth, AddonInstall& st,
                     const std::string& serverDir, const std::string& mc,
                     const std::string& loader, const std::string& category,
                     std::set<std::string>& visited)
{
    if (depth > kMaxAddonDependencyDepth || visited.count(slugIn)) {
        return true;
    }
    visited.insert(slugIn);
    const ResolveModrinthResult rr =
        resolveModrinthFile(slugIn, mc, loader, category);
    if (!rr.ok) {
        st.err = rr.error;
        return false;
    }
    const std::string& u = rr.url;
    const std::string& f = rr.file;
    const std::string& info = rr.info;
    const json& d = rr.deps;
    if (depth == 0) {
        st.url = u;
        st.file = f;
        st.chosenInfo = info;
    } else {
        const std::string ddest = serverDir + "/" + category + "/" + f;
        if (!(fileExists(ddest) && fileSize(ddest) > 0)) {
            HttpFileSpec s2;
            s2.url = u;
            s2.target = ddest;
            s2.displayName = f;
            if (!httpDownloadFile(s2, &st.err)) {
                st.err = "依赖下载失败(" + f + "): " + st.err;
                return false;
            }
            st.installed.push_back(json{{"slug", slugIn}, {"file", f},
                                        {"version", info}, {"dependency", true}});
        }
    }
    for (const auto& dep : d) {
        if (!dep.is_object()) {
            continue;
        }
        const std::string vid = jsonString(dep, "version_id");
        if (!vid.empty()) {
            std::string du, df;
            if (!resolveModrinthVersionFile(vid, du, df, st.err)) {
                return false;
            }
            const std::string ddep = serverDir + "/" + category + "/" + df;
            if (!(fileExists(ddep) && fileSize(ddep) > 0)) {
                HttpFileSpec s3;
                s3.url = du;
                s3.target = ddep;
                s3.displayName = df;
                if (!httpDownloadFile(s3, &st.err)) {
                    st.err = "依赖下载失败(" + df + "): " + st.err;
                    return false;
                }
                st.installed.push_back(json{{"file", df},
                                            {"version_id", vid}, {"dependency", true}});
            }
            continue;
        }
        const std::string depSlug = projectSlugById(jsonString(dep, "project_id"));
        if (!depSlug.empty()
            && !installAddonOne(depSlug, depth + 1, st, serverDir, mc, loader, category,
                                visited)) {
            return false;
        }
    }
    return true;
}
// 段③:解析下载来源(slug 搜索 / CurseForge 回退),必要时递归装依赖。
// 返回 null = 解析成功(结果在 st 里);非 null = 该直接回给调用方的响应。
json resolveAddonSource(const json& args, AddonInstall& st)
{
    const bool isMod = toLower(jsonString(args, "category")) == "mod";
    st.category = isMod ? "mods" : "plugins";
    st.url = jsonString(args, "url");
    st.file = jsonString(args, "file_name");
    if (st.url.empty() || st.file.empty()) {
        // 目标 MC 版本/加载器:显式参数优先,否则从服务器配置/version.json 推断,
        // 保证装到适配版本(不再回退到不兼容的最新构建)。
        std::string mc = jsonString(args, "mc_version");
        std::string loader = jsonString(args, "loader");
        if (mc.empty() || loader.empty()) {
            const ServerTarget t = inferServerTarget(st.name);
            if (mc.empty()) {
                mc = t.mc;
            }
            if (loader.empty()) {
                loader = t.loader;
            }
        }
        // mod 服:加载器必须是 mod 加载器;hybrid(mohist/arclight/catserver)按 forge 兼容。
        if (isMod && !loader.empty() && loader != "forge" && loader != "neoforge"
            && loader != "fabric" && loader != "quilt") {
            if (loader == "mohist" || loader == "arclight" || loader == "catserver") {
                loader = "forge";
            } else {
                loader.clear();
            }
        }
        // 未直接给下载地址:优先 slug,否则 query 搜索 Modrinth(带版本 facet)解析。
        std::string slug = jsonString(args, "slug");
        const std::string cfSlug = jsonString(args, "cf_slug");
        const std::string cfPid = jsonString(args, "cf_project_id");
        if (slug.empty() && cfSlug.empty() && cfPid.empty()) {
            const std::string query = jsonString(args, "query");
            if (query.empty()) {
                return json{{"ok", false}, {"error", "缺少 url/file_name 或 slug/query/cf_slug/cf_project_id"}};
            }
            std::wstring sUrl = std::wstring(kModrinthApi) + L"/search?query="
                                + utf8ToWide(urlEncode(query)) + L"&limit=5";
            if (!mc.empty() || !loader.empty()) {
                const std::string facets = modrinthFacetsParam(mc, loader);
                sUrl += L"&facets=" + utf8ToWide(urlEncode(facets));
            }
            const json raw = syncGetJson(sUrl);
            if (!raw.is_object() || raw.contains("__error") || !raw.contains("hits")
                || !raw["hits"].is_array()) {
                return json{{"ok", false}, {"error", "搜索失败: " + query}};
            }
            for (const auto& h : raw["hits"]) {
                if (!h.is_object()) {
                    continue;
                }
                const std::string pt = toLower(jsonString(h, "project_type"));
                if ((isMod && pt == "mod") || (!isMod && pt == "plugin")) {
                    slug = jsonString(h, "slug");
                    break;
                }
            }
            if (slug.empty() && !raw["hits"].empty()) {
                slug = jsonString(raw["hits"][0], "slug");
            }
        }
        if (slug.empty() && cfSlug.empty() && cfPid.empty()) {
            return json{{"ok", false}, {"error", "未找到匹配项目(可先用 web_search 查 CurseForge 项目 slug/id,再以 cf_slug/cf_project_id 安装)"}};
        }

        std::set<std::string> visited;
        const std::string serverDir = CCGSLServerManager::instance().serverDir(st.name);
        // 递归解析:主 slug + required 依赖(按上游锁定的 version_id 下载,
        // 如 AE2→guideme;深度 ≤3、去重,避免循环依赖)。
        if (!slug.empty()) {
            if (!installAddonOne(slug, 0, st, serverDir, mc, loader, st.category, visited)) {
                return json{{"ok", false}, {"error", st.err}};
            }
        } else {
            // CurseForge(cfwidget 无 key 代理):按服务器版本/加载器选 release 文件。
            const json lu = curseforgeLookup(cfSlug, cfPid, mc, loader);
            if (!lu.value("ok", false)) {
                return json{{"ok", false}, {"error", jsonString(lu, "error")}};
            }
            const json vers = lu.value("versions", json::array());
            if (!vers.is_array() || vers.empty()) {
                return json{{"ok", false}, {"error", "CurseForge 无可用版本"}};
            }
            const json v = vers[0];
            st.url = jsonString(v, "url");
            st.file = jsonString(v, "name");
            st.chosenInfo = "CF " + jsonString(v, "name") + "(" + jsonString(v, "type")
                         + ",MC " + jsonString(v, "version") + ",file_id "
                         + std::to_string(v.value("file_id", static_cast<int64_t>(0))) + ")";
            if (st.url.empty() || st.file.empty()) {
                return json{{"ok", false}, {"error", "CurseForge 版本缺少下载信息"}};
            }
        }
    }
    return json();
}

} // namespace

json installAddonImpl(const json& args)
{
    AddonInstall st;
    if (const json bad = validateAddonArgs(args, st); !bad.is_null()) {
        return bad;
    }
    if (json bedrock; tryInstallBedrockAddon(args, st.name, bedrock)) {
        return bedrock;
    }
    if (const json bad = resolveAddonSource(args, st); !bad.is_null()) {
        return bad;
    }
    // 收尾:按解析结果把主文件下到服务器目录。
    const std::string dest =
        CCGSLServerManager::instance().serverDir(st.name) + "/" + st.category + "/" + st.file;
    HttpFileSpec spec;
    spec.url = st.url;
    spec.target = dest;
    spec.displayName = st.file;
    std::string err;
    if (!httpDownloadFile(spec, &err)) {
        return json{{"ok", false}, {"error", err}};
    }
    return json{{"ok", true}, {"path", dest}, {"file", st.file}, {"chosen", st.chosenInfo},
                {"installed", st.installed}};
}

} // namespace mcpdetail

} // namespace ccgsl
