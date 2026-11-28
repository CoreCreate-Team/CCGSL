/*
 * CCGSL - CoreCreateGameServerLauncher
 * MCP 工具域「插件模组搜索/安装」的注册(registerTools 的一条变化轴)。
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
#include "CCGSLMcpTools.h"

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

using namespace ccgsl::mcpdetail;   // helper 住在内部命名空间(见 Detail.h)

void CCGSLMcpServer::registerAddonTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kSearchAddons, [](const json& args) -> json {
        const std::string query = jsonString(args, "query");
        if (query.empty()) {
            return json{{"error", "缺少 query"}};
        }
        const std::string gv = jsonString(args, "game_version");
        const std::string loader = jsonString(args, "loader");
        std::wstring url = std::wstring(kModrinthApi) + L"/search?query="
                           + utf8ToWide(urlEncode(query)) + L"&limit=8";
        // facets 过滤:只返回支持目标 MC 版本/加载器的项目(搜到即适配,避免装错)。
        if (!gv.empty() || !loader.empty()) {
            const std::string facets = modrinthFacetsParam(gv, loader);
            url += L"&facets=" + utf8ToWide(urlEncode(facets));
        }
        const json raw = syncGetJson(url);
        if (raw.is_object() && raw.contains("__error")) {
            return raw;
        }
        json hits = json::array();
        if (raw.is_object() && raw.contains("hits") && raw["hits"].is_array()) {
            for (const auto& h : raw["hits"]) {
                if (!h.is_object()) {
                    continue;
                }
                hits.push_back(json{
                    {"slug", jsonString(h, "slug")},
                    {"title", jsonString(h, "title")},
                    {"project_type", jsonString(h, "project_type")},
                    {"description", jsonString(h, "description")},
                    {"downloads", h.value("downloads", 0)},
                });
            }
        }
        return json{{"query", query}, {"game_version", gv}, {"loader", loader},
                    {"hits", hits}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kCurseforgeLookup, [](const json& args) -> json {
        const std::string slug = jsonString(args, "slug");
        const std::string pid = jsonString(args, "cf_project_id");
        if (slug.empty() && pid.empty()) {
            return json{{"error", "缺少 slug 或 cf_project_id(CurseForge 项目标识,如 slug=ftb-chunks 或 cf_project_id=419699)"}};
        }
        return curseforgeLookup(slug, pid, jsonString(args, "mc_version"),
                                jsonString(args, "loader"));
    });

    m_tools.emplace_back(ccgsl::mcptools::kInstallAddon, [](const json& args) -> json {
        return installAddonImpl(args);
    });

}

} // namespace ccgsl
