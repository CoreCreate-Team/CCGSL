#pragma once

// SteamService 内部小工具(进程管理/大小格式化/常量)。
// 仅在 CCGSLSteamService 相关 cpp 的 namespace ccgsl 内包含。

namespace {
constexpr auto kSteamcmdUrl = "https://steamcdn-a.akamaihd.net/client/installer/steamcmd.zip";
constexpr auto kUserAgent =
    L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    L"(KHTML, like Gecko) Chrome/140.0.0.0 Safari/537.36 Edg/140.0.0.0";

// Steam deployment phases share an owned Job: create suspended, attach before
// resume, then drain output until every descendant is gone. Cancellation retains
// the group through the service; a borrowed root HANDLE is never shutdown proof.
// Standalone SteamCMD installation uses its own Job and keeps its own deadline.
// 依赖:本头必须在本 TU 已 include core/CCGSLChildProcess.h **之后**、于
// namespace ccgsl 内包含(与其它 Detail 头同约定,头内不写 #include)。
struct DeployChildRun {
    DWORD startError = 0;   // 0 = 起进程成功(ChildProcess::start 的约定)
    ChildWaitResult waited;
};

DeployChildRun runChildAndDrain(ChildProcess& proc, OwnedProcessTree& writers,
                                const std::wstring& cmdline, const std::wstring& cwd,
                                const ChildWaitSpec& spec)
{
    DeployChildRun out;
    out.startError = proc.start(cmdline, cwd.c_str(), CREATE_NO_WINDOW, &writers);
    if (out.startError != 0) return out;
    out.waited = waitOwnedChildProcess(proc, writers, spec);
    return out;
}

std::string formatDecimal(double v)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%.1f", v);
    return std::string(buf);
}

// steamcmd.zip 解压出的 steamcmd.exe 是引导器,首次运行必须联网自更新,
// 否则后续 app_update 会以 "Steam needs to be online to update" 失败
// (国内网络常见)。返回 true 表示更新检查正常结束;false 时 err 带提示。
// diag(可空)只用于自测/日志:把退出码、读到的字节数、最后一行带出来。
//
// 时限判定(2026-09-18 改,有实测依据):
//   引导器首次自更新要下 ~28MB,官方输出 "[----] 正在下载更新 (已下载
//   7,346/27,505 KB)";实测慢网一次 **718 秒**(约 12 分钟)。原来这里是固定
//   120 秒墙钟 —— 于是慢网下每次都在下载中途被杀,
//   installSteamCmd **永远装不完**(这不是本次引入的,收敛前同样是 120 秒)。
//   现在改成两道界限,都不再看"固定墙钟"是不是用完:
//     kSteamcmdSelfUpdateSilentMs:连续这么久**一个字节输出都没有**才判超时
//       (下载/校验进行中会持续打印进度 → 不会被误杀);
//     kSteamcmdSelfUpdateMaxMs:总上限兜底(防止一个永远慢慢吐字节的进程挂住 UI)。
//   两个值都是可配置常量,要与自测里那一例的外层 -TimeoutSec 一起改。
constexpr int kSteamcmdSelfUpdateSilentMs = 180 * 1000;   // 静默 180 秒 = 卡死
constexpr int kSteamcmdSelfUpdateMaxMs = 30 * 60 * 1000;  // 总上限 30 分钟

struct SteamcmdWriterScope {
    OwnedProcessTree writers{OwnedProcessTree::Completion::ActiveMembers};

    ~SteamcmdWriterScope()
    {
        // The installation worker still owns its busy flag when this runs,
        // including after a failed launch or an exception in output handling.
        writers.seal();
        DWORD error = 0;
        if (writers.releaseReady(error)) return;
        writers.requestStop();
        while (!writers.releaseReady(error)) {
            Sleep(250);
        }
    }
};

bool runSteamcmdSelfUpdate(const std::string& steamcmdDir, std::string& err,
                           SteamcmdSelfUpdateDiag* diag = nullptr,
                           const std::function<bool()>& isCancelled = std::function<bool()>())
{
    const std::wstring exeW = utf8ToWide(steamcmdDir + "/steamcmd.exe");
    std::vector<std::wstring> args{ exeW, L"+quit" };
    const std::wstring cmdline = buildWindowsCmdline(args);
    const auto startedAt = std::chrono::steady_clock::now();

    // Keep the most recent 256 KiB for diagnostics and fatal update markers.
    std::string output;
    ChildWaitSpec spec;
    spec.idleTimeoutMs = kSteamcmdSelfUpdateSilentMs;
    spec.timeoutMs = kSteamcmdSelfUpdateMaxMs;
    spec.pollIntervalMs = 50;
    spec.sleepOnlyWhenIdle = true;
    spec.isCancelled = isCancelled;
    spec.onChunk = [&output](const char* data, size_t size) {
        output.append(data, size);
        if (output.size() > 256 * 1024) {
            output.erase(0, output.size() - 256 * 1024);
        }
    };
    // 诊断信息在**每条返回路径**上都填,自测才能看到失败时的真实形态。
    const auto fillDiag = [&](int exitCode) {
        if (!diag) {
            return;
        }
        diag->exitCode = exitCode;
        diag->outputBytes = output.size();
        diag->elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - startedAt).count();
        diag->lastLine.clear();
        // 最后一行非空输出(steamcmd 正常收尾会打印版本/更新检查结果)。
        size_t end = output.find_last_not_of("\r\n");
        if (end != std::string::npos) {
            const size_t begin = output.find_last_of('\n', end);
            std::string last = output.substr(begin == std::string::npos ? 0 : begin + 1,
                                             end - (begin == std::string::npos ? 0 : begin + 1) + 1);
            if (last.size() > 200) {
                last.resize(200);
            }
            diag->lastLine = trim(last);
        }
    };
    if (isCancelled && isCancelled()) {
        fillDiag(-1);
        err = "用户取消";
        return false;
    }
    SteamcmdWriterScope scope;
    ChildProcess proc;
    const auto run = runChildAndDrain(proc, scope.writers, cmdline, utf8ToWide(steamcmdDir), spec);
    if (run.startError) {
        fillDiag(-1);
        err = "启动 steamcmd 失败 (WinError " + std::to_string(run.startError) + ")";
        return false;
    }
    const ChildWaitResult& waited = run.waited;
    if (waited.cancelled) {
        fillDiag(-1);
        err = "用户取消";
        return false;
    }
    if (waited.timedOut) {
        fillDiag(-1);
        // 两种时限各自给出可行动的原因(静默 = 网络卡住;总上限 = 下载过慢)。
        err = waited.idleTimedOut
                  ? ("自更新检查超时(" + std::to_string(kSteamcmdSelfUpdateSilentMs / 1000)
                     + " 秒没有任何输出),请检查网络后重试")
                  : ("自更新检查超时(超过 "
                     + std::to_string(kSteamcmdSelfUpdateMaxMs / 60000)
                     + " 分钟仍没结束),请检查网络后重试");
        return false;
    }
    if (waited.ownedTreeError || !waited.ownedTreeQuiescent) {
        fillDiag(-1);
        err = "无法确认 SteamCMD 自更新的退出状态，请稍后重试。";
        return false;
    }
    fillDiag(waited.exitCode);

    const std::string low = toLower(output);
    if (low.find("steam needs to be online") != std::string::npos
        || low.find("fatal error") != std::string::npos) {
        err = "SteamCMD 首次自更新失败(无法连接 Steam 更新服务器,请检查网络/代理)。"
              "可在「设置 → Steam 设置」指向已更新的 SteamCMD 目录,或手动放置更新后的 steamcmd 到: "
              + steamcmdDir;
        return false;
    }
    if (waited.exitCode != 0) {
        err = "SteamCMD 更新失败（退出码 " + std::to_string(waited.exitCode)
              + "），请重试。";
        return false;
    }
    return true;
}

} // namespace

