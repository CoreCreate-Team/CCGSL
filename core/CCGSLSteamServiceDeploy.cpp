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
#include "CCGSLZipUtils.h"
#include "CCGSLCryofallLaunchPolicy.h"
#include "CCGSLCryofallRuntime.h"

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

// F-301:阶段一 —— 自更新检查(原先与主部署挤在同一个 185 行函数里)。
// 返回非空 = 致命失败(已 emitDeployLog + 已置 m_deployErrorReported),
// 调用方直接把它当 lastError 返回。
std::string CCGSLSteamService::runUpdateCheckPhase(const std::wstring& exeW, const std::wstring& cwd)
{
    // steamcmd 首次运行会自更新并重启自身,真实会话会脱离本管道,
    // 导致我们把自更新启动器的退出码(0)误报为部署成功。先用一次
    // 空运行(+quit)让自更新落地,再运行真正的部署命令。
    // 输出持续排空到整个受控 Job 退出；90 秒截止只请求停止本 Job，
    // 只有确认全部写入者退出后才允许后续阶段。
    emitDeployLog("正在检查 SteamCMD 更新…");
    std::string updateOut; // 更新检查输出滚动缓冲(致命错误判定用)
    std::vector<std::wstring> preArgs{ exeW, L"+quit" };
    const std::wstring preCmdline = buildWindowsCmdline(preArgs);
    // 样板走单一实现(core/CCGSLChildProcess.h,F-122);本处特有语义原样保留:
    // 90 秒截止由 owned wait 请求停止并确认整个 Job、
    // 取消源 = m_deployCancelled、无输出时 50ms 一拍、不 trim、
    // 退出后不排空管道(残余半行按一段交出去即可)。
    ChildWaitSpec spec;
    spec.timeoutMs = 90 * 1000;
    spec.pollIntervalMs = 50;
    spec.sleepOnlyWhenIdle = true;
    spec.terminateOnTimeout = true;
    spec.terminateOnCancel = true;
    spec.drainTail = false;
    spec.splitTail = true;
    spec.flushTailLine = true;
    spec.isCancelled = [this] { return m_deployCancelled.load(); };
    spec.onLine = [this, &updateOut](const std::string& line) {
        updateOut += line + "\n";
        emitDeployLog(line);
    };
    // Attach a suspended root before resume, then drain output until the whole Job exits.
    std::shared_ptr<OwnedProcessTree> writers;
    { std::lock_guard<std::mutex> lock(m_deployMutex); writers = m_deployWriters; }
    if (!writers) { m_deployErrorReported = true; return "无法确认部署进程保护，未开始下载。"; }
    ChildProcess proc;
    const DeployChildRun run = runChildAndDrain(proc, *writers, preCmdline, cwd, spec);
    if (run.startError != 0) {
        m_deployErrorReported = true;
        return "无法启动受保护的 SteamCMD 更新进程 (WinError " + std::to_string(run.startError) + ")。";
    }
    proc.closeAll();
    if (!run.waited.ownedTreeQuiescent) {
        m_deployErrorReported = true;
        return "SteamCMD 进程检查失败，部署未完成。";
    }
    if (run.waited.ownedTreeError) {
        m_deployErrorReported = true;
        return run.waited.ownedTailTruncated
            ? "SteamCMD 输出读取未完成，已下载文件已保留。"
            : "无法读取 SteamCMD 进程结果，已下载文件已保留。";
    }
    if (run.waited.timedOut)
        emitDeployLog("SteamCMD 更新检查超时，写入进程已退出，继续部署…");
    Sleep(1000);
    // 引导器自更新致命失败:继续部署必然失败,直接给出可行动提示。
    const std::string lowUpdate = toLower(updateOut);
    if (lowUpdate.find("steam needs to be online") != std::string::npos
        || lowUpdate.find("fatal error") != std::string::npos) {
        const std::string msg =
            "SteamCMD 自更新失败(无法连接 Steam 更新服务器,可能需要网络加速器)。"
            "请检查网络后重试;或在「设置 → Steam 设置」指向已更新的 SteamCMD 目录。";
        emitDeployLog(msg);
        m_deployErrorReported = true;
        return msg;
    }
    return std::string();
}

// F-301:阶段二 —— app_update 的**一次**尝试(原先在 3 次重试循环体内)。
// Ok = 本次成功(产物校验也过了);Retry = 本次失败,可再试;
// Abort = 必须立刻收尾(启动失败 / 已置 m_deployErrorReported)——
// 与拆分前那两处 `return { false, … }` 同义。
CCGSLSteamService::DeployAttempt CCGSLSteamService::runDeployAttempt(
    const std::vector<std::wstring>& wargs, const std::wstring& cwd, const std::string& appid,
    const std::string& installAbs, std::string& lastError)
{
    const std::wstring cmdline = buildWindowsCmdline(wargs);

    // 样板走单一实现(core/CCGSLChildProcess.h,F-122);本处特有语义原样保留:
    // **无**新增总超时；取消通过受控 Job 处理，确认整个进程树退出，
    // 行 trim 后按输出判定失败 + 转发 +
    // 解析进度、每 10 秒一次"已下载 xx"心跳、退出后残余按一段判定。
    std::string tail;
    bool failedLine = false;
    const auto markFailure = [&failedLine](const std::string& text) {
        // steamcmd 即便 app_update 失败也可能以 0 退出,必须按输出判定。
        if (text.find("Failed installing AppID") != std::string::npos
            || text.find("ERROR!") != std::string::npos) {
            failedLine = true;
        }
    };
    ChildWaitSpec spec;
    spec.trimLines = true;
    // 排空非阻塞(收敛前那处是 PeekNamedPipe 判空即停):这里没有总超时,
    // 但「取消部署」由另一线程终止进程 —— 阻塞排空会在取消之后继续等
    // steamcmd 留下的子进程(它会把写端交出去),取消因此看起来"没反应"。
    // 夹具实测同形状:阻塞 8030ms vs 非阻塞 101ms。
    spec.drainBlocking = false;
    spec.isCancelled = [this] { return m_deployCancelled.load(); };
    spec.onLine = [&](const std::string& text) {
        markFailure(text);
        emitDeployLog(text);
        parseProgressLine(text);
    };
    spec.onChunk = [&tail](const char* data, size_t size) { tail.append(data, size); };
    spec.tickEveryMs = 10 * 1000;
    spec.tick = [this] {
        // 目录大小含 Steam 自产文件，不能当作网络已下载量。
        // 数字进度只采用 parseProgressLine 解析到的 SteamCMD 真实输出。
        emitDeployProgress(m_deployLastPercent, "正在等待 SteamCMD 响应…");
    };
    // Attach a suspended root before resume, then drain output until the whole Job exits.
    std::shared_ptr<OwnedProcessTree> writers;
    { std::lock_guard<std::mutex> lock(m_deployMutex); writers = m_deployWriters; }
    if (!writers) {
        m_deployErrorReported = true; lastError = "无法确认部署进程保护，未开始下载。";
        return DeployAttempt::Abort;
    }
    ChildProcess proc;
    const DeployChildRun run = runChildAndDrain(proc, *writers, cmdline, cwd, spec);
    if (run.startError != 0) {
        CCGSL_LOG_ERROR("SteamCMD 启动失败 err=" + std::to_string(run.startError)
                        + " cmd=" + wideToUtf8(cmdline) + " cwd=" + wideToUtf8(cwd));
        m_deployErrorReported = true;
        lastError = "SteamCMD 启动失败 (WinError " + std::to_string(run.startError)
                    + ")，请检查 SteamCMD 是否已正确安装。";
        return DeployAttempt::Abort;
    }
    const int exitCode = run.waited.exitCode;
    if (!tail.empty()) {
        const std::string text = trim(tail);
        if (!text.empty()) {
            markFailure(text);
            emitDeployLog(text);
            parseProgressLine(text);
        }
    }
    proc.closeReadPipe();
    proc.closeThread();
    proc.closeProcessHandle();
    if (!run.waited.ownedTreeQuiescent || run.waited.ownedTreeError) {
        m_deployErrorReported = true;
        lastError = !run.waited.ownedTreeQuiescent
            ? "SteamCMD 进程检查失败，部署未完成。"
            : (run.waited.ownedTailTruncated
                ? "SteamCMD 输出读取未完成，已下载文件已保留。"
                : "无法读取 SteamCMD 进程结果，已下载文件已保留。");
        return DeployAttempt::Abort;
    }
    if (run.waited.cancelled) { lastError = "已请求取消部署，已下载文件将保留。"; return DeployAttempt::Abort; }
    if (m_deployErrorReported) {
        return DeployAttempt::Abort;
    }
    bool ok = !failedLine && exitCode == 0;
    if (ok) {
        // 产物验证:steamcmd 可能以 0 退出但实际一个字节都没下载
        // (AppID 不支持匿名登录 → 0 mounted depots,仅生成空的
        // appmanifest/installscript)。此时安装目录里除 steamcmd
        // 自产文件外没有任何游戏文件,必须视为失败。
        const std::string acf = installAbs + "/steamapps/appmanifest_" + appid + ".acf";
        if (!fileExists(acf)) {
            ok = false;
            lastError = "未生成 " + acf;
            emitDeployLog("警告：steamcmd 已退出但未生成 " + acf + "，视为部署失败。");
        } else if (!installHasGameFiles(installAbs)) {
            ok = false;
            lastError = "AppID " + appid
                + " 下载内容为空：该 AppID 可能不支持匿名下载（需要登录拥有该游戏的 Steam 账号）。"
                  "请改用支持匿名下载的 Egg，或在 SteamCMD 终端手动登录后重试。";
            emitDeployLog("警告：steamcmd 报告成功，但安装目录为空（0 mounted depots）。"
                          "该 AppID 大概率需要 Steam 正版账号登录，匿名下载不可用。");
        }
    } else {
        lastError = "steamcmd 失败(exit " + std::to_string(exitCode) + ")";
    }
    return ok ? DeployAttempt::Ok : DeployAttempt::Retry;
}

// F-301:编排 —— 取消闸门 + 最多 3 次重试(原函数只留这一层)。
std::pair<bool, std::string> CCGSLSteamService::runSteamcmdDeployPhases(
    const std::string& appid, const std::string& installAbs,
    const std::vector<std::wstring>& wargs, const std::wstring& cwd, const std::wstring& exeW)
{
    if (const std::string updateErr = runUpdateCheckPhase(exeW, cwd); !updateErr.empty()) {
        return { false, updateErr };
    }

    // 取消部署:更新检查阶段被终止后直接收尾,不再进入下载。
    if (m_deployCancelled) {
        return { false, "已取消部署" };
    }

    // 部署主运行:Steam 侧对匿名 appinfo 的临时拒绝会让 app_update
    // 以 "Missing configuration" 失败,自动重试最多 3 次。
    bool ok = false;
    std::string lastError = "部署失败";
    for (int attempt = 1; attempt <= 3 && !ok; ++attempt) {
        if (attempt > 1) {
            emitDeployLog("部署失败(第 " + std::to_string(attempt - 1)
                          + " 次尝试)，30 秒后自动重试…");
            for (int i = 0; i < 30 && !m_deployCancelled; ++i) {
                Sleep(1000);
            }
            if (m_deployCancelled) {
                break;
            }
            emitDeployLog("> 自动重试第 " + std::to_string(attempt) + " 次");
        }
        const DeployAttempt outcome = runDeployAttempt(wargs, cwd, appid, installAbs, lastError);
        if (outcome == DeployAttempt::Abort) {
            return { false, lastError };
        }
        ok = (outcome == DeployAttempt::Ok);
    }
    return { ok, lastError };
}

std::string CCGSLSteamService::deploy(const std::string &appid, const std::string &installDir,
                               bool anonymous, const std::string &branch, bool windowsInstall,
                               const json &directDownload, const ServerInstanceToken& expectedInstance)
{
    const std::string directUrl =
        directDownload.is_object() ? jsonString(directDownload, "url") : std::string();
    std::string steamcmdPath;
    bool admitted = false;
    {
        std::lock_guard<std::mutex> lock(m_deployMutex);
        if (directUrl.empty()) {
            steamcmdPath = steamcmdDir();
            if (!steamcmdReady(steamcmdPath)) {
                return "SteamCMD 未就绪，请完成安装后重试。";
            }
        }
        bool expected = false;
        admitted = m_deployActive.compare_exchange_strong(expected, true);
        if (admitted) {
            m_deployCancelled = false;
            m_deployFinishing = false;
        }
    }
    if (!admitted) {
        emitDeployLog("已有 SteamCMD 任务正在运行，请稍候。");
        return "已有 SteamCMD 任务正在运行，请稍候。";
    }
    bool workerDispatchAttempted = false;
    try {
    emitDeployProgress(-1.0, "正在准备部署…");
    // Keep the legacy join/log ordering; new cancellation never starts a
    // directory-cleanup thread. The target reservation protects current IO.
    if (m_deployCleanupThread.joinable()) {
        m_deployCleanupThread.join();
    }
    // A newly accepted job owns a fresh log. Keep the current log intact when
    // the busy CAS above rejects, and finish old cleanup before resetting it.
    {
        std::lock_guard<std::mutex> lock(m_deployLogMutex);
        m_deployLogBuf.clear();
    }
    m_currentAppid = appid;
    m_deployErrorReported = false;
    std::error_code ec;
    const std::string installAbs = fsPathUtf8(std::filesystem::absolute(fsPath(installDir), ec));
    if (ec) {
        const std::string error = "无法确认部署目录，未开始部署。";
        emitDeployFinished(appid, false, error);
        return error;
    }
    const auto registeredName = fsFileNameUtf8(fsPath(installAbs));
    auto writers = std::make_shared<OwnedProcessTree>();
    std::string reservationError;
    auto reservation = CCGSLServerManager::instance().reserveDeploymentWriter(
        registeredName, expectedInstance, installAbs, reservationError);
    if (!reservation) {
        if (reservationError.empty()) reservationError = "服务器或目录正在使用，未开始部署。";
        emitDeployLog(reservationError);
        emitDeployFinished(appid, false, reservationError);
        return reservationError;
    }
    {
        std::lock_guard<std::mutex> lock(m_deployMutex);
        m_deployReservation = std::move(reservation);
        m_deployWriters = writers;
        m_installDir = installAbs;
        m_deployInstance = expectedInstance;
        m_deployCancellationCleanupError.clear();
    }
    // A cancel that arrived while this claim was being published is sticky,
    // including the gap before the first child is attached/resumed.
    if (m_deployCancelled.load()) writers->requestStop();
    std::filesystem::create_directories(fsPath(installAbs), ec);
    if (ec) {
        const std::string error = "无法创建部署目录，未开始下载。";
        finishDeployment(appid, false, error);
        return error;
    }
    m_deployTaskId = AppBus::instance().beginTask("steam", "部署 " + registeredName, registeredName);

    // 直链部署分支:egg 声明了 ccgsl.download_url(非 SteamCMD 服务器,
    // 如泰拉瑞亚/tShock/tModLoader),直接下载 zip 解压安装。
    if (!directUrl.empty()) {
        workerDispatchAttempted = true;
        deployDirect(appid, installAbs, directDownload);
        return {};
    }

    const std::string exe = steamcmdPath + "/steamcmd.exe";
    // 顺序很重要:force_install_dir 必须在 login 之前,否则 steamcmd 会
    // 警告 "Please use force_install_dir before logon!" 并让 app_update
    // 以 "Missing configuration" 失败。
    std::vector<std::string> args{
        "+force_install_dir", installAbs,
        "+login", "anonymous",
        "+@ShutdownOnFailedCommand", "1",
        "+@NoPromptForPassword", "1",
    };
    if (windowsInstall) {
        args.push_back("+@sSteamCmdForcePlatformType");
        args.push_back("windows");
    }
    if (!anonymous) {
        emitDeployLog("提示：该游戏可能不支持匿名下载，CCSL 将尝试匿名登录；如失败，请在 SteamCMD 终端手动登录。");
    }
    args.push_back("+app_update");
    args.push_back(appid);
    if (!branch.empty()) {
        args.push_back("-beta");
        args.push_back(branch);
    }
    args.push_back("validate");
    args.push_back("+quit");

    std::string joined;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i) {
            joined += " ";
        }
        joined += args[i];
    }
    emitDeployLog("> steamcmd " + joined);
    emitDeployLog("SteamCMD 首次运行会自动更新自身，之后开始下载，可能需要较长时间，请耐心等待。");

    // 子进程 CWD 也必须走 UTF-8 → 宽(absolute(std::string).string() 会按
    // CP_ACP 把中文 steamcmd 目录转成乱码,CreateProcess 直接失败)。
    std::error_code cwdEc;
    const std::wstring cwd = std::filesystem::absolute(fsPath(steamcmdPath), cwdEc).wstring();
    std::vector<std::wstring> wargs;
    wargs.reserve(args.size() + 1);
    wargs.push_back(utf8ToWide(exe));
    for (const auto &a : args) {
        wargs.push_back(utf8ToWide(a));
    }

    const auto registeredCfg = CCGSLServerManager::instance().readServerConfig(registeredName);
    const auto registeredExtra = jsonObject(registeredCfg, "extra_data");
    const auto rawArgs = registeredExtra.find("args");
    bool argumentsValid = rawArgs != registeredExtra.end() && rawArgs->is_array();
    std::vector<std::string> configuredArguments;
    if (argumentsValid) {
        for (const auto& value : *rawArgs) {
            if (value.is_string()) configuredArguments.push_back(value.get<std::string>());
            else argumentsValid = false;
        }
    }
    const bool needsCryofallRuntime = cryofallManagedDefaultLaunch(
        appid, jsonString(registeredExtra, "game_key"), jsonString(registeredExtra, "egg_file"),
        trim(jsonString(registeredCfg, "core_file_name")), argumentsValid,
        configuredArguments).enabled;
    workerDispatchAttempted = true;
    std::thread([this, appid, wargs, cwd, exe, installAbs, needsCryofallRuntime]() {
        try {
        // 两阶段部署(自更新检查 + 最多 3 次尝试)在 runSteamcmdDeployPhases
        // 内完成;这里只做收尾:错误上报、结果回调与状态复位。
        const auto [ok, lastError] =
            runSteamcmdDeployPhases(appid, installAbs, wargs, cwd, utf8ToWide(exe));
        if (m_deployErrorReported) {
            finishDeployment(appid, false, lastError);
            return;
        }
        if (ok && needsCryofallRuntime) {
            emitDeployLog("正在准备 CryoFall 运行环境…");
            emitDeployProgress(-1.0, "正在准备 CryoFall 运行环境…");
            const auto runtime = prepareCryofallRuntime(installAbs,
                [this] { return m_deployCancelled.load(); },
                [this](int64_t received, int64_t total) {
                    const double percent = total > 0 ? 100.0 * received / total : -1.0;
                    emitDeployProgress(percent, "正在准备 CryoFall 运行环境…");
                });
            if (!runtime.ok) { finishDeployment(appid, false, runtime.error); return; }
        }
        CCGSL_LOG_INFO("Steam 部署结束 appid=" + appid + " ok=" + (ok ? "1" : "0")
                       + " err=[" + lastError + "] cancelled="
                       + (m_deployCancelled ? "1" : "0"));
        finishDeployment(appid, ok, ok ? "部署完成" : ("部署失败: " + lastError));
        } catch (...) {
            m_deployErrorReported = true;
            // A line/progress callback may have thrown while descendants still
            // write. Stop only this retained group, then let sealed completion
            // prove the whole group empty before releasing its directory.
            try {
                std::shared_ptr<OwnedProcessTree> failedWriters;
                { std::lock_guard<std::mutex> lock(m_deployMutex); failedWriters = m_deployWriters; }
                if (failedWriters) failedWriters->requestStop();
            } catch (...) {}
            finishDeployment(appid, false, "部署线程异常，已下载文件已保留。");
        }
    }).detach();
    return {};
    } catch (...) {
        const std::string error = workerDispatchAttempted
            ? "部署任务启动状态未确认，目录仍受保护。"
            : "无法开始部署，已下载文件已保留。";
        if (!workerDispatchAttempted) {
            bool claimed = false;
            { std::lock_guard<std::mutex> lock(m_deployMutex); claimed = static_cast<bool>(m_deployReservation); }
            if (claimed) finishDeployment(appid, false, error); // Known: no worker was dispatched.
            else emitDeployFinished(appid, false, error);
        } else {
            // Dispatch may already have started a worker. Never seal/release on
            // this caller thread; retain the claim until that worker proves IO done.
            try {
                std::shared_ptr<OwnedProcessTree> uncertainWriters;
                { std::lock_guard<std::mutex> lock(m_deployMutex); uncertainWriters = m_deployWriters; }
                if (uncertainWriters) uncertainWriters->requestStop();
                emitDeployProgress(-1.0, error);
            } catch (...) {}
        }
        return error;
    }
}
} // namespace ccgsl

