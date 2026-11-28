#include "pch.h"
#include "MainWindow.xaml.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif

#include <microsoft.ui.xaml.window.h>
#include <chrono>
#include <filesystem>
#include <set>
#include <shellapi.h>

#include "core/CCGSLConfigManager.h"
#include "core/CCGSLCrashReporter.h"
#include "core/CCGSLAiSession.h"
#include "core/CCGSLLocalAgent.h" // takeAiLegacyMigrationResult()(AI 存量配置迁移的一次性提示)
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerProcess.h"
#include "core/CCGSLUpdateService.h"
#include "core/CCGSLCommon.h"
#include "nlohmann/json.hpp"
#include "ui/AppBus.h"
#include "ui/ActionGuard.h"
#include "ui/PageRegistry.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
#include "ui/IconUtils.h"
#include "ui/ThemeUtils.h"
#include "ui/Pages/HomePage.xaml.h"
#include "ui/Pages/AiServerPage.xaml.h"
#include "ui/Pages/ConfigurePage.xaml.h"
#include "ui/Pages/ServerManagerPage.xaml.h"
#include "ui/Pages/DownloadPage.xaml.h"
#include "ui/Pages/ModPage.xaml.h"
#include "ui/Pages/JavaPage.xaml.h"
#include "ui/Pages/SteamPage.xaml.h"
#include "ui/Pages/ConsoleCenterPage.xaml.h"
#include "ui/Pages/TaskCenterPage.xaml.h"
#include "ui/Pages/SettingsPage.xaml.h"

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

namespace winrt::CCGSL::implementation
{
using json = nlohmann::json;
#include "MainWindowDetail.h"
    MainWindow::MainWindow()
    {
        // Load the XAML tree first — the generated auto-InitializeComponent runs
        // only AFTER construction, so any ctor code touching x:Name elements
        // must initialize explicitly (idempotent, _contentLoaded-guarded).
        InitializeComponent();
        // 语言配置在页面创建前加载(所有 UI 文本按当前语言生成)。
        ccgsl::setLanguageFromConfig();
        // 导航项文本按当前语言设置(TeachingTip 目标定位依赖 Tag,不依赖文本)。
        try {
            NavHome().Content(box_value(ccgsl::tr(L"主页")));
            NavAi().Content(box_value(ccgsl::tr(L"AI 开服")));
            NavConfigure().Content(box_value(ccgsl::tr(L"新建")));
            NavManager().Content(box_value(ccgsl::tr(L"管理")));
            NavDownload().Content(box_value(ccgsl::tr(L"下载")));
            NavJavaChild().Content(box_value(ccgsl::tr(L"Java 下载")));
            NavDownloadChild().Content(box_value(ccgsl::tr(L"核心下载")));
            NavModsChild().Content(box_value(ccgsl::tr(L"模组/插件")));
            NavSteam().Content(box_value(ccgsl::tr(L"Steam 游戏")));
            NavConsole().Content(box_value(ccgsl::tr(L"监控")));
            NavTasks().Content(box_value(ccgsl::tr(L"任务中心")));
            NavCoreYun().Content(box_value(ccgsl::tr(L"芯创云")));
            if (const auto si = NavView().SettingsItem().try_as<ContentControl>()) {
                si.Content(box_value(ccgsl::tr(L"设置")));
            }
        } catch (...) {
        }
        // 侧栏 Steam 图标:几何由 C++ 构建,形状严格对应原 SVG。
        SteamNavIcon().Data(ccgsl::ui::steamIconGeometry(20.0));
        // 侧栏 AI 图标:与「AI 思考中」状态一致的火花图标(见 CardUtils)。
        AiNavIcon().Data(ccgsl::ui::aiThinkingIconGeometry(16.0));
        // 标题栏左上角软件 Logo:CoreLogos/CCGSL.png。
        // 解包应用 XAML 相对路径不可靠,用 file:// 绝对路径加载;
        // 缺失时静默隐藏(不显示占位)。
        {
            const std::string logo = ccgsl::ui::appLogoPath();
            Microsoft::UI::Xaml::Media::Imaging::BitmapImage logoBmp;
            // 这里刻意**不**给存活判定(DecodeAliveGate):主窗口是整个进程的根,
            // 它比任何一次图片解码都活得久(实测这条解码发生在窗口构造期、那时
            // 连 UI 线程都还没登记,溯源行是 ui=no/alive=none)。
            // 给它一个"页面活不活"的判定只会是空判,反而让人以为这里已经覆盖了。
            if (!logo.empty()
                && ccgsl::ui::bitmapFromLocalFile(
                    logo, 0, logoBmp, {}, {},
                    ccgsl::ui::DecodeSource{ "MainWindow.xaml.cpp 标题栏 Logo",
                                             ccgsl::ui::decodeFileBaseName(logo) })) {
                try {
                    TitleBarLogo().Source(logoBmp);
                } catch (...) {
                    TitleBarLogo().Visibility(Visibility::Collapsed);
                }
            } else {
                TitleBarLogo().Visibility(Visibility::Collapsed);
            }
        }
        // App-wide theme: applied on the window root.
        const ccgsl::ui::ThemeMode themeMode = ccgsl::ui::themeModeFromConfig();
        RootGrid().RequestedTheme(ccgsl::ui::themeFromMode(themeMode));
        // 注意:Application.RequestedTheme 在运行时不可写(0x80131515),
        // 主题色由 ThemeBrush 调色板 + RootGrid.RequestedTheme 共同决定。
        CCGSL_LOG_INFO("theme: " + std::to_string(ccgsl::ui::themeModeToInt(themeMode)));
        ccgsl::AppBus::instance().setThemeApplier([this](ccgsl::ui::ThemeMode mode) {
            RootGrid().RequestedTheme(ccgsl::ui::themeFromMode(mode));
            const bool dark = ccgsl::ui::effectiveDarkTheme(mode);
            // 刷新全部主题感知画刷:动态创建的卡片/文本颜色即时跟随。
            ccgsl::ui::refreshThemeBrushes(dark);
        });
        // 页面创建完成后统一刷新一次画刷(与当前模式一致;若启动页构建于
        // applier 挂接前,这里兜底,并输出刷新日志)。
        ccgsl::AppBus::instance().dispatch([this, themeMode]() {
            try {
                ccgsl::AppBus::instance().applyTheme(themeMode);
            } catch (...) {
            }
        });
        // 自更新完成后的退出请求:启动更新器(原生 GUI 进度窗口),再走完整退出链。
        {
            const auto weak = get_weak();
            ccgsl::AppBus::instance().setQuitRequest([weak]() {
                // 正常退出/更新重启:先清掉会话标记。
                // 必须显式做 —— 探针原有的 atexit 兜底在 WinUI 里不够用:XAML 的
                // Exit() 与"更新器替换文件后重启"都不会走 atexit,标记残留会让
                // 下次启动误报"上次运行异常退出"(实测:用户更新到 143 后一打开
                // 就弹这个窗口,其实是误报,并没有崩溃)。
                ccgsl::crashreport::markCleanExit();
                if (const auto strong = weak.get()) {
                    const std::string staging =
                        ccgsl::AppBus::instance().takePendingUpdateBat();
                    if (!staging.empty()) {
                        // 更新器独立于本进程:等待本进程退出后覆盖文件并重启。
                        ccgsl::CCGSLUpdateService::launchUpdater(staging);
                    }
                    strong->m_closeApproved = true;
                    try {
                        strong->Close();
                    } catch (...) {
                        ExitProcess(0);
                    }
                }
            });
        }
        // Store the UI dispatcher for cross-thread marshaling.
        ccgsl::AppBus::instance().setDispatcher(this->DispatcherQueue());
        // 窗口关闭(用户点 X、托盘退出、系统关机)同样按正常退出处理。
        try {
            this->Closed([](auto&&, auto&&) { ccgsl::crashreport::markCleanExit(); });
        } catch (...) {
        }
        // 上次异常退出的反馈提示:等窗口建好再弹(启动路径上弹模态窗会让
        // 用户以为软件卡住了)。探针不可用时这里是空操作。
        try {
            ccgsl::crashreport::showStartupReportIfAny();
        } catch (...) {
        }
        // 取证埋点:记录 UI 线程 id,后续埋点靠它判断"是否 UI 线程"。
        ccgsl::ui::probeMarkUiThread();
        // 取证埋点(临时,前缀 probe:):UI 线程心跳。DispatcherQueueTimer 每 250ms
        // 经 UI 线程走一次;两次间隔显著超过 250ms 就说明 UI 线程被同步阻塞了那么久
        // —— 直接对应「点击后一直加载 / 卡死数秒,然后闪退」的症状,并与它前后的
        // 普通日志行一起把阻塞点夹出来。定位完成后可整段删除。
        {
            static winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer s_uiHeartbeat{ nullptr };
            static unsigned long long s_lastHeartbeatTick = GetTickCount64();
            s_uiHeartbeat = DispatcherQueue().CreateTimer();
            s_uiHeartbeat.Interval(std::chrono::milliseconds(250));
            s_uiHeartbeat.IsRepeating(true);
            s_uiHeartbeat.Tick([](auto&&, auto&&) {
                const unsigned long long now = GetTickCount64();
                const unsigned long long gap = now - s_lastHeartbeatTick;
                s_lastHeartbeatTick = now;
                // 严重问题探针:心跳即"UI 线程活着"的证据(看门狗据此判活);
                // 空档超过阈值说明刚经历一次卡死 → 由探针落盘待上报。
                ccgsl::crashreport::onUiHeartbeat();
                ccgsl::crashreport::onUiStall(static_cast<long long>(gap));
                if (gap > 500) {
                    CCGSL_LOG_WARNING("probe: ui-stall " + std::to_string(gap)
                                      + " ms (UI 线程被同步阻塞)");
                }
            });
            s_uiHeartbeat.Start();
        }
        // 全局异常出口(兜底层):任何页面动作/异步回调抛出的异常经
        // ui::runUiAction 隔离后在这里显示一行原因——用户看得到、进程继续
        // 活着(此前同类异常会以 0xE06D7363 终结进程,即「闪退」)。
        {
            const auto weak = get_weak();
            ccgsl::AppBus::instance().setFailureSink([weak](const std::wstring& msg) {
                if (const auto strong = weak.get()) {
                    try {
                        strong->UiErrorBar().Message(hstring(msg));
                        strong->UiErrorBar().IsOpen(true);
                    } catch (...) {
                    }
                    CCGSL_LOG_ERROR("uiErrorBar: " + ccgsl::wideToUtf8(msg));
                }
            });
        }
        // 全局结果对话框:发起页销毁后仍可弹提示(主窗口 XamlRoot)。
        {
            const auto weak = get_weak();
            ccgsl::AppBus::instance().setGlobalDialog(
                [weak](const std::wstring& title, const std::wstring& msg) {
                    if (const auto strong = weak.get()) {
                        try {
                            ContentDialog dlg;
                            dlg.Title(box_value(hstring(title)));
                            dlg.Content(box_value(hstring(msg)));
                            dlg.CloseButtonText(ccgsl::tr(L"确定"));
                            dlg.XamlRoot(strong->ContentFrame().XamlRoot());
                            ccgsl::ui::applyDialogTheme(dlg);
                            ccgsl::ui::showDialogTotal(dlg);
                        } catch (...) {
                        }
                    }
                });
        }
        // 后台任务红点:管理项右侧 InfoBadge 实时显示活动任务数。
        {
            const auto weak = get_weak();
            m_tasksToken = ccgsl::AppBus::instance().addTasksChangedListener([weak]() {
                if (const auto strong = weak.get()) {
                    strong->RefreshTaskBadge();
                }
            });
            RefreshTaskBadge();
        }
        // 服务器异常崩溃弹窗:非用户停止且退出码非 0 时提示「是否 AI 协助排查」。
        {
            const auto weak = get_weak();
            m_crashToken = ccgsl::AppBus::instance().addCrashListener(
                [weak](const std::string& name, const std::string& detail) {
                    if (const auto strong = weak.get()) {
                        strong->ShowCrashDialog(name, detail);
                    }
                });
        }
        // AI 开服任务红点:后台执行时在 AI 开服项显示,跨页面保留。
        {
            const auto weak = get_weak();
            m_aiTaskToken = ccgsl::AppBus::instance().addAiTaskChangedListener([weak]() {
                if (const auto strong = weak.get()) {
                    strong->RefreshAiTaskBadge();
                }
            });
            RefreshAiTaskBadge();
        }
        // Let pages request navigation (e.g. after creating a server).
        ccgsl::AppBus::instance().setNavRequest(
            [this](const std::string& tag) { NavigateTo(tag); });
        // 服务器窗口「错误分析」页跳转时唤起主窗口(含从托盘恢复)。
        ccgsl::AppBus::instance().setShowMainWindow([this]() { RestoreFromTray(); });
        CCGSL_LOG_INFO("mw: dispatcher");
        // Default page: home (guarded: a ctor throw here would kill startup).
        try {
            // 原生自定义标题栏:内容延伸进标题栏,AppTitleBar 作为拖拽区,
            // 标题下显示 Preview 副标题(WinUI 3 subtitle 设计)。
            ExtendsContentIntoTitleBar(true);
            SetTitleBar(AppTitleBar());
            // 关闭拦截:弹出「退出 / 最小化到托盘」选择框(可记住选择);
            // 运行中的服务器在真正退出前再经安全强关确认。
            if (const auto aw = AppWindow()) {
                const auto weak = get_weak();
                aw.Closing([weak](Microsoft::UI::Windowing::AppWindow const&,
                                 Microsoft::UI::Windowing::AppWindowClosingEventArgs const& args) {
                    if (const auto strong = weak.get()) {
                        if (!strong->m_closeApproved && !strong->m_sessionEnding) {
                            args.Cancel(true);
                            strong->PromptCloseChoice();
                        }
                    }
                });
            }
            // 窗口关闭后跳过 XAML 拆解直接退出进程:WindowsAppRuntime 在
            // MainWindow 析构链上抛 C++ 异常会导致关闭时报错/terminate
            // (服务器已在关闭流程中终止)。
            Closed([weak = get_weak()](auto&&, auto&&) {
                try {
                    if (const auto strong = weak.get()) {
                        strong->RemoveTrayIcon();
                    }
                } catch (...) {
                }
                try {
                    ExitProcess(0);
                } catch (...) {
                }
            });
            ContentFrame().Content(make<HomePage>());
            CCGSL_LOG_INFO("mw: home page");
            // 语言应用:导航框架与主页的静态文本按当前语言替换(en_US)。
            if (ccgsl::currentLanguage() == "en_US") {
                try {
                    ccgsl::ui::applyLanguageToTree(RootGrid());
                    if (ContentFrame().Content()) {
                        ccgsl::ui::applyLanguageToTree(ContentFrame().Content().try_as<DependencyObject>());
                    }
                    // 设置项(内置 SettingsItem)内容由代码赋值,树遍历的
                    // ContentControl 解箱不覆盖 NavigationViewItemBase,
                    // 这里按当前语言再补一次。
                    if (const auto si = NavView().SettingsItem().try_as<ContentControl>()) {
                        si.Content(box_value(ccgsl::tr(L"设置")));
                    }
                } catch (...) {
                }
            }
            NavView().SelectedItem(NavView().MenuItems().GetAt(0));
            CCGSL_LOG_INFO("mw: selected");
            // 更新完成后的首启:展示这次的更新日志(读 CCGSL/pending-changelog.json)。
            // 经 dispatch 推迟到窗口激活之后再判断 —— ContentDialog 需要 XamlRoot。
            {
                const auto weakChangelog = get_weak();
                ccgsl::AppBus::instance().dispatch([weakChangelog]() {
                    if (const auto strong = weakChangelog.get()) {
                        strong->ShowUpdateChangelogIfAny();
                    }
                });
            }
            // AI 存量配置迁移的一次性提示(迁移在 App 构造里就做完了,那时还没有
            // XamlRoot,弹不了窗)。**只提示一次**:迁移结果被 take 之后不再有内容,
            // 而且迁移本身是幂等的(值已被清掉 ⇒ 下次启动形态不再命中)。
            {
                const ccgsl::AiLegacyMigrationResult mig =
                    ccgsl::takeAiLegacyMigrationResult();
                if (mig.changed) {
                    const auto weakMig = get_weak();
                    ccgsl::AppBus::instance().dispatch([weakMig, mig]() {
                        if (!weakMig.get()) {
                            return;
                        }
                        ccgsl::AppBus::instance().showGlobalDialog(
                            ccgsl::trs(L"AI 设置已更新"),
                            mig.obsoleteAddressCleared
                                ? ccgsl::trs(
                                      L"检测到您的 AI 设置里保存着已下线的官方旧地址"
                                      L"(以及可能与它绑定的旧凭据),已自动清除并切回官方 AI 服务:"
                                      L"登录 CCGSL 通行证即可使用。若要用自己的 OpenAI 兼容服务,"
                                      L"请在「设置 → AI 服务器助手」重新填写服务商地址与 Key。")
                                : ccgsl::trs(
                                      L"检测到您的 AI 设置里保存着旧官方服务形状的内部凭据,"
                                      L"已自动清除。官方 AI 服务只需登录 CCGSL 通行证;"
                                      L"若要用自己的 OpenAI 兼容服务,请在「设置 → AI 服务器助手」"
                                      L"填写服务商地址与 Key。"));
                    });
                }
            }
            // 首次启动全功能教学(TeachingTip 引导,可跳过)。
            if (!ccgsl::CCGSLConfigManager::instance().boolValue("Software", "firstRunTutorialDone", false)) {
                const auto weakTour = get_weak();
                ccgsl::AppBus::instance().dispatch([weakTour]() {
                    if (const auto strong = weakTour.get()) {
                        strong->StartFeatureTour();
                    }
                });
            }
            // 自启动服务器:启动完成后延迟 3 秒执行,避免与页面初始化/教程抢资源。
            {
                const auto weakAuto = get_weak();
                auto autoTimer = DispatcherQueue().CreateTimer();
                autoTimer.Interval(std::chrono::seconds(3));
                autoTimer.IsRepeating(false);
                autoTimer.Tick([weakAuto, autoTimer](auto&&, auto&&) {
                    autoTimer.Stop();
                    if (const auto strong = weakAuto.get()) {
                        strong->ApplyAutoStartServers();
                    }
                });
                autoTimer.Start();
            }
        } catch (const winrt::hresult_error& e) {
            CCGSL_LOG_ERROR("home page failed (hr): " + winrt::to_string(e.message()));
        } catch (const std::exception& e) {
            CCGSL_LOG_ERROR("home page failed: " + std::string(e.what()));
        } catch (...) {
            CCGSL_LOG_ERROR("home page failed: unknown");
        }
    }

}
