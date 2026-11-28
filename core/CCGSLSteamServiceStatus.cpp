/*
 * CCGSL - CoreCreateGameServerLauncher
 * 部署状态与进度回传:部署结果的"成没成"判据 / 进度行解析 / 日志缓冲 / 状态文案 / 目录体积。
 * 消费方:SteamPage、StatusDialogs、MCP get_steam_status。
 *
 * F-298/F-316:由 core/CCGSLSteamService.cpp(251 行)按变更轴机械拆分而来 ——
 * 实现逐字节搬移,类声明头 core/CCGSLSteamService.h 未改动。
 */

#include "pch.h"
#include "CCGSLSteamService.h"

#include "CCGSLAssetRepo.h"
#include "CCGSLCommon.h"
#include "CCGSLChildProcess.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManager.h"
#include "CCGSLSteamEgg.h"
#include "CCGSLSteamServerRegistry.h"
#include "CCGSLThreading.h"
#include "CCGSLZipUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
#include <thread>
#include <tlhelp32.h>

namespace ccgsl {

#include "CCGSLSteamServiceDetail.h"

bool CCGSLSteamService::installHasGameFiles(const std::string &dir) const
{
    std::error_code ec;
    std::filesystem::directory_iterator it(std::filesystem::path(utf8ToWide(dir)), ec);
    if (ec) {
        return false;
    }
    for (const auto &e : it) {
        const std::string name = fsFileNameUtf8(e.path());
        // steamcmd 自产文件不算游戏产物。
        if (name == "steamapps" || name == "installscript.vdf") {
            continue;
        }
        return true; // 任何其他文件/目录都算真实下载内容
    }
    return false;
}

void CCGSLSteamService::parseProgressLine(const std::string &line)
{
    std::smatch m;
    // [ 45%] 正在检查可用更新… (steamcmd 自更新检查的百分比格式)
    static const std::regex reBracket(R"(\[\s*(\d+)\s*%\]\s*(.*))");
    if (std::regex_search(line, m, reBracket)) {
        emitDeployProgress(std::stod(m[1].str()), m[2].str());
        return;
    }
    // Update state (0x61) downloading, progress: 26.33 (4084232384 / 15513364630)
    static const std::regex re("progress:\\s*([\\d.]+)\\s*\\(\\s*(\\d+)\\s*/\\s*(\\d+)\\s*\\)");
    if (!std::regex_search(line, m, re)) {
        return;
    }
    // 进度条 0-100 映射:超出范围的值夹取(steamcmd 偶发 >100 的尖峰,
    // 直接设 Value 会抛「值不得大于最大值」异常)。
    const double percent = std::clamp(std::stod(m[1].str()), 0.0, 100.0);
    const int64_t received = std::stoll(m[2].str());
    const int64_t total = std::stoll(m[3].str());
    emitDeployProgress(percent, formatDecimal(percent) + "%  (" + ccgsl::humanBytes(received) + " / "
                                  + ccgsl::humanBytes(total) + ")");
}

std::string CCGSLSteamService::deployLogBuffer()
{
    std::lock_guard<std::mutex> lock(m_deployLogMutex);
    return m_deployLogBuf;
}

std::string CCGSLSteamService::deployStatusText()
{
    std::lock_guard<std::mutex> lock(m_deployStatusMutex);
    return m_deployLastStatus;
}

void CCGSLSteamService::emitDeployFinished(const std::string &appid, bool ok,
                                            std::string message) noexcept
{
    try {
        {
            std::lock_guard<std::mutex> lock(m_deployMutex);
            if (!m_deployActive || m_deployFinishing) return;
            if (m_deployCancelled) {
                ok = false;
                message = "已取消，已下载文件已保留。";
            }
            std::lock_guard<std::mutex> statusLock(m_deployStatusMutex);
            if (ok) {
                m_deployLastStatus = "部署完成";
            } else if (m_deployCancelled) {
                m_deployLastStatus = "已取消部署";
            } else if (message.empty()) {
                m_deployLastStatus = "部署失败";
            } else {
                m_deployLastStatus = message.starts_with("部署失败") ? message : "部署失败: " + message;
            }
            m_deployLastPercent = ok ? 100.0 : 0.0;
            m_deployFinishing = true;
        }
    } catch (...) {
        CCGSL_LOG_ERROR("无法保存部署最终状态。");
        m_deployActive = false;
        return;
    }
    try {
        if (!m_deployTaskId.empty()) {
            AppBus::instance().endTask(m_deployTaskId);
            m_deployTaskId.clear();
        }
        if (m_deployFinishedCb) m_deployFinishedCb(appid, ok, message);
    } catch (...) {
        CCGSL_LOG_ERROR("部署结果回调失败；写入者已退出且目录占用已释放。");
    }
    m_deployActive = false;
}

int64_t CCGSLSteamService::dirSize(const std::string &path) const
{
    int64_t total = 0;
    std::error_code ec;
    // path 是 UTF-8:必须转宽 path(直接传 std::string 会按 CP_ACP 解释,
    // 中文/emoji 安装目录下体积恒为 0)。
    const std::filesystem::path dirW = fsPath(path);
    if (!std::filesystem::is_directory(dirW, ec)) {
        return total;
    }
    for (const auto &entry : std::filesystem::recursive_directory_iterator(dirW, ec)) {
        if (ec) {
            break;
        }
        if (entry.is_regular_file()) {
            total += static_cast<int64_t>(entry.file_size(ec));
            if (ec) {
                ec.clear();
            }
        }
    }
    return total;
}
}
