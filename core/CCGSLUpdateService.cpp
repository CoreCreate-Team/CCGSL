#include "pch.h"
#include "CCGSLUpdateService.h"

#include "CCGSLCommon.h"
#include "CCGSLChangelog.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerProcess.h"
#include "CCGSLSyncHttp.h"
#include "CCGSLThreading.h"
#include "CCGSLUpdateSources.h"
#include "CCGSLUpdateStaging.h"
#include "CCGSLVersion.h"
#include "CCGSLVersionGenerated.h"
#include "CCGSLZipUtils.h"
#include "../updater/UpdateTrust.h"

#include <algorithm>
#include <filesystem>
#include <thread>
#include <vector>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Web.Http.h>

namespace ccgsl {

namespace {

// 当前版本(轮次号与交付 rNN 一致;发布新版本时 tag 用更大的轮次号)。
constexpr auto kCurrentVersion = CCGSL_VERSION_TEXT;
UpdateStaging updateStaging;

// 同步 GET:统一走 ccgsl::syncHttpRequest(CCGSLSyncHttp.h 单一实现)。
// status 可空:要写"为什么失败"时传进来(403/404/302…)。
std::string syncGet(const std::wstring& url, int timeoutSec, int* status = nullptr)
{
    return ccgsl::syncHttpRequest(L"GET", url, std::string(), L"", timeoutSec,
                                  L"CCGSL/1.0 (Updater)", status);
}

// 可执行文件所在目录(应用根目录;数据目录 CCGSL/、Servers/ 等都在其下)。
std::string exeDir()
{
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return std::string();
    }
    std::wstring path(buf, n);
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return std::string();
    }
    return wideToUtf8(path.substr(0, pos));
}

} // namespace

CCGSLUpdateService &CCGSLUpdateService::instance()
{
    static CCGSLUpdateService service;
    return service;
}

std::string CCGSLUpdateService::currentVersion() const
{
    return kCurrentVersion;
}

void CCGSLUpdateService::check()
{
    runDetached([this]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        const json r = checkSync();
        emitUpdateChecked(r.value("has_update", false),
                          r.value("latest", ""), r.value("current", ""),
                          r.value("asset_url", ""), r.value("error", ""));
    });
}

nlohmann::json CCGSLUpdateService::checkSync()
{
    const std::string repo = CCGSLConfigManager::instance().value(
        "Other", "updateRepo", "shanghai-xinchuang-and-network/ccgsl");
    const std::string base = CCGSLConfigManager::instance().value(
        "Other", "updateBase", "https://gitee.com");
    // 可选令牌:配了就在 api/v5 那条通道上带 access_token(私有仓库/高配额)。
    const std::string token = CCGSLConfigManager::instance().value(
        "Other", "updateToken", "");
    const std::string current = currentVersion();
    // 失败/无更新时也带上 changelog 两个键:调用方(MCP 工具、自测)不必
    // 为"有没有这个字段"分叉。
    const auto fail = [&](const std::string& err) {
        return json{{"ok", false}, {"has_update", false}, {"latest", ""},
                    {"current", current}, {"asset_url", ""}, {"error", err},
                    {"changelog", ""}, {"changelog_version", ""}};
    };
    const auto noUpdate = [&](const std::string& tag) {
        return json{{"ok", true}, {"has_update", false}, {"latest", tag},
                    {"current", current}, {"asset_url", ""}, {"error", ""},
                    {"changelog", ""}, {"changelog_version", ""}};
    };
    const auto updateFound = [&](const UpdateRelease& pick, const std::string& changelog) {
        rememberChangelog(pick.tag, changelog);
        CCGSL_LOG_INFO("update: found " + pick.tag + " ("
                       + (pick.name.empty() ? std::string("-") : pick.name) + ")"
                       + (changelog.empty() ? ", 无更新说明"
                                            : ", 更新说明 " + std::to_string(changelog.size()) + " 字节"));
        return json{{"ok", true}, {"has_update", true}, {"latest", pick.tag},
                    {"current", current}, {"asset_url", pick.assetUrl},
                    {"error", ""}, {"release_name", pick.name},
                    {"changelog", changelog}, {"changelog_version", pick.tag}};
    };
    // 诊断文案:两个来源各自的失败原因,最后拼进 error。
    std::string softErr;  // 有回应、但没得用(仓库没版本 / 没有 zip 附件)
    std::string hardErr;  // 压根取不到数据(HTTP 非 2xx / 超时 / 解析失败)
    const auto noteHard = [&](const std::string& s) {
        if (!hardErr.empty()) {
            hardErr += " / ";
        }
        hardErr += s;
    };
    const auto noteSoft = [&](const std::string& s) {
        if (softErr.empty()) {
            softErr = s;
        }
    };

    try {
        // ---- 来源 1:仓库网页自带的 releases.json(缺省走这条) ----
        // 不需要令牌,也不受 api/v5 每 IP 限流影响:2026-09-20 实测,在 api/v5
        // 第一次请求就 403 的两个出口 IP 上,它连续 5 次都是 HTTP 200;
        // 一次请求就带齐 tag / zip 直链(cli_download_url)/ 更新说明(description)。
        {
            int status = 0;
            const std::string url = base + "/" + repo + "/releases.json";
            const std::string body = syncGet(utf8ToWide(url), 25, &status);
            if (body.empty()) {
                noteHard("网页 JSON HTTP " + std::to_string(status));
            } else {
                try {
                    const json doc = json::parse(body);
                    UpdateRelease pick;
                    std::string why;
                    if (pickLatestFromWebJson(doc, base, pick, why)) {
                        if (compareVersion(pick.tag, current) <= 0) {
                            return noUpdate(pick.tag);
                        }
                        return updateFound(
                            pick, changelogFromReleaseJson(json{{"body", pick.body}}));
                    }
                    noteSoft(why);
                } catch (const std::exception& e) {
                    // 解析的是**远端响应体**(releases.json):不许把 what() 里的
                    // `last read: '…'` 原文拼进给用户的文案,只保留位置。
                    noteHard(std::string("网页 JSON 解析失败: ") + jsonParseErrorSummary(e));
                }
            }
        }

        // ---- 来源 2:api/v5(有令牌时带上;无令牌时通常被限流成 403) ----
        {
            std::string listUrl = base + "/api/v5/repos/" + repo
                                  + "/releases?per_page=100&page=1";
            if (!token.empty()) {
                listUrl += "&access_token=" + token;
            }
            int status = 0;
            const std::string body = syncGet(utf8ToWide(listUrl), 25, &status);
            if (body.empty()) {
                noteHard("API v5 HTTP " + std::to_string(status));
            } else {
                std::string bestTag;
                std::string bestId;
                std::string bestName;
                try {
                    const json list = json::parse(body);
                    if (!list.is_array() || list.empty()) {
                        noteSoft("仓库还没有发布任何版本");
                    } else {
                        for (const auto& r : list) {
                            const std::string tag = jsonString(r, "tag_name");
                            if (tag.empty()
                                || !bestTag.empty() && compareVersion(tag, bestTag) <= 0) {
                                continue;
                            }
                            bestTag = tag;
                            bestId = std::to_string(
                                static_cast<long long>(r.value("id", 0)));
                            bestName = jsonString(r, "name");
                        }
                        if (bestTag.empty()) {
                            noteSoft("发行版列表缺少版本号");
                        } else if (compareVersion(bestTag, current) <= 0) {
                            return noUpdate(bestTag);
                        }
                    }
                } catch (const std::exception& e) {
                    // 同上:api/v5 列表也是远端响应体,只保留位置。
                    noteHard(std::string("API v5 列表解析失败: ") + jsonParseErrorSummary(e));
                }
                // 只有"确实有更新"才再发一次详情请求(限流配额要省着用)。
                if (!bestId.empty() && compareVersion(bestTag, current) > 0) {
                    const std::string detailUrl = base + "/api/v5/repos/" + repo
                                                  + "/releases/" + bestId
                                                  + (token.empty()
                                                         ? std::string()
                                                         : "?access_token=" + token);
                    int detailStatus = 0;
                    const std::string detail = syncGet(utf8ToWide(detailUrl), 25, &detailStatus);
                    if (detail.empty()) {
                        noteHard("API v5 详情 HTTP " + std::to_string(detailStatus));
                    } else {
                        try {
                            const json d = json::parse(detail);
                            UpdateRelease pick;
                            pick.tag = bestTag;
                            pick.name = bestName;
                            if (d.is_object()) {
                                const auto assets = d.value("assets", json::array());
                                for (const auto& a : assets) {
                                    const std::string name = jsonString(a, "name");
                                    const std::string url = jsonString(a, "browser_download_url");
                                    if (!url.empty()
                                        && toLower(name).find(".zip") != std::string::npos) {
                                        pick.assetUrl = url;
                                        break;
                                    }
                                }
                            }
                            if (pick.assetUrl.empty()) {
                                noteSoft("发行版 " + bestTag + " 没有可用的 zip 附件");
                            } else {
                                return updateFound(pick, changelogFromReleaseJson(d));
                            }
                        } catch (const std::exception& e) {
                            // 同上:api/v5 详情也是远端响应体,只保留位置。
                            noteHard(std::string("API v5 详情解析失败: ") + jsonParseErrorSummary(e));
                        }
                    }
                }
            }
        }
    } catch (const std::exception &e) {
        noteHard(std::string("未预期异常: ") + e.what());
    } catch (...) {
        noteHard("未预期异常(未知)");
    }

    // 两个来源都没给出可用结果:优先报"有回应但没得用"的那条(更具体),
    // 否则报"取不到数据"+每个来源的状态码(限流 403 与断网从此可区分)。
    if (!softErr.empty()) {
        return fail(softErr);
    }
    if (!hardErr.empty()) {
        return fail("检查更新失败:取不到发行版列表(" + hardErr + "),请检查网络或仓库设置");
    }
    return fail("检查更新失败:没有可用的更新来源");
}

void CCGSLUpdateService::rememberChangelog(const std::string &version, const std::string &text)
{
    try {
        std::lock_guard<std::mutex> lock(m_changelogMutex);
        m_changelogVersion = version;
        m_changelogText = text;
    } catch (...) {
    }
}

std::string CCGSLUpdateService::changelogFor(const std::string &version) const
{
    try {
        std::lock_guard<std::mutex> lock(m_changelogMutex);
        if (m_changelogVersion != version) {
            return std::string();
        }
        return m_changelogText;
    } catch (...) {
        return std::string();
    }
}

void CCGSLUpdateService::applyUpdate(
    const std::string &version, const std::string &assetUrl,
    std::function<void(const std::string &phase, int percent, const std::string &detail)> progress,
    std::function<void(bool, const std::string &)> done)
{
    runDetached([this, version, assetUrl, progress = std::move(progress), done = std::move(done)]() {
        if (!updateStaging.tryBegin()) {
            if (done) done(false, "已有更新正在进行，请稍候");
            return;
        }
        const auto report = [&](const std::string& phase, int pct, const std::string& detail) {
            if (progress) {
                progress(phase, pct, detail);
            }
        };
        std::string staging;
        const char* failurePhase = "更新失败";
        const auto prepare = [&]() -> std::string {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            CCGSL_LOG_INFO("update: apply worker start");
            // 更新器会重启进程，所以需在下载前落盘。失败时版本不匹配，不会弹出旧说明。
            try {
                const std::string text = changelogFor(version);
                if (text.empty()) {
                    CCGSL_LOG_INFO("update: 没有可用的更新说明(" + version + "),跳过待展示文件");
                } else {
                    writePendingChangelog(version, text);
                }
            } catch (...) {
            }
            const std::string root = exeDir();
            CCGSL_LOG_INFO("update: exeDir=" + root);
            if (root.empty()) {
                return "无法确定应用目录";
            }
            const std::string stagingPath = root + "\\.update";
            // 清理上次残留(上次更新失败留下的半成品)。
            if (!removePath(stagingPath)) {
                return "无法清理上次更新的临时文件，请稍后重试";
            }
            staging = stagingPath;
            const std::string newDir = staging + "\\new";
            const std::string zipPath = staging + "\\update.zip";
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(utf8ToWide(newDir)), ec);
            if (ec) {
                return "无法创建更新临时目录，请检查安装目录是否可写";
            }

            // 1) 下载更新包。
            report("download", 0, "正在下载更新包…");
            HttpFileSpec spec;
            spec.url = assetUrl;
            spec.target = zipPath;
            spec.displayName = "CCGSL 更新包";
            spec.retries = 3;
            spec.slowStartSeconds = 30;
            spec.slowStartBytes = 64 * 1024;
            spec.progress = [&](int64_t received, int64_t total) {
                int pct = 0;
                if (total > 0) {
                    pct = static_cast<int>(received * 100 / total);
                }
                report("download", pct, "正在下载更新包… " + std::to_string(received / 1024 / 1024)
                                        + " / " + (total > 0 ? std::to_string(total / 1024 / 1024) : "?")
                                        + " MB");
            };
            std::string err;
            if (!httpDownloadFile(spec, &err)) {
                failurePhase = "下载失败";
                return "下载更新包失败: " + err;
            }
            if (fileSize(zipPath) < 1024 * 1024) {
                failurePhase = "更新包不完整";
                return "更新包不完整,请稍后重试";
            }

            // 2) 解压到暂存目录。
            report("extract", 100, "正在解压更新包…");
            const ZipExtractResult zr = extractZip(zipPath, newDir);
            if (!zr.ok) {
                failurePhase = "解压失败";
                return "解压更新包失败: " + zr.error;
            }
            if (!fileExists(newDir + "\\CCGSL.exe")) {
                failurePhase = "更新包内容异常";
                return "更新包内容异常(缺少 CCGSL.exe)";
            }
            return {};
        };

        std::string error;
        try {
            error = prepare();
        } catch (const std::exception &e) {
            error = std::string("更新异常: ") + e.what();
        } catch (...) {
            error = "更新异常(未知错误)";
        }
        if (!error.empty()) {
            if (!staging.empty()) {
                removePath(staging);
            }
            updateStaging.failed();
            report("error", 0, failurePhase);
            if (done) done(false, error);
            return;
        }
        // 保留对暂存目录的占用，直到调用方启动更新器并退出主进程。
        CCGSL_LOG_INFO("update: package staged for " + version);
        report("done", 100, "更新已就绪");
        if (done) done(true, staging);
    });
}

bool CCGSLUpdateService::launchUpdater(const std::string &staging)
{
    try {
        const std::string root = exeDir();
        if (root.empty()) {
            CCGSL_LOG_ERROR("update: exeDir empty");
            return false;
        }
        const std::wstring rootW = utf8ToWide(root);
        const std::wstring stagingW = utf8ToWide(staging);
        // 首选**新包自己的**执行体(<staging>\new\CCGSLApply.exe):
        // 它从新包目录启动,加载的是新包自带的 WinUI 运行时,因此安装目录里的
        // Microsoft.ui.xaml.dll / *.pri 对它零占用 —— 这是"更新不再装出混合安装"
        // 的前提。安装目录里的旧更新器只作为老包的兜底。
        const std::string stagedApply = staging + "\\new\\CCGSLApply.exe";
        const std::string installedUpdater = root + "\\CCGSLUpdater.exe";
        const std::string exe = fileExists(stagedApply) ? stagedApply : installedUpdater;
        if (!fileExists(exe)) {
            CCGSL_LOG_ERROR("update: 找不到更新执行体(" + stagedApply + " / " + installedUpdater + ")");
            return false;
        }
        ccgsl_update::UpdateTrustLease trustedPayload;
        ccgsl_update::UpdateTrustFailure trustFailure;
        if (!trustedPayload.validate(stagingW + L"\\new", &trustFailure)) {
            CCGSL_LOG_ERROR("update: 更新包签章校验失败: " + wideToUtf8(trustFailure.describe()));
            return false;
        }
        const std::wstring exeW = utf8ToWide(exe);
        std::wstring cmdline = L"\"";
        cmdline += exeW;
        cmdline += L"\" \"";
        cmdline += stagingW;
        cmdline += L"\" \"";
        cmdline += rootW;
        cmdline += L"\" ";
        cmdline += std::to_wstring(static_cast<unsigned long>(GetCurrentProcessId()));
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> buf(cmdline.begin(), cmdline.end());
        buf.push_back(L'\0');
        const BOOL ok = CreateProcessW(exeW.c_str(), buf.data(), nullptr, nullptr, FALSE,
                                       CREATE_NO_WINDOW, nullptr, rootW.c_str(), &si, &pi);
        if (!ok) {
            return false;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CCGSL_LOG_INFO("update: 更新执行体已启动: " + exe);
        return true;
    } catch (...) {
        return false;
    }
}

void CCGSLUpdateService::cleanupStaging()
{
    // 上次更新后残留的暂存目录。延迟 6 秒开始,并重试若干次:执行体是从
    // <root>\.update\new\ 启动的(它自己就在这个目录里),程序刚起来时它可能还没
    // 退完,一次性删除必然失败。
    runDetached([]() {
        std::this_thread::sleep_for(std::chrono::seconds(6));
        const std::string root = exeDir();
        if (root.empty()) {
            return;
        }
        const std::string staging = root + "\\.update";
        for (int i = 0; i < 10; ++i) {
            if (updateStaging.finishPreviousUpdateCleanup([&]() {
                    removePath(staging);
                    return !fileExists(staging);
                })) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::seconds(3));
        }
        CCGSL_LOG_INFO("update: 暂存目录仍被占用,留待下次启动清理: " + staging);
    });
}

bool CCGSLUpdateService::anyServerRunning() const
{
    try {
        return !CCGSLServerProcess::instance().runningServers().empty();
    } catch (...) {
        return false;
    }
}

} // namespace ccgsl
