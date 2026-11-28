/*
 * CCGSL - CoreCreateGameServerLauncher
 * MCP 工具域「推荐/搜索/技能(只读)」的注册(registerTools 的一条变化轴)。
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
#include "CCGSLJavaDetector.h"
#include "CCGSLMcSearch.h"
#include "CCGSLSkills.h"
#include "CCGSLMcpTools.h"
#include "CCGSLHttpDownload.h"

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

void CCGSLMcpServer::registerAiHelperTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kRecommendCore, [](const json& args) -> json {
        const std::string requirements = jsonString(args, "requirements");
        const std::string loader = inferLoader(requirements, jsonString(args, "mod_loader"));
        const std::string mc = jsonString(args, "mc_version").empty()
            ? firstVersionIn(requirements) : jsonString(args, "mc_version");
        const int playerCount = args.value("player_count", 0);
        const std::string typeKey = coreyunTypeKey(loader);
        if (typeKey.empty()) {
            return json{{"error", "无法识别的加载器: " + loader}};
        }
        json result{
            {"loader", loader},
            {"type_key", typeKey},
            {"player_count", playerCount},
            {"reasons", recommendReasons(loader, playerCount)},
            {"recommended_addons", recommendAddons(loader)},
        };
        // 版本选择:有明确 mc 版本时取匹配(否则最新)。
        json versions = coreyunVersions(typeKey);
        std::string chosenMc = mc;
        if (versions.is_object() && versions.contains("game_versions")
            && versions["game_versions"].is_array()) {
            json list = versions["game_versions"];
            if (chosenMc.empty() && !list.empty()) {
                chosenMc = jsonValueToString(list[0]);
            } else {
                bool found = false;
                for (const auto& v : list) {
                    if (jsonValueToString(v) == chosenMc) {
                        found = true;
                        break;
                    }
                }
                if (!found && !list.empty()) {
                    chosenMc = jsonValueToString(list[0]);
                }
            }
        }
        result["mc_version"] = chosenMc;
        if (!chosenMc.empty()) {
            const json builds = normalizeBuilds(coreyunBuilds(typeKey, chosenMc));
            if (!builds.empty()) {
                result["build"] = jsonString(builds[0], "build");
                result["file"] = jsonString(builds[0], "file");
                result["url"] = jsonString(builds[0], "url");
                result["size"] = jget(builds[0], "size", static_cast<long long>(0));
                result["build_count"] = builds.size();
            }
        }
        result["java_required_major"] =
            CCGSLJavaDetector::minJavaMajorForMcVersion(chosenMc);
        return result;
    });

    m_tools.emplace_back(ccgsl::mcptools::kRecommendAddons, [](const json& args) -> json {
        const std::string coreType = jsonString(args, "core_type");
        if (coreType.empty()) {
            return json{{"error", "缺少 core_type"}};
        }
        return json{{"core_type", coreType}, {"addons", recommendAddons(coreType)}};
    });

    // ---- 内置技能(mc-search 聚合搜索 + minecraft-agent-skills 知识库)----
    // 均为只读工具,无需用户同意;写操作仍走操作卡门禁。

    m_tools.emplace_back(ccgsl::mcptools::kMcSearch, [](const json& args) -> json {
        return ccgsl::mcSearch(args);
    });

    m_tools.emplace_back(ccgsl::mcptools::kListSkills, [](const json&) -> json {
        return json{{"skills", ccgsl::skillIndex()}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kReadSkill, [](const json& args) -> json {
        const std::string name = jsonString(args, "name");
        const std::string file = jsonString(args, "file");
        std::string err;
        const std::string content = ccgsl::skillRead(name, file, &err);
        if (!err.empty()) {
            return json{{"error", err}};
        }
        return json{{"name", name}, {"file", file.empty() ? "SKILL.md" : file},
                    {"content", content}};
    });

}

} // namespace ccgsl
