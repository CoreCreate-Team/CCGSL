/*
 * CCGSL - CoreCreateGameServerLauncher
 * ServerProcess 的只读查询面:是否在运行 / 运行中的服务器名单 / PID / 日志缓冲 / 在线玩家。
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

#include <ctime>
#include <filesystem>

namespace ccgsl {

#include "CCGSLServerProcessDetail.h"

bool CCGSLServerProcess::isRunning(const std::string& name) const
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    return m_servers.count(name) != 0;
}

std::vector<std::string> CCGSLServerProcess::runningServers() const
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    std::vector<std::string> out;
    for (const auto& [name, rs] : m_servers) {
        out.push_back(name);
    }
    return out;
}

int64_t CCGSLServerProcess::serverPid(const std::string& name) const
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = m_servers.find(name);
    if (it == m_servers.end() || !it->second.conpty) {
        return 0;
    }
    return it->second.conpty->pid();
}

std::wstring CCGSLServerProcess::serverLogBuffer(const std::string& name) const
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = m_servers.find(name);
    return it == m_servers.end() ? std::wstring() : it->second.outputBuffer;
}

std::vector<std::wstring> CCGSLServerProcess::onlinePlayers(const std::string& name) const
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = m_servers.find(name);
    if (it == m_servers.end()) {
        return {};
    }
    return std::vector<std::wstring>(it->second.players.begin(), it->second.players.end());
}
}
