#include "pch.h"
#include "SteamPage.xaml.h"
#if __has_include("SteamPage.g.cpp")
#include "SteamPage.g.cpp"
#endif

#include "core/CCGSLAssetRepo.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLIconCache.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerProcess.h"
#include "core/CCGSLSteamService.h"
#include "ui/AppBus.h"
#include "ui/I18nApply.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
#include <limits>
#include <thread>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;
using namespace Microsoft::UI::Xaml::Shapes;

namespace winrt::CCGSL::implementation
{
#include "SteamPageDetail.h"

    SteamPage::SteamPage()
    {
        InitializeComponent();
        // 搜索框占位文案按当前语言设置(PlaceholderText 不参与树遍历翻译)。
        GameSearchBox().PlaceholderText(ccgsl::tr(L"搜索游戏…"));
        wireInstallCallbacks();
        wireDeployCallbacks();
        wireAppidNameCallback();
        RefreshAll();
        wireRefreshAndRepo();
    }

    void SteamPage::wireInstallCallbacks()
    {
        auto& svc = ccgsl::CCGSLSteamService::instance();
        const auto weak = get_weak();
        svc.setSteamcmdInstallProgressCallback([weak]() {
            ccgsl::AppBus::instance().dispatch([weak]() {
                if (const auto page = weak.get()) page->RenderSteamCmdStatus();
            });
        });
        svc.setSteamcmdInstalledCallback([weak](bool ok, const std::string& message) {
            ccgsl::AppBus::instance().dispatch([weak, ok, message]() {
                const auto page = weak.get();
                if (!page || ccgsl::CCGSLSteamService::instance().installing()) return;
                if (ok) {
                    page->SteamCmdInstallStatus().Text(ccgsl::tr(L"SteamCMD 安装完成"));
                } else {
                    page->SteamCmdInstallStatus().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"安装失败: ")) + message));
                    ContentDialog errDlg;
                    ccgsl::ui::applyDialogTheme(errDlg);
                    errDlg.Title(box_value(W(ccgsl::trs(L"SteamCMD 安装失败"))));
                    errDlg.Content(box_value(hstring(
                        L"SteamCMD 安装失败: " + ccgsl::utf8ToWide(message))));
                    errDlg.CloseButtonText(ccgsl::tr(L"知道了"));
                    errDlg.XamlRoot(page->XamlRoot());
                    ccgsl::ui::applyDialogTheme(errDlg);
                    ccgsl::ui::showDialogTotal(errDlg);
                }
                page->RenderSteamCmdStatus();
            });
        });
    }

    void SteamPage::wireDeployCallbacks()
    {
        auto& svc = ccgsl::CCGSLSteamService::instance();
        // Deploy callbacks (fired from background threads; marshal to UI).
        svc.setDeployLogCallback([](const std::string&) {
        });
        svc.setDeployProgressCallback([this](double percent, const std::string& text) {
            ccgsl::AppBus::instance().dispatch([this, percent, text]() {
                if (m_deployDone || !m_deployDialogOpen || !m_deployProgress) {
                    return;
                }
                if (percent >= 0.0) {
                    m_deployProgress.IsIndeterminate(false);
                    m_deployProgress.Value(percent);
                } else {
                    m_deployProgress.IsIndeterminate(true);
                }
                if (m_deployStatus) {
                    m_deployStatus.Text(H(text));
                }
            });
        });
        svc.setDeployFinishedCallback([this](const std::string& appid, bool ok, const std::string& message) {
            const bool cancelled = !ok && ccgsl::CCGSLSteamService::instance().deployCancelled();
            ccgsl::AppBus::instance().dispatch([this, appid, ok, cancelled, message]() {
                RenderDeployTerminal(ok, cancelled, message);
                if (m_deployDialogOpen && m_deployDialog) {
                    // Auto-close only on success: on failure the dialog must
                    // stay open so the error log is visible (an instant close
                    // looks like "nothing happened").
                    if (ok) {
                        m_deployDialog.Hide();
                    }
                }
                if (cancelled) {
                    // 只有部署线程确认所有写入者退出后才显示取消完成；已下载文件保留。
                    if (!m_deployDialogOpen) {
                        ContentDialog cancelDlg;
                        ccgsl::ui::applyDialogTheme(cancelDlg);
                        cancelDlg.Title(box_value(W(ccgsl::trs(L"已取消部署"))));
                        const auto cleanupError = ccgsl::CCGSLSteamService::instance()
                            .deployCancellationCleanupError();
                        cancelDlg.Content(box_value(cleanupError.empty()
                            ? hstring(L"已取消，已下载文件已保留。")
                            : H("下载已取消，文件已保留。" + cleanupError)));
                        cancelDlg.CloseButtonText(ccgsl::tr(L"知道了"));
                        cancelDlg.XamlRoot(XamlRoot());
                        ccgsl::ui::applyDialogTheme(cancelDlg);
                        ccgsl::ui::showDialogTotal(cancelDlg);
                    }
                } else if (!ok && !m_deployDialogOpen) {
                    // 弹窗提示失败原因(部署对话框已关闭时;否则错误就在对话框里)。
                    ContentDialog errDlg;
                    ccgsl::ui::applyDialogTheme(errDlg);
                    errDlg.Title(box_value(W(ccgsl::trs(L"部署失败"))));
                    errDlg.Content(box_value(hstring(
                        L"部署失败: " + ccgsl::utf8ToWide(message))));
                    errDlg.CloseButtonText(ccgsl::tr(L"知道了"));
                    errDlg.XamlRoot(XamlRoot());
                    ccgsl::ui::applyDialogTheme(errDlg);
                    ccgsl::ui::showDialogTotal(errDlg);
                }
                if (ok && m_pendingServer.is_object() && !m_pendingServer.empty()) {
                    const json server = m_pendingServer;
                    const auto instance = m_pendingServerInstance;
                    m_pendingServer = json::object();
                    m_pendingServerInstance.reset();
                    const std::string name = ccgsl::jget(server, "name", std::string());
                    const json extra = ccgsl::jget(server, "extra_data", json::object());
                    // the icon may use a dedicated client_appid.
                    std::string iconAppid = appid;
                    if (extra.is_object() && extra.contains("client_appid")
                        && extra["client_appid"].is_string()) {
                        iconAppid = extra["client_appid"].get<std::string>();
                    }
                    const auto weak = get_weak();
                    ccgsl::AppBus::instance().runWorker([weak, instance, name, iconAppid]() {
                        std::string iconError;
                        bool downloaded = false;
                        {
                            auto lease = ccgsl::CCGSLServerManager::instance()
                                .acquireServerInstance(name, instance);
                            if (!lease) {
                                iconError = "服务器正忙或目标已变化，未保存图标。";
                            } else {
                                downloaded = ccgsl::CCGSLSteamService::instance()
                                    .downloadSteamGridDbIcon(iconAppid, name);
                            }
                        }
                        if (downloaded) {
                            iconError = ccgsl::CCGSLSteamService::instance().updateSteamServerIcon(
                                name, "steam_" + iconAppid + ".jpg", instance);
                        }
                        if (!iconError.empty()) {
                            CCGSL_LOG_WARNING("Steam 图标未保存: " + iconError);
                            ccgsl::AppBus::instance().dispatch([weak, iconError]() {
                                const auto strong = weak.get();
                                if (!strong || !strong->uiAlive()) return;
                                ContentDialog errorDialog;
                                ccgsl::ui::applyDialogTheme(errorDialog);
                                errorDialog.Title(box_value(ccgsl::tr(L"图标未保存")));
                                errorDialog.Content(box_value(H(iconError)));
                                errorDialog.CloseButtonText(ccgsl::tr(L"知道了"));
                                errorDialog.XamlRoot(strong->XamlRoot());
                                ccgsl::ui::showDialogTotal(errorDialog);
                            });
                        }
                    });
                }
                RefreshAll();
            });
        });
    }

    void SteamPage::wireAppidNameCallback()
    {
        auto& svc = ccgsl::CCGSLSteamService::instance();
        svc.setAppidNameResolvedCallback([this](const std::string& appid, const std::string& name) {
            ccgsl::AppBus::instance().dispatch([this, appid, name]() {
                if (name.empty()) {
                    AppIdNameText().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"未找到 AppID ")) + appid + " 的名称"));
                } else {
                    m_appidResolvedName = name;
                    m_appidResolvedFor = appid;
                    AppIdNameText().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"名称: ")) + name + "  (AppID " + appid + ")"));
                }
            });
        });
    }

    void SteamPage::wireRefreshAndRepo()
    {
        // Keep catalog paging and scroll stable when only server state changes.
        const auto weak = get_weak();
        m_serversToken = ccgsl::AppBus::instance().addServersChangedListener([weak]() {
            if (const auto strong = weak.get()) {
                strong.get()->RenderSteamCmdStatus();
                strong.get()->RenderDeployed();
            }
        });
        m_stateToken = ccgsl::AppBus::instance().addStateListener([weak](const std::string&, bool) {
            if (const auto strong = weak.get()) {
                strong.get()->RenderSteamCmdStatus();
                strong.get()->RenderDeployed();
            }
        });
        // 资源仓库(egg/图标)后台加载完成后重新渲染游戏列表。
        // 每次打开 Steam 游戏页都从 egg 仓库重新抓取:仓库按平台分目录
        // (eggs/windows|linux|macos),列表会随仓库更新变化。
        // 用 refresh() 而不是 reload():抓取期间界面继续显示上一份列表。
        ccgsl::CCGSLAssetRepo::instance().refresh();
        ccgsl::CCGSLAssetRepo::instance().setReadyCallback([weak]() {
            ccgsl::AppBus::instance().dispatch([weak]() {
                if (const auto strong = weak.get()) {
                    strong.get()->RenderGames();
                }
            });
        });
        // 加载失败 → 回退内置列表渲染(骨架屏不永久停留)。
        ccgsl::CCGSLAssetRepo::instance().setFailedCallback([weak]() {
            ccgsl::AppBus::instance().dispatch([weak]() {
                if (const auto strong = weak.get()) {
                    strong->m_repoFailed = true;
                    strong.get()->RenderGames();
                }
            });
        });
        // 若仓库在页面构造前已加载完成(回调已错过),立即补一次渲染。
        if (ccgsl::CCGSLAssetRepo::instance().ready()) {
            ccgsl::AppBus::instance().dispatch([weak]() {
                if (const auto strong = weak.get()) {
                    strong.get()->RenderGames();
                }
            });
        }
    }

    SteamPage::~SteamPage()
    {
        // "已销毁"必须先置位:异步图标解码回来时不得再碰本页(见 uiAlive)。
        m_disposed.store(true);
        ccgsl::AppBus::instance().removeServersChangedListener(m_serversToken);
        ccgsl::AppBus::instance().removeStateListener(m_stateToken);
        // Unregister singleton callbacks that would fire into a dead page.
        auto& svc = ccgsl::CCGSLSteamService::instance();
        svc.setSteamcmdInstallProgressCallback(nullptr);
        svc.setSteamcmdInstalledCallback(nullptr);
        svc.setDeployLogCallback(nullptr);
        svc.setDeployProgressCallback(nullptr);
        svc.setDeployFinishedCallback(nullptr);
        svc.setAppidNameResolvedCallback(nullptr);
    }

    void SteamPage::RefreshAll()
    {
        RenderSteamCmdStatus();
        RenderGames();
        RenderDeployed();
    }

    void SteamPage::RenderSteamCmdStatus()
    {
        auto& svc = ccgsl::CCGSLSteamService::instance();
        using Stage = ccgsl::SteamcmdInstallStage;
        const auto progress = svc.steamcmdInstallProgress();
        const bool installing = progress.stage != Stage::Idle;
        InstallSteamCmdButton().IsEnabled(!installing);
        SteamCmdProgress().Visibility(installing ? Visibility::Visible : Visibility::Collapsed);
        if (installing) {
            const wchar_t* status = L"正在下载 SteamCMD…";
            switch (progress.stage) {
            case Stage::Extracting: status = L"正在解压 SteamCMD…"; break;
            case Stage::Updating: status = L"正在运行 SteamCMD 自更新…"; break;
            case Stage::Finalizing: status = L"正在检查 SteamCMD 安装…"; break;
            default: break;
            }
            SteamCmdStatus().Text(ccgsl::tr(L"正在安装 SteamCMD…"));
            SteamCmdInstallStatus().Text(ccgsl::tr(status));
            const bool knownSize = progress.stage == Stage::Downloading && progress.total > 0;
            SteamCmdProgress().IsIndeterminate(!knownSize);
            if (knownSize) {
                const double percent = static_cast<double>(progress.received) * 100.0 / progress.total;
                SteamCmdProgress().Value(std::clamp(percent, 0.0, 100.0));
            } else {
                SteamCmdProgress().Value(0.0);
            }
            return;
        }
        SteamCmdProgress().IsIndeterminate(false);
        if (svc.isInstalled()) {
            SteamCmdStatus().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"已安装: ")) + svc.steamcmdDir()));
            InstallSteamCmdButton().Content(box_value(W(ccgsl::trs(L"重新安装"))));
        } else {
            SteamCmdStatus().Text(W(ccgsl::trs(L"未安装 SteamCMD，请先安装。")));
            InstallSteamCmdButton().Content(box_value(W(ccgsl::trs(L"安装 SteamCMD"))));
        }
    }

    void SteamPage::RefreshDeployLog()
    {
        // 每秒一次:日志从滚动缓冲整体刷新,进度条/状态同步(0-100 映射)。
        if (m_deployDone || !m_deployDialogOpen || !m_deployLog) {
            return;
        }
        try {
            auto& svc = ccgsl::CCGSLSteamService::instance();
            const std::wstring buf = ccgsl::utf8ToWide(svc.deployLogBuffer());
            if (buf != m_deployLog.Text().c_str()) {
                m_deployLog.Text(hstring(buf));
                try {
                    m_deployLog.SelectionStart(m_deployLog.Text().size());
                } catch (...) {
                }
            }
            if (m_deployProgress) {
                const double pc = svc.deployPercent();
                if (pc >= 0.0) {
                    m_deployProgress.IsIndeterminate(false);
                    m_deployProgress.Value(pc);
                } else {
                    m_deployProgress.IsIndeterminate(true);
                }
            }
            if (m_deployStatus) {
                m_deployStatus.Text(H(svc.deployStatusText()));
            }
        } catch (...) {
        }
    }

    void SteamPage::RenderDeployTerminal(bool ok, bool cancelled, const std::string& message)
    {
        if (m_deployDone) return;
        RefreshDeployLog();
        m_deployDone = true;
        if (!m_deployDialogOpen) return;

        m_deployTimer.Stop();
        m_deployProgress.IsIndeterminate(false);
        m_deployProgress.Value(ok ? 100.0 : 0.0);
        m_deployStatus.Text(W(ok ? L"部署完成" : (cancelled ? L"已取消部署" : L"部署失败")));
        m_deployDialog.IsPrimaryButtonEnabled(false);
        m_deployDialog.PrimaryButtonText(L"");
        m_deployDialog.CloseButtonText(ccgsl::tr(L"关闭"));
        if (!message.empty()) {
            m_deployLog.Text(m_deployLog.Text() + H(message + "\n"));
            try {
                m_deployLog.SelectionStart(m_deployLog.Text().size());
            } catch (...) {
            }
        }
    }

    void SteamPage::PrevPageButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_page > 0) {
            --m_page;
            RenderCurrentPage();
        }
    }

    void SteamPage::NextPageButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const size_t pageCount = m_filteredGames.empty()
            ? 1 : (m_filteredGames.size() + m_pageSize - 1) / m_pageSize;
        if (m_page + 1 < pageCount) {
            ++m_page;
            RenderCurrentPage();
        }
    }

    void SteamPage::GameSearchBox_TextChanged(IInspectable const&, TextChangedEventArgs const&)
    {
        RenderGames();
    }

    void SteamPage::StartServer(const std::string& name)
    {
        const auto weak = get_weak();
        ccgsl::ui::startServerWorker(name, "启动 Steam 服务器", get_weak(), [weak]() {
            if (const auto strong = weak.get()) {
                strong->RenderDeployed();
            }
        });
    }

    void SteamPage::StopServer(const std::string& name)
    {
        ccgsl::CCGSLServerProcess::instance().stopServer(name);
    }

    void SteamPage::EditServer(const std::string& name)
    {
        ccgsl::AppBus::instance().setCurrentServerName(name);
        ccgsl::AppBus::instance().openServerWindow(name);
    }

    void SteamPage::RemoveServer(int globalIndex, const std::string& name)
    {
        const auto instance = ccgsl::CCGSLServerManager::instance().serverInstanceToken(name);
        ContentDialog dialog;
        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(W(ccgsl::trs(L"删除 Steam 服务器"))));
        dialog.Content(box_value(hstring(ccgsl::trs(L"确定要删除服务器「") + ccgsl::utf8ToWide(name)
                                        + ccgsl::trs(L"」吗？\n将移除服务器配置，但保留游戏文件。"))));
        dialog.PrimaryButtonText(ccgsl::tr(L"删除"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Close);
        dialog.XamlRoot(XamlRoot());
        const auto weak = get_weak();
        const auto show = [weak, globalIndex, name, instance, dialog]() -> fire_and_forget {
            ContentDialog dlg = dialog;
            const int indexCopy = globalIndex;
            const std::string nameCopy = name;
            const auto instanceCopy = instance;
            const auto weakCopy = weak;
            try {
                const auto result = co_await ccgsl::ui::showDialogQueued(dlg);
                const auto strong = weakCopy.get();
                if (!strong || result != ContentDialogResult::Primary) co_return;
                const auto error = ccgsl::CCGSLSteamService::instance().removeSteamServer(
                    indexCopy, nameCopy, instanceCopy);
                strong->RefreshAll();
                if (!error.empty()) {
                    ContentDialog errorDialog;
                    ccgsl::ui::applyDialogTheme(errorDialog);
                    errorDialog.Title(box_value(ccgsl::tr(L"未能完成删除")));
                    errorDialog.Content(box_value(H(error)));
                    errorDialog.CloseButtonText(ccgsl::tr(L"知道了"));
                    errorDialog.XamlRoot(strong->XamlRoot());
                    ccgsl::ui::showDialogTotal(errorDialog);
                }
            } catch (...) {
            }
        };
        show();
    }

    void SteamPage::OpenServerFolder(const std::string& name)
    {
        std::error_code ec;
        std::filesystem::create_directories(
            ccgsl::fsPath(ccgsl::serverRootDir() + "/" + name), ec);
        ccgsl::openLocalFile(ccgsl::CCGSLServerManager::instance().serverDir(name));
    }

    void SteamPage::RefreshButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        // 「刷新」:强制重新拉取 egg 仓库(丢弃内存缓存并后台重载)。
        // 拉取期间 RenderGames 显示骨架屏,加载完成后由仓库 ready 回调
        // 重新渲染真实卡片。
        m_repoFailed = false;
        auto& repo = ccgsl::CCGSLAssetRepo::instance();
        repo.reload();
        RefreshAll();
    }

    void SteamPage::InstallSteamCmdButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& svc = ccgsl::CCGSLSteamService::instance();
        if (svc.deploying() || !svc.installSteamCmd()) {
            return;
        }
        ccgsl::ui::reapplyLanguageLater(SteamCmdProgress(), DispatcherQueue());
        RenderSteamCmdStatus();
    }

    void SteamPage::OpenSteamDirButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const std::string dir = ccgsl::CCGSLSteamService::instance().steamcmdDir();
        std::error_code ec;
        // 中文安装目录:create_directories 收窄串会按 CP_ACP 乱码。
        std::filesystem::create_directories(ccgsl::fsPath(dir), ec);
        ccgsl::openLocalFile(dir);
    }

    void SteamPage::LookupNameButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const double v = AppIdBox().Value();
        if (std::isnan(v) || v < 1.0) {
            return;
        }
        const auto appid = static_cast<long long>(v);
        AppIdNameText().Text(W(ccgsl::trs(L"查询中…")));
        ccgsl::CCGSLSteamService::instance().lookupAppidName(std::to_string(appid));
    }

    void SteamPage::DeployAppIdButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const double v = AppIdBox().Value();
        if (std::isnan(v) || v < 1.0) {
            return;
        }
        const auto appid = static_cast<long long>(v);
        const std::string appidStr = std::to_string(appid);
        std::string name = "SteamApp" + appidStr;
        if (m_appidResolvedFor == appidStr && !m_appidResolvedName.empty()) {
            name = m_appidResolvedName;
        }
        json choices;
        const json server = ccgsl::CCGSLSteamService::instance().buildSteamServerFromAppid(appidStr, name, choices);
        if (!choices.empty()) {
            ccgsl::AppBus::instance().showGlobalDialog(
                ccgsl::trs(L"无法部署"),
                ccgsl::trs(L"这个 AppID 对应多个游戏，请在「可用游戏」中选择对应卡片部署。"));
            return;
        }
        StartDeploy(server);
    }
}
