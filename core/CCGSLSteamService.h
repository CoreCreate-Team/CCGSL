/*
 * CCGSL - CoreCreateGameServerLauncher
 * Steam 服务。
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

#include "nlohmann/json.hpp"

#include "ui/AppBus.h"
#include "CCGSLServerManager.h"
#include "CCGSLDeploymentReservation.h"

namespace ccgsl {

using json = nlohmann::json;
class OwnedProcessTree;

enum class SteamcmdInstallStage { Idle, Downloading, Extracting, Updating, Finalizing };

struct SteamcmdInstallProgress {
    SteamcmdInstallStage stage = SteamcmdInstallStage::Idle;
    int64_t received = 0;
    int64_t total = -1;
};

// SteamCMD 引导器自更新的诊断信息(只给自测/日志看,不参与业务判定)。
// 为什么要带出来:自更新"返回 true"只说明子进程在 120 秒内结束了 ——
// 输出管道没接通时它同样是 true(那段代码看输出只是为了判致命错误)。
// 把读到的字节数与最后一行带出来,自测才能证明"管道真的流过数据",
// 而不是"没跑到"的假绿。
struct SteamcmdSelfUpdateDiag {
    int exitCode = -1;        // 子进程退出码;-1 = 启动失败或超时
    size_t outputBytes = 0;   // 经管道读到的字节数(0 = 输出通道没跑通)
    std::string lastLine;     // 最后一行非空输出(截断到 200 字节)
    long long elapsedMs = 0;  // 实际耗时(含自更新下载时间)
};

class CCGSLSteamService
{
public:
    static CCGSLSteamService &instance();

    std::string steamcmdDir() const;
    bool isInstalled() const;

    // SteamCMD 下载安装(异步)
    bool installSteamCmd();
    bool installing() const { return m_installActive.load(); }
    SteamcmdInstallProgress steamcmdInstallProgress() const;
    void cancelInstallSteamCmd();

    // SteamCMD 部署 appid → install_dir(异步;日志/进度/结果经回调)。
    // directDownload:egg 的 ccgsl.download_url 直链部署块({url,
    // flatten_suffix, expected});非空时走直链下载解压,不走 SteamCMD。
    // Empty error means accepted, not installed. Final result is asynchronous.
    std::string deploy(const std::string &appid, const std::string &installDir, bool anonymous,
                       const std::string &branch, bool windowsInstall,
                       const json &directDownload, const ServerInstanceToken& expectedInstance);
    // Cancellation requests tracked writer shutdown; downloaded files and registration remain.
    void cancelDeploy();
    std::string deployCancellationCleanupError();
    bool deploying() const;
    // 用户是否主动取消了部署(UI 据此抑制「部署失败」弹窗)。
    bool deployCancelled() const { return m_deployCancelled.load(); }

    // AppID 名称查询(Steam Store API,异步)
    void lookupAppidName(const std::string &appid);

    // 游戏注册表(egg 优先,内置回退)
    json games() const;

    // Steam 服务器注册表(全局列表 server_type=="steam" 条目)
    json steamServers() const;   // [{global_index, config}]
    std::string registerSteamServer(const json &server,
                                   const ServerInstanceToken& expectedInstance = {},
                                   ServerInstanceToken* registeredInstance = nullptr);
    std::string updateSteamServer(int globalIndex, const json &server,
                                 const std::string& expectedName,
                                 const ServerInstanceToken& expectedInstance);
    std::string removeSteamServer(int globalIndex, const std::string& expectedName,
                                 const ServerInstanceToken& expectedInstance);
    std::string updateSteamServerIcon(const std::string& name, const std::string& icon,
                                     const ServerInstanceToken& expectedInstance);
    json buildSteamServer(const json &game, const std::string &serverName,
                          const json &varValues = json::object()) const;
    // An empty configuration with choices means the AppID has multiple catalog matches.
    json buildSteamServerFromAppid(const std::string &appid, const std::string &name,
                                   json &choices, const std::string &gameKey = {}) const;
    std::string localIconPath(const std::string &appid, const std::string &key) const;

    // SteamGridDB 图标:需要「设置 → Steam 设置」
    // 中的 API Key;同步阻塞,须在后台线程调用。成功时写入
    // Servers/<serverName>/steam_<appid>.jpg 并返回 true。
    bool downloadSteamGridDbIcon(const std::string &appid, const std::string &serverName);
    bool downloadSteamCdnIcon(const std::string &appid, const std::string &serverName);

    // 回调(camelCase 信号名 + Callback;后台线程触发)
    void setSteamcmdInstallProgressCallback(std::function<void()> cb);
    void setSteamcmdInstalledCallback(std::function<void(bool, const std::string &)> cb);
    void setDeployLogCallback(std::function<void(const std::string &)> cb) { m_deployLogCb = std::move(cb); }
    void setDeployProgressCallback(std::function<void(double, const std::string &)> cb) { m_deployProgressCb = std::move(cb); }
    void setDeployFinishedCallback(std::function<void(const std::string &, bool, const std::string &)> cb) { m_deployFinishedCb = std::move(cb); }
    void setAppidNameResolvedCallback(std::function<void(const std::string &, const std::string &)> cb) { m_appidNameCb = std::move(cb); }

    // 部署日志滚动缓冲 + 最近进度(供「部署中」弹窗使用;与页面无关)。
    std::string deployLogBuffer();
    double deployPercent() const { return m_deployLastPercent; }
    std::string deployStatusText();

private:
    CCGSLSteamService() = default;
    bool steamcmdReady(const std::string& directory) const;
    std::string installSteamCmdFiles(const std::string& targetDir, const std::string& zipPath);
    std::string finishSteamCmdInstall(const std::string& targetDir, const std::string& tempDir);

    // Called only after this worker has finished every local file operation and
    // can never launch another process. Unknown child state keeps the claim busy.
    void finishDeployment(const std::string& appid, bool ok, std::string message) noexcept;
    void parseProgressLine(const std::string &line);
    int64_t dirSize(const std::string &path) const;
    // 直链部署线程体(下载 zip → 解压 → 摊平 → 校验)。
    void deployDirect(const std::string &appid, const std::string &installAbs, const json &spec);
    // SteamCMD 部署产物校验:安装目录里是否存在真实游戏文件
    // (排除 steamapps/installscript.vdf 等 steamcmd 自产文件)。
    bool installHasGameFiles(const std::string &dir) const;
    // steamcmd 部署两阶段(自更新检查 + 最多 3 次尝试);返回
    // (ok, lastError),结果回调与状态复位由 deploy() 统一收尾。
    std::pair<bool, std::string> runSteamcmdDeployPhases(
        const std::string &appid, const std::string &installAbs,
        const std::vector<std::wstring> &wargs, const std::wstring &cwd,
        const std::wstring &exeW);

    // F-301:两段部署阶段各拆成一个具名成员(共同骨架走 runChildAndDrain(),
    // 见 core/CCGSLSteamServiceDetail.h)。
    // 返回非空 = 致命失败(已 emit + 已置 m_deployErrorReported)。
    std::string runUpdateCheckPhase(const std::wstring &exeW, const std::wstring &cwd);
    // 一次 app_update 尝试:Ok = 成功;Retry = 本次失败可再试;
    // Abort = 立刻收尾(启动失败 / 已置 m_deployErrorReported)。
    enum class DeployAttempt { Ok, Retry, Abort };
    DeployAttempt runDeployAttempt(const std::vector<std::wstring> &wargs, const std::wstring &cwd,
                                   const std::string &appid, const std::string &installAbs,
                                   std::string &lastError);

    enum class DirectPhase { Ok, Failed, Cancelled };
    void runDirectDeployThread(const std::string &appid, const std::string &installAbs,
                               const std::string &url, const std::string &flattenSuffix,
                               const std::string &expected);
    DirectPhase directDownloadPhase(const std::string &url, const std::string &installAbs,
                                    std::string &message);
    bool directExtractAndInstall(const std::string &installAbs, const std::string &flattenSuffix,
                                 std::string &message);
    std::string directFindSourceDir(const std::string &extractDir, const std::string &flattenSuffix,
                                    std::string &message);
    bool directMoveContents(const std::string &srcDir, const std::string &installAbs,
                            std::string &message);
    bool directVerifyResult(const std::string &installAbs, const std::string &expected,
                            std::string &message);

    void emitDeployLog(const std::string &line) {
        if (m_deployLogCb) m_deployLogCb(line);
        std::lock_guard<std::mutex> lock(m_deployLogMutex);
        m_deployLogBuf += line + "\n";
        if (m_deployLogBuf.size() > 65536) {
            m_deployLogBuf.erase(0, m_deployLogBuf.size() - 65536);
        }
    }
    void emitDeployProgress(double percent, const std::string &text) {
        {
            std::lock_guard<std::mutex> lock(m_deployMutex);
            if (!m_deployActive || m_deployFinishing) return;
            std::lock_guard<std::mutex> statusLock(m_deployStatusMutex);
            m_deployLastStatus = text;
            m_deployLastPercent = percent;
        }
        if (m_deployProgressCb) m_deployProgressCb(percent, text);
    }
    void emitDeployFinished(const std::string &appid, bool ok, std::string message) noexcept;
    void emitInstallProgress(SteamcmdInstallProgress progress);
    void emitInstalled(bool ok, const std::string &message);
    void emitAppidName(const std::string &appid, const std::string &name) { if (m_appidNameCb) m_appidNameCb(appid, name); }

    mutable std::mutex m_installProgressMutex;
    SteamcmdInstallProgress m_installProgress;
    std::function<void()> m_installProgressCb;
    std::function<void(bool, const std::string &)> m_installedCb;
    std::function<void(const std::string &)> m_deployLogCb;
    std::function<void(double, const std::string &)> m_deployProgressCb;
    std::function<void(const std::string &, bool, const std::string &)> m_deployFinishedCb;
    std::function<void(const std::string &, const std::string &)> m_appidNameCb;

    std::atomic<bool> m_installActive{false};
    std::atomic<bool> m_cancelInstall{false};
    std::atomic<bool> m_deployActive{false};
    std::atomic<bool> m_deployCancelled{false};
    bool m_deployFinishing = false; // guarded by m_deployMutex

    std::mutex m_deployMutex;
    std::shared_ptr<OwnedProcessTree> m_deployWriters;
    DeploymentWriterReservation m_deployReservation;
    // Retained legacy join barrier; the cancellation path creates no cleanup
    // thread and never unregisters or deletes a deployment directory.
    std::thread m_deployCleanupThread;

    // 部署任务状态(在启动后台线程前设置,仅后台线程读取)
    std::string m_currentAppid;
    std::string m_installDir;
    ServerInstanceToken m_deployInstance;
    std::string m_deployCancellationCleanupError;
    bool m_deployErrorReported = false;

    // 部署日志滚动缓冲 + 最近进度(「部署中」弹窗读取)
    std::mutex m_deployLogMutex;
    std::string m_deployLogBuf;
    std::atomic<double> m_deployLastPercent{ -1.0 };
    std::mutex m_deployStatusMutex;
    std::string m_deployLastStatus;
    std::string m_deployTaskId; // 后台任务 id(服务侧收敛红点/状态)
};

} // namespace ccgsl
