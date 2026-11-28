/*
 * CCGSL - CoreCreateGameServerLauncher
 * MCP 工具域「Steam 游戏部署」的注册(registerTools 的一条变化轴)。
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
#include "CCGSLServerProcess.h"
#include "CCGSLSteamService.h"
#include "CCGSLScheduler.h"
#include "CCGSLMcpTools.h"
#include "CCGSLForgeInstaller.h"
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

void CCGSLMcpServer::registerSteamTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kUpdateServer, [](const json& args) -> json {
        const std::string name = jsonString(args, "name");
        if (name.empty()) {
            return json{{"ok", false}, {"error", "缺少 name"}};
        }
        if (!CCGSLServerManager::instance().serverExists(name)) {
            return json{{"ok", false}, {"error", "服务器不存在: " + name}};
        }
        json cfg = CCGSLServerManager::instance().readServerConfig(name);
        if (!cfg.is_object() || cfg.empty()) {
            return json{{"ok", false}, {"error", "读取服务器配置失败"}};
        }
        bool changed = false;
        if (args.contains("new_name") && !jsonString(args, "new_name").empty()) {
            cfg["name"] = jsonString(args, "new_name");
            changed = true;
        }
        if (args.contains("min_memory_mb")) {
            cfg["min_memory"] = args.value("min_memory_mb", 0);
            changed = true;
        }
        if (args.contains("max_memory_mb")) {
            cfg["max_memory"] = args.value("max_memory_mb", 0);
            changed = true;
        }
        if (args.contains("java_path") && !jsonString(args, "java_path").empty()) {
            cfg["java_path"] = jsonString(args, "java_path");
            changed = true;
        }
        if (!changed) {
            return json{{"ok", false}, {"error", "没有需要修改的字段"}};
        }
        if (CCGSLServerProcess::instance().isRunning(name)) {
            return json{{"ok", false}, {"error", "服务器正在运行,请先停止再修改"}};
        }
        const std::string err = CCGSLServerManager::instance().updateServer(
            name, cfg, "", false);
        if (!err.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        return json{{"ok", true}, {"name", cfg.value("name", name)}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kUpdateScheduledTasks, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const json tasks = args.value("tasks", json::array());
        if (name.empty()) {
            return json{{"ok", false}, {"error", "缺少 server_name"}};
        }
        if (!tasks.is_array()) {
            return json{{"ok", false}, {"error", "tasks 必须是数组"}};
        }
        const auto token = CCGSLServerManager::instance().serverInstanceToken(name);
        auto lease = CCGSLServerManager::instance().acquireServerInstance(name, token);
        if (!lease) return json{{"ok", false}, {"error", "服务器正忙或已失效，未保存任务。"}};
        if (!CCGSLServerManager::instance().serverExists(name)) {
            return json{{"ok", false}, {"error", "服务器不存在: " + name}};
        }
        const std::string err = CCGSLScheduler::instance().saveTasks(name, tasks);
        if (!err.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        return json{{"ok", true}, {"server_name", name}, {"count", tasks.size()}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kListSteamGames, [](const json&) -> json {
        return CCGSLSteamService::instance().games();
    });

    m_tools.emplace_back(ccgsl::mcptools::kCreateSteamServer, [](const json& args) -> json {
        const std::string appid = jsonString(args, "appid");
        const std::string name = jsonString(args, "name");
        if (appid.empty() || name.empty()) {
            return json{{"ok", false}, {"error", "缺少 appid/name"}};
        }
        const std::string gameKey = jsonString(args, "game_key");
        if (args.contains("game_key") && gameKey.empty()) {
            return json{{"ok", false}, {"error", "game_key 必须是目录中的非空游戏键。"}};
        }
        auto& svc = CCGSLSteamService::instance();
        json choices;
        const json cfg = svc.buildSteamServerFromAppid(appid, name, choices, gameKey);
        if (!choices.empty()) {
            const std::string error = gameKey.empty()
                ? "此 AppID 对应多个游戏。请从 choices 中选择 game_key 后重试。"
                : "目录中的 AppID 和 game_key 对应多个条目，请从游戏卡片部署。";
            return json{{"ok", false}, {"error", error}, {"choices", choices}};
        }
        if (!cfg.is_object() || cfg.empty()) {
            const std::string error = gameKey.empty() ? "无法解析 AppID " + appid
                : "无法为此 AppID 使用指定的 game_key，请重新查询游戏目录。";
            return json{{"ok", false}, {"error", error}};
        }
        const json extra = cfg.value("extra_data", json::object());
        const bool direct = extra.value("direct_download", json::object())
                                .value("url", std::string()) != "";
        if (!svc.isInstalled() && !direct) {
            return json{{"ok", false},
                        {"error", "尚未安装 SteamCMD:请在软件「Steam」页先安装"}};
        }
        if (svc.deploying()) {
            return json{{"ok", false}, {"error", "已有部署任务进行中,请稍后再试"}};
        }
        const bool anonymous = extra.value("anonymous", true);
        const std::string branch = extra.value("branch", "");
        const bool windowsInstall = extra.value("windows_install", false);
        const json directDownload = extra.value("direct_download", json::object());
        ServerInstanceToken registeredInstance;
        const auto registrationError = svc.registerSteamServer(cfg, {}, &registeredInstance);
        if (!registrationError.empty()) return json{{"ok", false}, {"error", registrationError}};
        if (!registeredInstance) return json{{"ok", false}, {"error", "登记身份未能确认，未开始部署。"}};
        const auto registeredName = jsonString(cfg, "name");
        const auto startError = svc.deploy(appid, serverRootDir() + "/" + registeredName, anonymous, branch,
                   windowsInstall, directDownload, registeredInstance);
        if (!startError.empty()) return json{{"ok", false}, {"error", startError}};
        return json{{"ok", true}, {"name", registeredName}, {"appid", appid},
                    {"game_key", jsonString(extra, "game_key")}, {"status", "deploying"}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kGetSteamDeployStatus, [](const json&) -> json {
        auto& svc = CCGSLSteamService::instance();
        std::string logTail = svc.deployLogBuffer();
        if (logTail.size() > kCrashLogTailChars) {
            logTail = "(日志过长,仅显示尾部)\n" + logTail.substr(logTail.size() - kCrashLogTailChars);
        }
        return json{{"steamcmd_installed", svc.isInstalled()},
                    {"deploying", svc.deploying()},
                    {"percent", svc.deployPercent()},
                    {"status", svc.deployStatusText()},
                    {"log_tail", logTail}};
    });
}

} // namespace ccgsl
