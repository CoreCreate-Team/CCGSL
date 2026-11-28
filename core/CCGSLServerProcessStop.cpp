/*
 * CCGSL - CoreCreateGameServerLauncher
 * 停止与命令注入:优雅停止(先发 stop 命令再等)/ 强杀 / 判定停服命令 / 把控制台命令送进进程。
 *
 * F-273:由 core/CCGSLServerProcess.cpp(491 行)按变更轴机械拆分而来 ——
 * 实现逐字节搬移,类声明头 core/CCGSLServerProcess.h 未改动。
 */

#include "pch.h"
#include "CCGSLServerProcess.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLConPty.h"
#include "CCGSLFileUtils.h"
#include "CCGSLForgeInstaller.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLRconClient.h"
#include "CCGSLResourceMonitor.h"
#include "CCGSLServerErrorHandler.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerManagerUtils.h"
#include "CCGSLSteamEgg.h"
#include "CCGSLCryofallLaunchPolicy.h"

#include <ctime>
#include <filesystem>

namespace ccgsl {

#include "CCGSLServerProcessDetail.h"

std::string CCGSLServerProcess::stopServer(const std::string& name)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = m_servers.find(name);
    if (it == m_servers.end()) {
        return std::string();
    }
    RunningServer& rs = it->second;
    rs.expectExit = true; // user-initiated: no crash auto-restart
    const bool sendStop = CCGSLConfigManager::instance().boolValue(
        "Server", "sendStopInsteadOfKill", true);

    if (sendStop) {
        // 「关闭命令」:服务器设置页每服务器可配(存 serverconfig/<name>/,
        // 空 = 未配置)。停服前重新读一次配置,设置改动无需重启服务器即可生效。
        std::string stopCmd = trim(rs.stopCommand);
        try {
            const json cfg = CCGSLServerManager::instance().readServerConfig(name);
            const json extra = jget(cfg, "extra_data", json::object());
            const std::string configured =
                trim(jget(extra, serverManagerDetail::kStopCommandKey, std::string()));
            if (!configured.empty()) {
                stopCmd = configured;
            }
        } catch (...) {
            // 配置读取失败不阻断停服:沿用启动时的快照/默认值。
        }

        // 关闭指令决策集中在 serverManagerDetail::planStopCommand(探针可测):
        // ctrl_c → Ctrl-C;配置了「关闭命令」→ 该命令;egg stop_commands →
        // 逐个发送;Steam → quit/exit;其余 → 默认 stop。
        const serverManagerDetail::StopPlan plan = serverManagerDetail::planStopCommand(
            rs.stopMethod, rs.stopCommands, rs.steam, stopCmd);
        if (plan.ctrlC) {
            if (rs.conpty) {
                rs.conpty->writeInput(std::string(1, '\x03'));
            }
        } else {
            for (const auto& c : plan.commands) {
                sendCommand(name, c);
            }
        }
        // Java/Minecraft world saving can outlast ten seconds even after a
        // successful save-all. Keep the process alive for up to a minute so a
        // normal shutdown can finish; explicit killServer remains immediate.
        // Preserve existing Steam/RCON and generic Ctrl-C deadlines.
        int graceSeconds = !rs.steam && !plan.ctrlC ? 60
            : (rs.steam && !rs.rconConfigFile.empty()) ? 45 : 10;
        if (rs.steam && !plan.ctrlC)
            graceSeconds = cryofallStopGraceSeconds(rs.appid, plan.commands, graceSeconds);
        const auto instanceIdentity = rs.instanceIdentity;
        std::thread([this, name, graceSeconds, instanceIdentity]() {
            try {
                std::this_thread::sleep_for(std::chrono::seconds(graceSeconds));
                std::lock_guard<std::recursive_mutex> lock2(m_mutex);
                const auto it2 = m_servers.find(name);
                if (it2 != m_servers.end()
                    && it2->second.instanceIdentity == instanceIdentity
                    && it2->second.conpty) {
                    it2->second.conpty->terminate();
                    CCGSL_LOG_WARNING("服务器未响应 stop,已强制结束: " + name);
                }
            } catch (...) {
                CCGSL_LOG_ERROR("stop 宽限期线程异常: " + name);
            }
        }).detach();
        return std::string();
    }

    if (rs.conpty) {
        rs.conpty->terminate();
    }
    return std::string();
}

void CCGSLServerProcess::killServer(const std::string& name)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = m_servers.find(name);
    if (it == m_servers.end()) {
        return;
    }
    it->second.expectExit = true; // user-initiated force kill: no crash auto-restart
    if (it->second.conpty) {
        it->second.conpty->terminate();
    }
    CCGSL_LOG_INFO("服务器已被强制结束: " + name);
}

bool CCGSLServerProcess::isStopCommand(const std::string& command) const
{
    const std::string cmd = toLower(trim(command));
    if (cmd.empty()) {
        return false;
    }
    return cmd == "quit" || cmd == "exit" || cmd == "shutdown" || cmd == "stop";
}

void CCGSLServerProcess::sendCommand(const std::string& name, const std::string& command, int mode)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = m_servers.find(name);
    if (it == m_servers.end()) {
        return;
    }
    RunningServer& rs = it->second;

    // 模式:0=自动,1=强制 RCON,2=传统终端。
    const bool wantRcon = mode == 1 || (mode == 0 && rs.steam && !rs.rconConfigFile.empty());
    if (rs.steam && wantRcon && mode != 2) {
        std::string configFile = rs.rconConfigFile;
        if (configFile.empty() && !rs.appid.empty()) {
            // 配置里可能没有 RCON 字段:按 AppID 回填游戏专属 RCON(如帕鲁)。
            const json rcon = CCGSLSteamEgg::rconFallback(rs.appid);
            configFile = jget(rcon, "config_file", std::string());
            if (!configFile.empty()) {
                rs.rconHost = jget(rcon, "host", std::string("127.0.0.1"));
                const int port = jget(rcon, "default_port", 0);
                rs.rconPort = port > 0 ? port : 25575;
                rs.rconConfigFile = configFile;
            }
        }
        if (!configFile.empty()) {
            const std::string cwd = ccgsl::serverRootDir() + "/" + name;
            const auto resolved = CCGSLRconClient::ensurePalworldRcon(
                cwd, configFile, rs.rconHost, rs.rconPort);
            if (resolved) {
                const std::string normalized = CCGSLRconClient::normalizeRconCommand(command);
                // RCON 结果/错误回显到该服务器终端。
                CCGSLRconClient::instance().setResultCallback(
                    [this, name](const std::string& cmd, const std::string& body) {
                        emitRconResult(name, body.empty()
                            ? L"[CCGSL | RCON]: " + utf8ToWide(cmd) + L" 已执行(无输出)\n"
                            : L"[CCGSL | RCON]: " + utf8ToWide(cmd) + L" → " + utf8ToWide(body) + L"\n");
                    });
                CCGSLRconClient::instance().setErrorCallback(
                    [this, name](const std::string& cmd, const std::string& error) {
                        emitRconResult(name, L"[CCGSL | RCON 错误]: " + utf8ToWide(cmd)
                                           + L" — " + utf8ToWide(error) + L"\n");
                    });
                emitOutput(name, L"[CCGSL | 提示]: 正在通过 RCON 发送命令: " + utf8ToWide(normalized) + L"\n");
                CCGSLRconClient::instance().sendCommand(*resolved, normalized);
                return;
            }
            emitOutput(name, L"[CCGSL | 错误]: RCON 配置不可用,请检查服务器的 RCON 设置或改用「传统」模式。\n");
            return;
        }
        if (mode == 1) {
            // 强制 RCON 但服务器没有 RCON 配置。
            emitOutput(name, L"[CCGSL | 错误]: 该服务器未配置 RCON,无法通过 RCON 发送。\n");
            return;
        }
    }
    if (rs.steam && rs.stopMethod == "ctrl_c" && mode != 1) {
        if (isStopCommand(command)) {
            if (rs.conpty) {
                rs.conpty->writeInput(std::string(1, '\x03'));
            }
        } else {
            emitOutput(name, L"[CCGSL | 提示]: 该游戏不支持通过终端输入命令。\n");
        }
        return;
    }

    // SvenDS consumes Win32 console key records; bytes written to the inherited
    // pipe may never reach that console. Preserve every other game's transport.
    if (rs.steam && rs.appid == "276060" && rs.conpty) {
        const auto sent = rs.conpty->writeSvenConsoleLine(command);
        if (sent != CCGSLConPty::ConsoleLineResult::Unavailable) {
            if (sent == CCGSLConPty::ConsoleLineResult::Failed) {
                emitOutput(name, L"[CCGSL | 错误]: 无法向服务器控制台发送命令。\n");
            }
            return;
        }
    }

    // Windows 控制台行输入语义:Enter = CR。ConPTY 模式下裸 LF 不会完成
    // 一行,基岩版 BDS 等 ReadConsoleW 程序收不到命令(say 无响应、
    // stop 超时强杀的根因)。Java 等原始管道读取方由 jline/readLine 兼容
    // CRLF。PlainPipe 原始管道仍用 LF。
    std::string data;
    if (rs.conpty && rs.conpty->mode() == CCGSLConPty::Mode::ConPty) {
        data = command + "\r\n";
    } else {
        data = command + "\n";
    }
    if (rs.conpty) {
        rs.conpty->writeInput(data);
    }
}
}
