/*
 * CCGSL - CoreCreateGameServerLauncher
 * MCP 工具域「状态/日志/配置/命令/删除」的注册(registerTools 的一条变化轴)。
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
#include "CCGSLServerErrorHandler.h"
#include "CCGSLMcpTools.h"
#include "CCGSLFileUtils.h"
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

void CCGSLMcpServer::registerServerInfoTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kGetServerStatus, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        const bool running = CCGSLServerProcess::instance().isRunning(name);
        json out{{"server_name", name}, {"running", running}};
        if (running) {
            out["pid"] = CCGSLServerProcess::instance().serverPid(name);
            json players = json::array();
            for (const auto& p : CCGSLServerProcess::instance().onlinePlayers(name)) {
                players.push_back(wideToUtf8(p));
            }
            out["online_players"] = players;
            std::string tail = wideToUtf8(CCGSLServerProcess::instance().serverLogBuffer(name));
            if (tail.size() > kMcLogTailChars) {
                tail = tail.substr(tail.size() - kMcLogTailChars);
            }
            out["console_tail"] = tail;
        }
        return out;
    });

    m_tools.emplace_back(ccgsl::mcptools::kReadServerLog, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        int lines = args.value("lines", 100);
        lines = std::clamp(lines, 1, 500);
        const std::string path = findServerLog(dir);
        std::string text;
        if (!path.empty()) {
            text = readFileTail(path, lines, kReadServerLogBytes);
        }
        if (text.empty() && CCGSLServerProcess::instance().isRunning(name)) {
            text = wideToUtf8(CCGSLServerProcess::instance().serverLogBuffer(name));
        }
        if (text.empty()) {
            return json{{"error", "未找到服务器日志文件"}};
        }
        return json{{"server_name", name}, {"log_file", path}, {"lines", text}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kAnalyzeServerLog, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        std::string text;
        const std::string path = findServerLog(dir);
        if (!path.empty()) {
            text = readFileTail(path, 400, kLogReadBytes);
        }
        if (text.empty() && CCGSLServerProcess::instance().isRunning(name)) {
            text = wideToUtf8(CCGSLServerProcess::instance().serverLogBuffer(name));
        }
        if (text.empty()) {
            return json{{"error", "未找到服务器日志"}};
        }
        // 本地错误规则逐行分析。
        CCGSLServerErrorHandler handler;
        json findings = json::array();
        std::istringstream ss(text);
        std::string line;
        while (std::getline(ss, line)) {
            const std::string hit = handler.detect(line);
            if (!hit.empty()) {
                findings.push_back(hit);
                if (findings.size() >= 20) {
                    break;
                }
            }
        }
        std::string tail = text;
        if (tail.size() > kLogTailCharsLong) {
            tail = "(日志过长,仅显示尾部)\n" + tail.substr(tail.size() - kLogTailCharsLong);
        }
        return json{{"server_name", name},
                    {"log_file", path},
                    {"findings", findings},
                    {"log_tail", tail}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kReadServerProperties, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        const std::string path = dir + "/server.properties";
        if (!fileExists(path)) {
            return json{{"error", "server.properties 不存在"}};
        }
        return parseProperties(readFile(path));
    });

    m_tools.emplace_back(ccgsl::mcptools::kGetServerPort, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        json out = detectServerPort(dir, name);
        // 基岩版端口是 UDP(BDS 默认 19132),与 Java 的 TCP 不同。
        const json cfg = CCGSLServerManager::instance().readServerConfig(name);
        if (jsonString(cfg, "server_type") == "bedrock") {
            out["protocol"] = "udp";
        }
        out["server_name"] = name;
        return out;
    });

    m_tools.emplace_back(ccgsl::mcptools::kReadServerFile, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string rel = jsonString(args, "path");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        if (!isSafeServerRelPath(rel)) {
            return json{{"error", "路径不允许(仅限文本配置文件,无 .. 穿越)"}};
        }
        const std::string full = dir + "/" + rel;
        if (!fileExists(full)) {
            return json{{"error", "文件不存在: " + rel}};
        }
        const int lines = std::clamp(args.value("lines", 0), 0, 2000);
        const std::string content = lines > 0 ? readFileTail(full, lines, kLogReadBytes)
                                              : readBytesFile(full);
        if (content.size() > kLogReadBytes) {
            return json{{"error", "文件过大"}};
        }
        return json{{"server_name", name}, {"path", rel}, {"content", content}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kWriteServerFile, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string rel = jsonString(args, "path");
        const std::string content = jsonString(args, "content");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        if (!isSafeServerRelPath(rel)) {
            return json{{"ok", false}, {"error", "路径不允许(仅限文本配置文件,无 .. 穿越)"}};
        }
        if (content.empty() || content.size() > kLogReadBytes) {
            return json{{"ok", false}, {"error", "内容为空或超过 256KB"}};
        }
        const std::string full = dir + "/" + rel;
        if (!writeFile(full, content)) {
            return json{{"ok", false}, {"error", "写入失败: " + rel}};
        }
        return json{{"ok", true}, {"path", rel}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kSendServerCommand, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string command = jsonString(args, "command");
        if (name.empty() || command.empty()) {
            return json{{"ok", false}, {"error", "缺少 server_name/command"}};
        }
        if (!CCGSLServerManager::instance().serverExists(name)) {
            return json{{"ok", false}, {"error", "服务器不存在: " + name}};
        }
        if (!CCGSLServerProcess::instance().isRunning(name)) {
            return json{{"ok", false}, {"error", "服务器未运行"}};
        }
        CCGSLServerProcess::instance().sendCommand(name, command);
        return json{{"ok", true}, {"server_name", name}, {"command", command}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kDeleteServer, [](const json& args) -> json {
        const std::string name = jsonString(args, "name");
        if (name.empty()) {
            return json{{"ok", false}, {"error", "缺少 name"}};
        }
        if (!CCGSLServerManager::instance().serverExists(name)) {
            return json{{"ok", false}, {"error", "服务器不存在: " + name}};
        }
        if (CCGSLServerProcess::instance().isRunning(name)) {
            return json{{"ok", false},
                        {"error", "服务器正在运行或关闭中,请先通过 ccgsl.stop_server "
                                  "停止并稍候几秒再删除"}};
        }
        const std::string err = CCGSLServerManager::instance().deleteServer(name);
        if (!err.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        return json{{"ok", true}, {"name", name}, {"files_removed", true}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kListInstalledAddons, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        json out{{"server_name", name}};
        const std::pair<const char*, const char*> dirs[] = {
            {"plugins", "plugins"}, {"mods", "mods"}, {"datapacks", "world/datapacks"}};
        for (const auto& [label, sub] : dirs) {
            json items = json::array();
            std::error_code ec;
            const std::string p = dir + "/" + sub;
            // p 是 UTF-8:必须转宽 path(传 std::string 会按 CP_ACP 解释,
            // 中文服务器目录下列不出插件/模组);文件名回填同理必须 UTF-8。
            if (std::filesystem::is_directory(fsPath(p), ec)) {
                for (const auto& e : std::filesystem::directory_iterator(fsPath(p), ec)) {
                    if (ec) {
                        break;
                    }
                    if (!e.is_regular_file(ec)) {
                        continue;
                    }
                    const std::string fn = fsFileNameUtf8(e.path());
                    if (endsWith(toLower(fn), ".jar") || endsWith(toLower(fn), ".zip")) {
                        items.push_back(json{{"file", fn},
                                              {"size", static_cast<int64_t>(e.file_size(ec))}});
                    }
                }
            }
            out[label] = items;
        }
        return out;
    });

    m_tools.emplace_back(ccgsl::mcptools::kUpdateServerSettings, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        const json settings = args.value("settings", json::object());
        if (!settings.is_object() || settings.empty()) {
            return json{{"ok", false}, {"error", "settings 必须是非空对象"}};
        }
        const std::string propsPath = dir + "/server.properties";
        if (!fileExists(propsPath)) {
            return json{{"ok", false}, {"error", "server.properties 不存在"}};
        }
        json props = parseProperties(readFile(propsPath));
        json applied = json::array();
        for (auto it = settings.begin(); it != settings.end(); ++it) {
            const std::string key = it.key();
            if (key.empty() || key.find_first_of("=\r\n") != std::string::npos) {
                continue;
            }
            std::string val;
            if (it.value().is_string()) {
                val = it.value().get<std::string>();
            } else if (it.value().is_boolean()) {
                val = it.value().get<bool>() ? "true" : "false";
            } else if (it.value().is_number()) {
                val = it.value().dump();
            } else {
                continue;
            }
            if (val.find_first_of("\r\n") != std::string::npos) {
                continue;
            }
            props[key] = val;
            applied.push_back(key);
        }
        if (applied.empty()) {
            return json{{"ok", false}, {"error", "没有可应用的设置项"}};
        }
        // 写回:保留原有行与注释,已存在键原位替换,新键追加到末尾。
        json written = json::object();
        std::string out;
        {
            const std::string original = readFile(propsPath);
            std::istringstream ss(original);
            std::string line;
            while (std::getline(ss, line)) {
                const std::string t = trim(line);
                if (!t.empty() && t[0] != '#') {
                    const size_t eq = t.find('=');
                    if (eq != std::string::npos) {
                        const std::string key = trim(t.substr(0, eq));
                        if (props.contains(key) && props[key].is_string()) {
                            out += key + "=" + jsonString(props, key) + "\r\n";
                            written[key] = true;
                            continue;
                        }
                    }
                }
                out += line + "\r\n";
            }
        }
        for (auto it = props.begin(); it != props.end(); ++it) {
            if (!written.contains(it.key())) {
                out += it.key() + "=" + jsonString(props, it.key()) + "\r\n";
            }
        }
        if (!writeFile(propsPath, out)) {
            return json{{"ok", false}, {"error", "写入 server.properties 失败"}};
        }
        const bool restart = args.value("restart", false);
        json res{{"ok", true}, {"path", "server.properties"}, {"applied", applied}};
        if (restart && CCGSLServerProcess::instance().isRunning(name)) {
            CCGSLServerProcess::instance().stopServer(name);
            std::this_thread::sleep_for(std::chrono::seconds(3));
            const std::string serr = CCGSLServerProcess::instance().startServer(name);
            res["restarted"] = serr.empty();
            if (!serr.empty()) {
                res["restart_error"] = serr;
            }
        }
        return res;
    });

}

} // namespace ccgsl
