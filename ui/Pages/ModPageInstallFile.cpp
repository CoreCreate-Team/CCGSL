#include "pch.h"
#include "ModPage.xaml.h"
#if __has_include("ModPage.g.cpp")
#include "ModPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLCurseForgeKey.h"
#include "core/CCGSLDownloadApi.h"
#include "core/CCGSLDownloadTask.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLIconCache.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLZipUtils.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
#include "ui/Pages/ModPageVersionDetect.h"

#include "nlohmann/json.hpp"

#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <regex>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "ModPageDetail.h"
#include "ModPageDetailDialogs.h"

    void ModPage::startPlatformResolve(
        const ProjectInfo& project, const std::string& mc, const std::string& loader,
        int cfLoader, bool mcimAccel, const std::string& cacheKey,
        const winrt::weak_ref<winrt::CCGSL::implementation::ModPage>& weak,
        const std::function<void(const std::string&, const std::string&)>& beginDownload,
        const std::function<void(const std::string&)>& fail,
        const std::function<void()>& incompatible)
    {
        if (project.source == ccgsl::kModSourceModrinth) {
            const std::string base = mcimAccel ? mcimModrinthBase() : std::string("https://api.modrinth.com");
            std::string u = base + "/v2/project/" + urlEncode(project.id) + "/version?";
            if (!loader.empty()) {
                u += "loaders=%5B%22" + loader + "%22%5D&";
            }
            if (!mc.empty()) {
                u += "game_versions=%5B%22" + urlEncode(mc) + "%22%5D&";
            }
            ccgsl::CCGSLDownloadApi::instance().fetchJson(ccgsl::utf8ToWide(u), [beginDownload, fail, incompatible, cacheKey, weak](const json& v) {
                if (hasError(v)) {
                    // MCIM 镜像对「无匹配版本」的查询返回 404:等同空列表,
                    // 走不兼容提示而不是网络错误。
                    const std::string err = v["__error"].get<std::string>();
                    if (err.find("404") != std::string::npos) {
                        incompatible();
                    } else {
                        fail(err);
                    }
                    return;
                }
                std::string url, fileName;
                const bool emptyList = !(v.is_array() && !v.empty());
                if (v.is_array() && !v.empty()) {
                    const json& files = v[0].contains("files") ? v[0]["files"] : json::array();
                    const json* best = nullptr;
                    if (files.is_array()) {
                        for (const auto& f : files) {
                            if (!f.is_object()) continue;
                            if (best == nullptr) best = &f;
                            if (f.contains("primary") && f["primary"].is_boolean()
                                && f["primary"].get<bool>()) {
                                best = &f;
                                break;
                            }
                        }
                    }
                    if (best) {
                        url = ccgsl::jget(*best, "url", std::string());
                        fileName = ccgsl::jget(*best, "filename", std::string());
                    }
                }
                if (url.empty()) {
                    // 空列表 = 没有匹配该加载器 / 游戏版本的构建 → 不兼容提示。
                    if (emptyList) {
                        incompatible();
                    } else {
                        fail("该资源没有适配此加载器 / 游戏版本的文件");
                    }
                    return;
                }
                // 缓存解析结果(官方 URL 原样缓存,下载时再按开关决定镜像)。
                if (const auto strong = weak.get()) {
                    strong->m_resolveCache[cacheKey] = { url, fileName };
                }
                beginDownload(url, fileName);
            });
        } else if (project.source == ccgsl::kModSourceHangar) {
            // 智能安装:按检测到的游戏版本过滤(platformVersion),拿到
            // 该服务器版本可用的发布列表。
            std::string uStr = "https://hangar.papermc.io/api/v1/projects/" + urlEncode(project.slug)
                               + "/versions?limit=10&offset=0&platform=PAPER";
            if (!mc.empty()) {
                uStr += "&platformVersion=" + urlEncode(mc);
            }
            const std::wstring u = ccgsl::utf8ToWide(uStr);
            ccgsl::CCGSLDownloadApi::instance().fetchJson(
                u, [beginDownload, fail, incompatible, slug = project.slug](const json& v) {
                if (hasError(v)) { fail(v["__error"].get<std::string>()); return; }
                std::string url, fileName;
                const bool emptyList = !(v.contains("result") && v["result"].is_array()
                                         && !v["result"].empty());
                if (v.contains("result") && v["result"].is_array()) {
                    for (const auto& ver : v["result"]) {
                        if (!ver.is_object()) continue;
                        const std::string verName = ccgsl::jget(ver, "name", std::string());
                        if (verName.empty()) continue;
                        const json& dl = ver.contains("downloads") && ver["downloads"].is_object()
                                              ? ver["downloads"] : json::object();
                        const json& paper = dl.contains("PAPER") && dl["PAPER"].is_object()
                                                ? dl["PAPER"] : json::object();
                        // 优先直链;其次是 Hangar 托管文件端点;外部托管(Modrinth 等)跳过。
                        const std::string direct = ccgsl::jget(paper, "downloadUrl", std::string());
                        if (!direct.empty()) {
                            url = direct;
                            fileName = slug + "-" + verName + ".jar";
                            break;
                        }
                        if (paper.contains("fileInfo") && !paper["fileInfo"].is_null()) {
                            url = "https://hangar.papermc.io/api/v1/projects/" + slug
                                  + "/versions/" + urlEncode(verName) + "/PAPER/download";
                            fileName = slug + "-" + verName + ".jar";
                            break;
                        }
                    }
                }
                if (url.empty()) {
                    // 空列表 = 没有匹配该游戏版本的发布 → 不兼容提示。
                    if (emptyList) {
                        incompatible();
                    } else {
                        fail("该资源没有 Hangar 托管的可下载文件(可能是外部托管)");
                    }
                    return;
                }
                beginDownload(url, fileName);
            });
        } else {
            const bool mcim = mcimOn(McimToggle());
            const std::string base = mcim ? mcimCfBase() : std::string("https://api.curseforge.com");
            std::string u = base + "/v1/mods/" + project.id + "/files?pageSize=10";
            if (!mc.empty()) u += "&gameVersion=" + urlEncode(mc);
            if (cfLoader > 0) u += "&modLoaderType=" + std::to_string(cfLoader);
            const std::string key = ccgsl::curseForgeApiKey();
            ccgsl::CCGSLDownloadApi::instance().fetchJsonHeaders(
                ccgsl::utf8ToWide(u), { { L"x-api-key", ccgsl::utf8ToWide(key) } },
                [beginDownload, fail, incompatible](const json& v) {
                    if (hasError(v)) {
                        const std::string err = v["__error"].get<std::string>();
                        if (err.find("404") != std::string::npos) {
                            incompatible(); // 镜像对空结果返回 404,等同无匹配文件
                        } else {
                            fail(err);
                        }
                        return;
                    }
                    std::string url, fileName;
                    const bool emptyList = !(v.contains("data") && v["data"].is_array()
                                             && !v["data"].empty());
                    if (v.contains("data") && v["data"].is_array()) {
                        for (const auto& f : v["data"]) {
                            if (!f.is_object()) continue;
                            url = ccgsl::jget(f, "downloadUrl", std::string());
                            if (!url.empty()) {
                                fileName = ccgsl::jget(f, "fileName", std::string());
                                break;
                            }
                        }
                    }
                    if (url.empty()) {
                        // 空列表 = 没有匹配该游戏版本 / 加载器的文件 → 不兼容提示。
                        if (emptyList) {
                            incompatible();
                        } else {
                            fail("该资源没有可下载的文件");
                        }
                        return;
                    }
                    beginDownload(url, fileName);
                });
        }
    }

    void ModPage::StartDownloadFile(const std::string& url, const std::string& fileName,
                                    const std::wstring& dirW, const std::string& title)
    {
        if (url.empty()) {
            ShowResult(L"该资源没有可用的下载文件。");
            return;
        }
        std::wstring pathError;
        const auto file = ccgsl::ui::prepareModInstallFile(std::filesystem::path(dirW), fileName, pathError);
        if (file.empty()) {
            ShowResult(pathError);
            return;
        }
        const std::wstring destW = file.wstring();

        auto& task = ccgsl::CCGSLDownloadTask::instance();
        // 保存其他页面(下载中心)的回调,结束后还原,避免互踩。
        const auto savedProgress = task.progressCallback();
        const auto savedFinished = task.finishedCallback();

        auto started = std::make_shared<std::atomic<bool>>(false);
        const ContentDialog dialog = buildDownloadProgressDialog(fileName, destW, started);

        const auto weak = get_weak();
        task.setFinishedCallback([weak, savedProgress, savedFinished, destW, fileName, dialog](bool ok, const std::string& err) {
            ccgsl::AppBus::instance().dispatch([weak, savedProgress, savedFinished, ok, err, destW, fileName, dialog]() {
                finishSingleFileDownload(weak, dialog, savedProgress, savedFinished, ok, err, destW, fileName);
            });
        });

        ccgsl::ui::showDialogTotal(dialog);
        started->store(true);
        runSingleFileDownload(url, destW);
    }

    ContentDialog ModPage::buildDownloadProgressDialog(
        const std::string& fileName, const std::wstring& destW,
        const std::shared_ptr<std::atomic<bool>>& started)
    {
        // 进度弹窗(查看用;关闭不取消下载)。
        ContentDialog dialog;
        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(hstring(ccgsl::trs(L"下载中 - ") + ccgsl::utf8ToWide(fileName))));
        dialog.CloseButtonText(ccgsl::tr(L"后台运行"));
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        StackPanel panel;
        panel.Spacing(8);
        panel.MinWidth(440);

        ProgressBar bar;
        bar.Minimum(0);
        bar.Maximum(100);
        bar.IsIndeterminate(true);
        panel.Children().Append(bar);

        TextBlock status;
        status.Text(ccgsl::tr(L"正在解析下载链接…"));
        status.Opacity(0.7);
        status.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(status);

        TextBlock target;
        target.Text(hstring(ccgsl::trs(L"目标:") + destW));
        target.Opacity(0.6);
        target.FontSize(11);
        target.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(target);

        // 取消下载:立即停止任务并删除已下载的 .part 临时文件(任务层
        // 保证;后台运行模式下也可随时从本弹窗取消)。
        Button cancelBtn;
        cancelBtn.Content(box_value(ccgsl::tr(L"取消下载")));
        cancelBtn.HorizontalAlignment(HorizontalAlignment::Left);
        cancelBtn.Click([cancelBtn](auto&&, auto&&) {
            try {
                cancelBtn.IsEnabled(false);
            } catch (...) {
            }
            try {
                ccgsl::CCGSLDownloadTask::instance().cancel();
            } catch (...) {
            }
        });
        panel.Children().Append(cancelBtn);

        dialog.Content(panel);

        auto timer = dialog.DispatcherQueue().CreateTimer();
        timer.Interval(std::chrono::milliseconds(200));
        timer.IsRepeating(true);
        auto lastSample = std::make_shared<std::pair<int64_t, ULONGLONG>>(0, 0);
        timer.Tick([timer, bar, status, started, dialog, lastSample](auto&&, auto&&) {
            try {
                auto& t = ccgsl::CCGSLDownloadTask::instance();
                if (t.isDownloading()) {
                    const int64_t recv = t.receivedBytes();
                    const ULONGLONG now = GetTickCount64();
                    double speed = 0.0;
                    if (lastSample->first > 0 && now > lastSample->second) {
                        speed = static_cast<double>(recv - lastSample->first) * 1000.0
                                / static_cast<double>(now - lastSample->second)
                                / (1024.0 * 1024.0);
                    }
                    lastSample->first = recv;
                    lastSample->second = now;
                    std::wstring speedText;
                    if (speed >= 0.05) {
                        speedText = L" · " + std::to_wstring(speed).substr(0, 4) + L" MB/s";
                    }
                    if (t.totalBytes() > 0) {
                        bar.IsIndeterminate(false);
                        bar.Value(t.progress() * 100.0);
                        status.Text(hstring(
                            L"已下载 " + std::to_wstring(recv / 1024 / 1024)
                            + L" / " + std::to_wstring(t.totalBytes() / 1024 / 1024) + L" MB"
                            + speedText));
                    } else {
                        status.Text(hstring(
                            L"已下载 " + std::to_wstring(recv / 1024 / 1024) + L" MB" + speedText));
                    }
                } else if (started->load()) {
                    timer.Stop();
                    try { dialog.Hide(); } catch (...) {}
                }
            } catch (...) {
            }
        });
        timer.Start();
        dialog.Closed([timer](ContentDialog const&, ContentDialogClosedEventArgs const&) {
            try { timer.Stop(); } catch (...) {}
        });
        return dialog;
    }

    void ModPage::finishSingleFileDownload(
        const winrt::weak_ref<winrt::CCGSL::implementation::ModPage>& weak,
        const ContentDialog& dialog,
        const ccgsl::CCGSLDownloadTask::ProgressCallback& savedProgress,
        const ccgsl::CCGSLDownloadTask::FinishedCallback& savedFinished,
        bool ok, const std::string& err,
        const std::wstring& destW, const std::string& fileName)
    {
        auto& t = ccgsl::CCGSLDownloadTask::instance();
        t.setProgressCallback(savedProgress);
        t.setFinishedCallback(savedFinished);
        try { dialog.Hide(); } catch (...) {}
        const std::wstring msg = ok
            ? (L"下载完成:" + ccgsl::utf8ToWide(fileName) + L"\n已保存到 " + destW)
            : (err == ccgsl::kDownloadCancelledError // F-452:取消文案的单一来源
                   ? (L"已取消下载:" + ccgsl::utf8ToWide(fileName))
                   : (L"下载失败:" + ccgsl::utf8ToWide(fileName) + L"\n" + ccgsl::utf8ToWide(err)));
        // 进度弹窗拆解后的下一个队列周期再弹结果,避免同 XamlRoot 冲突。
        ccgsl::AppBus::instance().dispatch([weak, msg]() {
            if (const auto strong = weak.get()) {
                strong->ShowResult(msg);
            } else {
                ccgsl::AppBus::instance().showGlobalDialog(L"提示", msg);
            }
        });
    }

    void ModPage::runSingleFileDownload(const std::string& url, const std::wstring& destW)
    {
        auto& task = ccgsl::CCGSLDownloadTask::instance();
        // 加速开关开启且当前为官方 CDN 时,主源失败自动回退 MCIM 镜像
        // (cdn.modrinth.com / edge.forgecdn.net → mod.mcimirror.top)。
        std::string fallback;
        if (mcimOn(McimToggle()) && url.find("mcimirror.top") == std::string::npos) {
            fallback = mirrorFileUrl(url);
        }
        task.start(url, ccgsl::wideToUtf8(destW.c_str()), 0, fallback);
    }

}
