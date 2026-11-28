/*
 * CCGSL - CoreCreateGameServerLauncher
 * 自更新检查 + 增量更新:
 *   check()      —— 先读仓库网页自带的 <base>/<owner>/<repo>/releases.json
 *                  (不需要令牌,不受 api/v5 每 IP 限流影响),拿不到再退回
 *                  Gitee Releases API v5;比较版本号,发现新版本时回调携带
 *                  zip 附件直链。解析规则见 core/CCGSLUpdateSources.h。
 *   applyUpdate()—— 下载 release zip → 解压到 <exeDir>\.update\new →
 *                   生成 apply.bat → 应用退出后由 bat 覆盖程序文件
 *                   (只覆盖发行包内文件,用户数据 CCGSL_Config.json /
 *                   ServerList / AI / 日志 / Servers / SteamServers
 *                   等不在包内,天然不动),随后自动重启。
 * 版本约定:tag_name = 主.次.补丁.轮次,如 1.0.0.64;
 * 仓库/基础地址可在配置 Other/updateRepo、Other/updateBase 覆盖
 * (updateBase 默认 https://gitee.com,便于内网/镜像测试);
 * 可选 Other/updateToken(私有仓库或需要更高 API 配额时填)。
 */
#pragma once

#include <functional>
#include <mutex>
#include <string>

#include "nlohmann/json.hpp"

namespace ccgsl {

class CCGSLUpdateService
{
public:
    static CCGSLUpdateService &instance();

    void check();
    std::string currentVersion() const;

    // 同步检查(供 MCP 只读工具使用):返回
    // {ok, has_update, latest, current, asset_url, release_name,
    //  changelog(该发行版的更新说明纯文本), changelog_version, error}。
    nlohmann::json checkSync();

    // 检查结果回调(后台线程触发):
    // hasUpdate / latest / current / assetUrl(zip 直链) / error
    void setUpdateCheckedCallback(
        std::function<void(bool, const std::string &, const std::string &,
                           const std::string &, const std::string &)> cb)
    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        m_updateCheckedCb = std::move(cb);
    }

    // 下载并应用更新(后台线程)。progress: phase("download"/"extract") /
    // percent / detail;done: ok + (成功时=暂存目录 / 失败时=错误)。
    // 成功后由调用方:launchUpdater(staging) → 请求退出进程;
    // CCGSLUpdater.exe 等待进程退出后覆盖程序文件并自动重启
    // (原生 GUI 进度窗口,不弹 CMD;用户数据不动)。
    // 更新说明在下载前写进 CCGSL/pending-changelog.json:更新重启后首启据此
    // 弹一次「本次更新内容」(见 core/CCGSLChangelog.h)。
    void applyUpdate(const std::string &version, const std::string &assetUrl,
                     std::function<void(const std::string &phase, int percent,
                                        const std::string &detail)> progress,
                     std::function<void(bool, const std::string &)> done);

    // 启动更新器(原生 GUI,无控制台),返回是否成功。
    // staging = <exeDir>\.update(其下 new\ 为新版文件)。
    static bool launchUpdater(const std::string &staging);

    // 应用启动时调用:清理上次更新残留的暂存目录(.update)。
    static void cleanupStaging();

    // 是否有服务器正在运行(更新前必须全部停止,否则退出会连带杀服)。
    bool anyServerRunning() const;

private:
    CCGSLUpdateService() = default;

    void emitUpdateChecked(bool hasUpdate, const std::string &latest, const std::string &current,
                           const std::string &url, const std::string &error) {
        std::function<void(bool, const std::string &, const std::string &,
                           const std::string &, const std::string &)> callback;
        {
            std::lock_guard<std::mutex> lock(m_callbackMutex);
            callback = m_updateCheckedCb;
        }
        if (callback) callback(hasUpdate, latest, current, url, error);
    }

    // 检查结果里的更新说明:applyUpdate 落盘时要用,但界面回调只关心版本号,
    // 因此随检查结果缓存在服务内部(检查与更新之间不会重新发起请求)。
    void rememberChangelog(const std::string &version, const std::string &text);
    std::string changelogFor(const std::string &version) const;

    std::mutex m_callbackMutex;
    std::function<void(bool, const std::string &, const std::string &,
                       const std::string &, const std::string &)> m_updateCheckedCb;

    mutable std::mutex m_changelogMutex;
    std::string m_changelogVersion;
    std::string m_changelogText;
};

} // namespace ccgsl
