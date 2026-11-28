/*
 * CCGSL - CoreCreateGameServerLauncher
 * MCP 工具域「定时任务/启动器设置/文件/备份」的注册(registerTools 的一条变化轴)。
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
#include "CCGSLScheduler.h"
#include "CCGSLConfigManager.h"
#include "CCGSLZipUtils.h"
#include "CCGSLMcpTools.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLServerErrorHandler.h"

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

void CCGSLMcpServer::registerLauncherTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kListScheduledTasks, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        if (!name.empty()) {
            const auto token = CCGSLServerManager::instance().serverInstanceToken(name);
            auto lease = CCGSLServerManager::instance().acquireServerInstance(name, token);
            if (!lease) return json{{"ok", false}, {"error", "服务器正忙或已失效，未读取任务。"}};
            return json{{"server_name", name},
                        {"tasks", CCGSLScheduler::instance().tasks(name)}};
        }
        json byServer = json::array();
        for (const auto& s : CCGSLServerManager::instance().serverList()) {
            const std::string sn = jsonString(s, "name");
            if (sn.empty()) {
                continue;
            }
            const auto token = CCGSLServerManager::instance().serverInstanceToken(sn);
            auto lease = CCGSLServerManager::instance().acquireServerInstance(sn, token);
            if (!lease) return json{{"ok", false}, {"error", "服务器正忙或已失效，未读取任务。"}};
            const json tasks = CCGSLScheduler::instance().tasks(sn);
            if (tasks.is_array() && !tasks.empty()) {
                byServer.push_back(json{{"server_name", sn}, {"tasks", tasks}});
            }
        }
        return json{{"tasks_by_server", byServer}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kGetLauncherSettings, [](const json&) -> json {
        json cfg = json::object();
        try {
            cfg = json::parse(readFile(dataPath("CCGSL/CCGSL_Config.json")));
        } catch (...) {
            cfg = json::object();
        }
        return cfg;
    });

    m_tools.emplace_back(ccgsl::mcptools::kUpdateLauncherSettings, [](const json& args) -> json {
        const json settings = args.value("settings", json::object());
        if (!settings.is_object() || settings.empty()) {
            return json{{"ok", false}, {"error", "settings 必须是非空对象 {配置组: {键: 值}}"}};
        }
        auto& cfg = CCGSLConfigManager::instance();
        json applied = json::array();
        for (auto it = settings.begin(); it != settings.end(); ++it) {
            const std::string group = it.key();
            if (group.empty() || !it.value().is_object()) {
                continue;
            }
            for (auto kv = it.value().begin(); kv != it.value().end(); ++kv) {
                const std::string key = kv.key();
                if (key.empty()) {
                    continue;
                }
                cfg.setValue(group, key, kv.value());
                applied.push_back(group + "." + key);
            }
        }
        if (applied.empty()) {
            return json{{"ok", false}, {"error", "没有可应用的设置项"}};
        }
        return json{{"ok", true}, {"applied", applied}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kListServerFiles, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        const std::string rel = jsonString(args, "path");
        if (!rel.empty() && !isSafeServerRelPath(rel)) {
            return json{{"error", "path 不允许(无 .. 穿越/绝对路径)"}};
        }
        std::error_code ec;
        if (!rel.empty() && !std::filesystem::is_directory(
                                std::filesystem::path(utf8ToWide(dir + "/" + rel)), ec)) {
            return json{{"error", "目录不存在: " + rel}};
        }
        int count = 0;
        return json{{"server_name", name},
                    {"path", rel},
                    {"entries", listServerFilesImpl(dir, rel, 0, count)},
                    {"truncated", count >= 1000}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kDeleteServerFile, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string rel = jsonString(args, "path");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        if (!isSafeServerRelPath(rel)) {
            return json{{"ok", false}, {"error", "path 不允许(无 .. 穿越/绝对路径)"}};
        }
        const std::string full = dir + "/" + rel;
        std::error_code ec;
        if (!std::filesystem::exists(std::filesystem::path(utf8ToWide(full)), ec)) {
            return json{{"ok", false}, {"error", "路径不存在: " + rel}};
        }
        if (std::filesystem::is_directory(std::filesystem::path(utf8ToWide(full)), ec)) {
            // 只允许删除空文件夹,防止误删整个目录树。
            if (!std::filesystem::is_empty(std::filesystem::path(utf8ToWide(full)), ec)) {
                return json{{"ok", false}, {"error", "文件夹非空,拒绝递归删除: " + rel}};
            }
            std::filesystem::remove(std::filesystem::path(utf8ToWide(full)), ec);
        } else {
            std::filesystem::remove(std::filesystem::path(utf8ToWide(full)), ec);
        }
        if (ec) {
            return json{{"ok", false}, {"error", "删除失败: " + ec.message()}};
        }
        return json{{"ok", true}, {"path", rel}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kMoveServerFile, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string from = jsonString(args, "from");
        const std::string to = jsonString(args, "to");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        if (!isSafeServerRelPath(from) || !isSafeServerRelPath(to)) {
            return json{{"ok", false}, {"error", "路径不允许(无 .. 穿越/绝对路径)"}};
        }
        std::error_code ec;
        const std::filesystem::path fromW(utf8ToWide(dir + "/" + from));
        const std::filesystem::path toW(utf8ToWide(dir + "/" + to));
        if (!std::filesystem::exists(fromW, ec)) {
            return json{{"ok", false}, {"error", "源路径不存在: " + from}};
        }
        if (std::filesystem::exists(toW, ec)) {
            return json{{"ok", false}, {"error", "目标路径已存在: " + to}};
        }
        std::filesystem::create_directories(toW.parent_path(), ec);
        std::filesystem::rename(fromW, toW, ec);
        if (ec) {
            return json{{"ok", false}, {"error", "移动失败: " + ec.message()}};
        }
        return json{{"ok", true}, {"from", from}, {"to", to}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kBackupServer, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string dest = jsonString(args, "dest");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        if (dest.empty()) {
            return json{{"ok", false}, {"error", "缺少 dest 目标路径"}};
        }
        {
            std::error_code ec;
            std::filesystem::create_directories(
                std::filesystem::path(utf8ToWide(dest)).parent_path(), ec);
        }
        const bool ok = zipDirectory(dir, dest);
        return ok ? json{{"ok", true}, {"dest", dest}}
                  : json{{"ok", false}, {"error", "打包失败(检查目标目录可写)"}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kBackupServerSaves, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string dest = jsonString(args, "dest");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        if (dest.empty()) {
            return json{{"ok", false}, {"error", "缺少 dest 目标路径"}};
        }
        // 单一实现:ccgsl::backupWorldSaves(与概览页共用)。
        const ccgsl::WorldBackupResult r = ccgsl::backupWorldSaves(dir, name, dest);
        return r.ok ? json{{"ok", true}, {"dest", dest}, {"worlds", json::array({r.level})}}
                    : json{{"ok", false}, {"error", r.error}};
    });

}

} // namespace ccgsl
