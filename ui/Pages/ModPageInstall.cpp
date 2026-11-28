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
#include "ui/Pages/ModPageVersionDetect.h"   // F-505:版本探测的唯一定义(文件作用域)
#include "ui/DialogUtils.h"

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

    void ModPage::OpenInstallOptions(const ProjectInfo& project, const std::string& serverName,
                                     bool startCustom)
    {
        const auto target = ccgsl::ui::resolveModInstallTarget(serverName);
        if (!target.error.empty()) {
            ShowResult(target.error);
            return;
        }

        const std::string mcDetected = ccgsl::ui::mcVersionForServer(target.root, target.coreName);
        const std::string loaderDetected = modrinthLoaderFor(target.type, target.coreName);
        const int cfDetected = cfLoaderFor(target.type);
        const bool mcim = mcimOn(McimToggle());

        ContentDialog dialog;

        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(H(ccgsl::wideToUtf8(ccgsl::trs(L"安装「")) + project.title + ccgsl::wideToUtf8(ccgsl::trs(L"」到 ")) + serverName)));
        dialog.PrimaryButtonText(ccgsl::tr(L"开始安装"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Primary);
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        auto st = std::make_shared<InstallDialogState>();
        st->loaderValues = std::make_shared<std::vector<ccgsl::ui::LoaderOption>>();
        st->verKeys = std::make_shared<std::vector<std::string>>();
        st->loadedKey = std::make_shared<std::string>();
        const StackPanel panel = buildInstallDialogContent(project, startCustom, loaderDetected,
                                                           cfDetected, mcDetected, st);
        const auto weak = get_weak();
        startGameVersionLoad(weak, project, mcim, st, mcDetected);
        const auto reloadVersions = makeVersionReloader(weak, project, mcim, st);
        st->gvBox.SelectionChanged([reloadVersions](IInspectable const&,
                                                    SelectionChangedEventArgs const&) {
            reloadVersions(false);
        });
        st->loaderBox.SelectionChanged([reloadVersions](IInspectable const&,
                                                        SelectionChangedEventArgs const&) {
            reloadVersions(false);
        });
        dialog.Content(panel);

        // 开始安装:自定义模式下校验选择完整性,不满足则阻止关闭。
        dialog.PrimaryButtonClick(
            [st](ContentDialog const&, ContentDialogButtonClickEventArgs const& args) {
                if (st->modeBox.SelectedIndex() != 1) {
                    return; // 智能模式:直接放行
                }
                if (st->verBox.SelectedIndex() < 0 || st->verKeys->empty()) {
                    args.Cancel(true);
                    try {
                        st->rvHint.Text(ccgsl::tr(L"该组合没有可用发布版本,请更换游戏版本或加载器。"));
                    } catch (...) {
                    }
                }
            });

        const auto onConfirm = [weak, project, serverName, st](ContentDialog const&,
                                                               ContentDialogClosedEventArgs const& args) {
            if (args.Result() != ContentDialogResult::Primary) return;
            const bool customMode = st->modeBox.SelectedIndex() == 1;
            std::string mc, versionKey;
            ccgsl::ui::LoaderOption loader; // F-511:带词表的加载器选择
            if (customMode) {
                try {
                    std::wstring gvWide(winrt::unbox_value<hstring>(st->gvBox.SelectedItem()));
                    std::string gvText = ccgsl::wideToUtf8(gvWide);
                    const std::string suf = "\x20(检测到)";
                    const size_t p = gvText.find(suf);
                    if (p != std::string::npos) gvText = gvText.substr(0, p);
                    mc = gvText;
                } catch (...) {
                }
                try {
                    const int li = st->loaderBox.SelectedIndex();
                    if (li >= 0 && li < static_cast<int>(st->loaderValues->size())) {
                        loader = (*st->loaderValues)[li];
                    }
                } catch (...) {
                }
                try {
                    const int vi = st->verBox.SelectedIndex();
                    if (vi >= 0 && vi < static_cast<int>(st->verKeys->size())) {
                        versionKey = (*st->verKeys)[vi];
                    }
                } catch (...) {
                }
            }
            if (const auto strong = weak.get()) {
                strong->StartDownload({ project, serverName, mc, loader, versionKey });
            }
        };
        dialog.Closed(onConfirm);
        ccgsl::ui::showDialogTotal(dialog);
    }

    void ModPage::ShowIncompatibleDialog(const ProjectInfo& project, const std::string& serverName,
                                         const std::string& mc, const std::string& loader)
    {
        try {
            ContentDialog dlg;
            ccgsl::ui::applyDialogTheme(dlg);
            dlg.Title(box_value(ccgsl::tr(L"该资源不兼容")));
            std::wstring content = L"该资源不兼容您所选择的服务器。\n\n";
            content += L"资源:「" + ccgsl::utf8ToWide(project.title) + L"」\n";
            content += L"服务器:" + ccgsl::utf8ToWide(serverName) + L"\n";
            if (!mc.empty()) {
                content += L"游戏版本:" + ccgsl::utf8ToWide(mc) + L"(自动检测)\n";
            }
            if (!loader.empty()) {
                content += L"加载器:" + ccgsl::utf8ToWide(loader) + L"\n";
            }
            content += L"\n未找到同时适配该游戏版本与加载器的发布版本。"
                       L"可改用「自定义安装」手动选择其他版本组合,或更换服务器后重试。";
            dlg.Content(box_value(hstring(content)));
            dlg.PrimaryButtonText(ccgsl::tr(L"改用自定义安装"));
            dlg.CloseButtonText(ccgsl::tr(L"知道了"));
            dlg.DefaultButton(ContentDialogButton::Close);
            dlg.XamlRoot(XamlRoot());
            ccgsl::ui::applyDialogTheme(dlg);
            const auto weak = get_weak();
            dlg.PrimaryButtonClick([weak, project, serverName](ContentDialog const&,
                                                               ContentDialogButtonClickEventArgs const&) {
                // 等本弹窗完全关闭后再打开安装选项(同一 XamlRoot 不能
                // 同时显示两个 ContentDialog)。
                ccgsl::AppBus::instance().dispatch([weak, project, serverName]() {
                    if (const auto strong = weak.get()) {
                        strong->OpenInstallOptions(project, serverName, true);
                    }
                });
            });
            ccgsl::ui::showDialogTotal(dlg);
        } catch (...) {
            // 弹不出提示时走全局对话框兜底。
            ccgsl::AppBus::instance().showGlobalDialog(L"该资源不兼容",
                                                       L"该资源不兼容您所选择的服务器。");
        }
    }

    void ModPage::StartDownload(const ModDownloadSpec& spec)
    {
        const ProjectInfo& project = spec.project;
        const std::string& serverName = spec.serverName;
        const std::string& customMc = spec.customMc;
        const ccgsl::ui::LoaderOption& customLoader = spec.customLoader;
        auto& manager = ccgsl::CCGSLServerManager::instance();
        const auto owner = manager.serverInstanceToken(serverName);
        if (!owner) {
            ShowResult(L"服务器正忙或已变更，请重新选择后重试。");
            return;
        }
        const auto target = ccgsl::ui::resolveModInstallTarget(serverName);
        if (!target.error.empty()) {
            ShowResult(target.error);
            return;
        }

        const std::string mc = customMc.empty() ? ccgsl::ui::mcVersionForServer(target.root, target.coreName) : customMc;
        // 平台原样值:modrinth 分支用它当 loaders=[…],hangar 分支用它当 platform=。
        const std::string loader = customLoader.empty() ? modrinthLoaderFor(target.type, target.coreName)
                                                        : customLoader.value;
        // F-511:改前是 `std::atoi(customLoader.c_str())` —— 拿 Hangar 的 "PAPER"
        // 去 atoi 会静默得 0(查询串里少一个 modLoaderType、服务端返回空列表);
        // 现在按词表换算,词表不符一律 -1(见 LoaderOption::curseForgeLoaderType)。
        const int cfLoader = customLoader.empty() ? cfLoaderFor(target.type)
                                                  : (project.source == "curseforge"
                                                         ? customLoader.curseForgeLoaderType()
                                                         : cfLoaderFor(target.type));
        const std::string title = project.title;
        const auto weak = get_weak();

        // 公共收尾:拿到直链后在 UI 线程开下载(带进度弹窗)。
        const auto beginDownload = [weak, serverName, owner, directory = target.directory, title](
                                       const std::string& url, const std::string& fileName) {
            ccgsl::AppBus::instance().dispatch([weak, serverName, owner, directory, title, url, fileName]() {
                if (const auto strong = weak.get()) {
                    const auto current = ccgsl::ui::resolveModInstallTarget(serverName);
                    if (!current.error.empty()) {
                        strong->ShowResult(current.error);
                    } else if (current.directory != directory ||
                               !ccgsl::CCGSLServerManager::instance().serverInstanceMatches(serverName, owner)) {
                        strong->ShowResult(L"服务器已变更，请重新选择后重试。");
                    } else {
                        strong->StartDownloadFile(url, fileName, ccgsl::utf8ToWide(directory), title);
                    }
                }
            });
        };
        const auto fail = [weak, title](const std::string& err) {
            const std::wstring msg = L"「" + ccgsl::utf8ToWide(title) + L"」下载失败:" + ccgsl::utf8ToWide(err);
            ccgsl::AppBus::instance().dispatch([weak, msg]() {
                if (const auto strong = weak.get()) {
                    strong->ShowResult(msg);
                } else {
                    ccgsl::AppBus::instance().showGlobalDialog(L"提示", msg);
                }
            });
        };
        // 智能安装未找到兼容构建:弹「该资源不兼容您所选择的服务器」。
        const auto incompatible = [weak, project, serverName, mc, loader]() {
            ccgsl::AppBus::instance().dispatch([weak, project, serverName, mc, loader]() {
                if (const auto strong = weak.get()) {
                    strong->ShowIncompatibleDialog(project, serverName, mc, loader);
                } else {
                    ccgsl::AppBus::instance().showGlobalDialog(
                        L"该资源不兼容", L"该资源不兼容您所选择的服务器。");
                }
            });
        };

        if (resolveCustomVersionDownload(spec, beginDownload, fail)) {
            return;
        }

        // 解析结果缓存:同一资源+加载器+版本不重复拉取大 JSON。
        const bool mcimAccel = mcimOn(McimToggle());
        const std::string cacheKey = project.source + "|" + project.id + "|" + loader + "|" + mc;
        {
            const auto it = m_resolveCache.find(cacheKey);
            if (it != m_resolveCache.end() && !it->second.first.empty()) {
                beginDownload(it->second.first, it->second.second);
                return;
            }
        }

        startPlatformResolve(project, mc, loader, cfLoader, mcimAccel, cacheKey, weak,
                             beginDownload, fail, incompatible);
    }

    bool ModPage::resolveCustomVersionDownload(
        const ModDownloadSpec& spec,
        const std::function<void(const std::string&, const std::string&)>& beginDownload,
        const std::function<void(const std::string&)>& fail)
    {
        const ProjectInfo& project = spec.project;
        const std::string& customMc = spec.customMc;
        const ccgsl::ui::LoaderOption& customLoader = spec.customLoader;
        const std::string& customVersionKey = spec.customVersionKey;

        // 自定义安装:从已拉取的发布版本列表按所选版本号取直链。
        if (!customVersionKey.empty()) {
            // 版本列表缓存键 = 加载器的**平台原样值**(与拉列表时拼的键必须逐字一致)。
            if (m_verListKey == releaseListKey(project.source, project.id, customMc, customLoader.value)) {
                if (project.source == "modrinth" && m_verList.is_array()) {
                    for (const auto& e : m_verList) {
                        if (!e.is_object()
                            || ccgsl::jget(e, "version_number", std::string()) != customVersionKey) {
                            continue;
                        }
                        const json& files = e.contains("files") ? e["files"] : json::array();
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
                            const std::string url = ccgsl::jget(*best, "url", std::string());
                            const std::string fileName = ccgsl::jget(*best, "filename", std::string());
                            if (!url.empty()) {
                                beginDownload(url, fileName);
                                return true;
                            }
                        }
                    }
                    fail("所选版本没有可下载文件");
                    return true;
                }
                if (project.source == "curseforge" && m_verList.is_object()
                    && m_verList.contains("data") && m_verList["data"].is_array()) {
                    for (const auto& f : m_verList["data"]) {
                        if (!f.is_object()
                            || ccgsl::jget(f, "displayName", std::string()) != customVersionKey) {
                            continue;
                        }
                        const std::string url = ccgsl::jget(f, "downloadUrl", std::string());
                        const std::string fileName = ccgsl::jget(f, "fileName", std::string());
                        if (!url.empty()) {
                            beginDownload(url, fileName);
                            return true;
                        }
                    }
                    fail("所选版本没有可下载文件");
                    return true;
                }
                if (project.source == "hangar" && m_verList.is_object()
                    && m_verList.contains("result") && m_verList["result"].is_array()) {
                    for (const auto& ver : m_verList["result"]) {
                        if (!ver.is_object()
                            || ccgsl::jget(ver, "name", std::string()) != customVersionKey) {
                            continue;
                        }
                        const json& dl = ver.contains("downloads") && ver["downloads"].is_object()
                                             ? ver["downloads"] : json::object();
                        const json& paper = dl.contains("PAPER") && dl["PAPER"].is_object()
                                                ? dl["PAPER"] : json::object();
                        const std::string direct = ccgsl::jget(paper, "downloadUrl", std::string());
                        std::string url = direct;
                        std::string fileName = project.slug + "-" + customVersionKey + ".jar";
                        if (url.empty() && paper.contains("fileInfo") && !paper["fileInfo"].is_null()) {
                            url = "https://hangar.papermc.io/api/v1/projects/" + project.slug
                                  + "/versions/" + urlEncode(customVersionKey) + "/PAPER/download";
                        }
                        if (!url.empty()) {
                            beginDownload(url, fileName);
                            return true;
                        }
                    }
                    fail("所选版本没有可下载文件");
                    return true;
                }
            }
            fail("版本列表已失效,请重新选择安装选项");
            return true;
        }
        return false;
    }

}
