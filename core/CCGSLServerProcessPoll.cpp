/*
 * CCGSL - CoreCreateGameServerLauncher
 * 输出解析与轮询循环:逐行喂错误处理器 / 玩家进出解析 / 每轮 poll 的状态推进 / 进程收尾清理。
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
#include "CCGSLI18n.h"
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

void CCGSLServerProcess::processServerOutput(RunningServer& rs, const std::wstring& text)
{
    // Coalesced UI emission: never flood the UI thread with
    // more than ~7 batches per second per server (the console
    // page backfills from outputBuffer on open).
    rs.pendingEmit += text;
    const auto now = std::chrono::steady_clock::now();
    if (now - rs.lastEmit > std::chrono::milliseconds(150)
        || rs.pendingEmit.size() > 8192) {
        emitQualifiedOutput(rs.name, rs.pendingEmit, rs.entityToken);
        rs.pendingEmit.clear();
        rs.lastEmit = now;
    }
    // Steam startup_done detection
    if (rs.steam && !rs.steamReadyLogged && !rs.startupDone.is_null()) {
        bool hit = false;
        if (rs.startupDone.is_string() && !rs.startupDone.get<std::string>().empty()) {
            hit = text.find(utf8ToWide(rs.startupDone.get<std::string>())) != std::wstring::npos;
        } else if (rs.startupDone.is_array()) {
            for (const auto& marker : rs.startupDone) {
                if (marker.is_string() && !marker.get<std::string>().empty()
                    && text.find(utf8ToWide(marker.get<std::string>())) != std::wstring::npos) {
                    hit = true;
                    break;
                }
            }
        }
        if (hit) {
            rs.steamReadyLogged = true;
            emitQualifiedOutput(rs.name, L"[CCGSL | 提示]: 服务器启动完成。\n", rs.entityToken);
        }
    }
    // 启动完成判定:
    //   Java 系(含 Nukkit/PocketMine,它们沿用 Done (x.xxxs)! 的提示)
    //     —— "Done" + "!" 或 help 提示;
    //   基岩版官方 BDS —— "Server started."(只认 Java 提示的话,
    //     BDS 永远停在"启动中",并会被启动超时误判成失败)。
    if (!rs.steam && !rs.startupNotified) {
        if ((text.find(L"Done") != std::wstring::npos
             && text.find(L'!') != std::wstring::npos)
            || text.find(L"\"help\"") != std::wstring::npos
            || text.find(L"Server started.") != std::wstring::npos) {
            rs.startupNotified = true;
            std::wstring hint = L"[CCGSL | 提示]: 服务器启动完毕！";
            // server-port from server.properties.
            const auto props = ccgsl::parseKeyValueLines(
                readFile(ccgsl::serverRootDir() + "/" + rs.name + "/server.properties"));
            const auto pit = props.find("server-port");
            if (pit != props.end() && !pit->second.empty()) {
                hint += L" 端口: " + utf8ToWide(pit->second);
            }
            hint += L"\n";
            emitQualifiedOutput(rs.name, hint, rs.entityToken);
        }
    }
    const std::wstring errAdd = feedErrorHandler(rs.errorHandler.get(), rs.pendingLine, text);
    if (!errAdd.empty()) {
        emitError(rs.name, errAdd);
    }
}

void CCGSLServerProcess::pollLoopOnce()
{
    std::vector<std::string> exited;
    std::vector<std::pair<std::string, bool>> restarts;
    {
            std::lock_guard<std::recursive_mutex> lock(m_mutex);
            for (auto& [name, rs] : m_servers) {
                if (!rs.conpty) {
                    continue;
                }
                const std::string raw = rs.conpty->readOutput();
                if (!raw.empty()) {
                    const std::wstring text = decodeServerOutput(raw, rs.outputEncoding);
                    rs.outputBuffer += text;
                    if (rs.outputBuffer.size() > 65536) {
                        rs.outputBuffer.erase(0, rs.outputBuffer.size() - 65536);
                    }
                    if (!rs.steam) {
                        updatePlayers(rs, text);
                    }
                    processServerOutput(rs, text);
                }
                if (!rs.conpty->isRunning()) {
                    DWORD code = 0;
                    if (!rs.conpty->tryExitCode(code)) {
                        // Completion or the final status is still unknown.
                        // Do not close the console, erase the server, or emit
                        // a synthetic successful exit in this state.
                        continue;
                    }
                    rs.conpty->close();
                    if (!rs.pendingEmit.empty()) {
                        emitQualifiedOutput(rs.name, rs.pendingEmit, rs.entityToken);
                        rs.pendingEmit.clear();
                    }
                    emitQualifiedOutput(rs.name, L"\n[服务器已退出，退出码 " + std::to_wstring(code) + L"]\n", rs.entityToken);
                    std::wstring dependencyHint;
                    constexpr DWORD kStatusDllNotFound = 0xC0000135u;
                    if (rs.bedrock && !rs.expectExit && !rs.startupNotified && code == kStatusDllNotFound) {
                        dependencyHint = ccgsl::trs(L"Windows 无法加载基岩版服务端需要的 DLL（0xC0000135）。请先安装或修复微软 Visual C++ v14 x64 运行库，再重新启动。");
                        emitQualifiedOutput(rs.name, dependencyHint + L"\n", rs.entityToken);
                        CCGSL_LOG_WARNING("Bedrock startup missing a required DLL: " + name + " (0xC0000135)");
                    }
                    if (rs.errorHandler && !rs.errorHandler->message().empty()) {
                        emitError(rs.name, utf8ToWide(rs.errorHandler->message()));
                    }
                    // 异常崩溃(非用户停止且退出码非 0):通知 UI 弹「是否 AI
                    // 协助排查」。宽限期 force-terminate 也会留下非 0 退出码,
                    // 但用户主动停止时 expectExit 已置位,不会误报。
                    if (!rs.expectExit && code != 0 && m_crashCb) {
                        std::string detail = "退出码 " + std::to_string(code);
                        if (!dependencyHint.empty()) {
                            detail += "; " + wideToUtf8(dependencyHint);
                        }
                        if (rs.errorHandler && !rs.errorHandler->message().empty()) {
                            detail += "; " + rs.errorHandler->message();
                        }
                        m_crashCb(name, detail);
                    }
                    exited.push_back(name);
                    // auto-restart only on abnormal exits (non-zero),
                    // never on a clean exit-0 shutdown.
                    if (!rs.expectExit && code != 0
                        && CCGSLConfigManager::instance().boolValue("Server", "restartServerWhenCrashed", false)) {
                        restarts.emplace_back(name, true);
                    }
                }
            }
            for (const auto& name : exited) {
                m_servers.erase(name);
                emitState(name, false);
                // 进程退出:停止该服务器的资源采样(历史保留供监控页查看)。
                CCGSLResourceMonitor::instance().detach(name);
                CCGSL_LOG_INFO("服务器已退出: " + name);
            }
        }
        // Auto-restart crashed servers (outside the lock; fresh startServer call).
        for (const auto& [name, flag] : restarts) {
            emitOutput(name, L"[CCGSL | 提示]: 服务器异常退出，正在自动重启...\n");
            std::this_thread::sleep_for(std::chrono::seconds(3));
            try {
                const std::string err = startServer(name);
                if (!err.empty()) {
                    emitError(name, utf8ToWide("自动重启失败: " + err + "\n"));
                }
            } catch (const std::exception& e) {
                emitError(name, utf8ToWide("自动重启异常: " + std::string(e.what()) + "\n"));
            } catch (...) {
                emitError(name, L"自动重启异常。\n");
            }
        }
}

void CCGSLServerProcess::cleanup(const std::string& name)
{
    const auto it = m_servers.find(name);
    if (it == m_servers.end()) {
        return;
    }
    if (it->second.conpty) {
        it->second.conpty->close();
    }
    m_servers.erase(it);
}
}
