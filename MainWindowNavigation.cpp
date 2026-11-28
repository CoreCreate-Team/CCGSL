// MainWindowNavigation.cpp - 主窗口导航(按 tag 建页与选中导航项)。
//
// 从 MainWindow.xaml.cpp 按变化轴拆出(B10-5 / F-32):导航项集合、tag 命名
// 与页面工厂注册表(ui/PageRegistry)的改动只落在本文件。
// 类声明 MainWindow.xaml.h 未改动 —— 这些仍是 MainWindow 的成员函数。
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
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerProcess.h"
#include "core/CCGSLUpdateService.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLThreadApartment.h"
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
#include "ui/Pages/CloudSavePage.xaml.h"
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
#include "MainWindowNavItems.h"

using json = nlohmann::json;

    void MainWindow::NavView_SelectionChanged(
        NavigationView const&, NavigationViewSelectionChangedEventArgs const& args)
    {
        if (const auto item = args.SelectedItemContainer().try_as<NavigationViewItem>()) {
            const auto tag = winrt::unbox_value_or<hstring>(item.Tag(), hstring{});
            if (!tag.empty()) {
                // Defer page creation out of the input-synchronous dispatch:
                // constructing XAML pages inside the click event can fail-fast
                // the whole app (RPC_E_CANNOT_MAKE_CALL).
                const std::string tagStr = winrt::to_string(tag);
                ccgsl::AppBus::instance().dispatch([this, tagStr]() { ApplyTag(tagStr); });
            }
        }
    }

    void MainWindow::NavView_ItemInvoked(
        NavigationView const&, NavigationViewItemInvokedEventArgs const& args)
    {
        if (args.InvokedItemContainer() == NavCoreYun()) {
            ccgsl::ui::runUiAction("MainWindow", "OpenCoreYun", []() {
                ccgsl::AppBus::instance().runWorker([]() {
                    bool opened = false;
                    try {
                        ccgsl::ensureThreadApartment();
                        opened = ccgsl::openWebUrlChecked("https://www.coreyun.net");
                    } catch (...) {
                        CCGSL_LOG_WARNING("CoreYun: system browser launch failed");
                    }
                    if (!opened) {
                        ccgsl::AppBus::instance().dispatch([]() {
                            ccgsl::ui::notifyUiFailure(
                                std::wstring(ccgsl::tr(L"无法打开系统浏览器").c_str())
                                    + L"：https://www.coreyun.net");
                        });
                    }
                });
            });
            return;
        }
        // Regular pages use SelectionChanged; Settings uses ItemInvoked
        // so a single click does not create the page twice.
        if (args.IsSettingsInvoked()) {
            ccgsl::AppBus::instance().dispatch([this]() { ApplyTag("settings"); });
        }
    }

    // 按 tag 创建页面;异常抛给 ApplyTag 统一兜底(页面构造可能失败)。
    // tag → 页面工厂注册表见 ui/PageRegistry(单一实现)。
    bool MainWindow::createPageForTag(const std::string& tag)
    {
        const auto& factories = ccgsl::ui::mainPageFactories();
        const auto it = factories.find(tag);
        if (it != factories.end()) {
            ContentFrame().Content(it->second());
            return true;
        }
        if (tag == "serverwindow") {
            ccgsl::AppBus::instance().openServerWindow(
                ccgsl::AppBus::instance().currentServerName());
            return false; // 服务器窗口是独立窗口,不在主框架内建页
        }
        return true;
    }

    void MainWindow::ApplyTag(const std::string& tag)
    {
        ccgsl::ui::ProbeScope probeApplyTag("nav ApplyTag");
        // 内置设置项(SettingsNavigationViewItem)的 Tag 是 "Settings",
        // 与页表小写 key 不一致;统一小写归一,避免重复建页/动画错对象。
        const std::string t = ccgsl::toLower(tag);
        CCGSL_LOG_INFO("nav: ApplyTag " + t);
        // Avoid double page construction when both SelectionChanged and a
        // programmatic NavigateTo fire for the same tag.
        if (t == m_currentTag) {
            if (t == "cloud") {
                if (const auto page = ContentFrame().Content().try_as<winrt::CCGSL::CloudSavePage>()) {
                    winrt::get_self<CloudSavePage>(page)->ApplyPendingUploadTarget();
                }
            }
            return;
        }
        m_currentTag = t;
        // A throwing page ctor must never escape into the XAML machinery
        // (uncaught exceptions in event handlers fail-fast the app).
        try {
            createPageForTag(t);
            // 语言应用:新页面静态文本按当前语言替换(en_US)。
            if (ccgsl::currentLanguage() == "en_US" && ContentFrame().Content()) {
                try {
                    ccgsl::ui::applyLanguageToTree(ContentFrame().Content().try_as<DependencyObject>());
                } catch (...) {
                }
            }
            // 主题画刷兜底刷新:新页面注册的画刷与当前有效主题保持一致。
            try {
                const ccgsl::ui::ThemeMode mode = ccgsl::ui::themeModeFromConfig();
                ccgsl::ui::refreshThemeBrushes(ccgsl::ui::effectiveDarkTheme(mode));
            } catch (...) {
            }
        } catch (const winrt::hresult_error& e) {
            CCGSL_LOG_ERROR("nav page failed (hr): " + winrt::to_string(e.message()));
            m_currentTag.clear();
        } catch (const std::exception& e) {
            CCGSL_LOG_ERROR("nav page failed: " + std::string(e.what()));
            m_currentTag.clear();
        } catch (...) {
            CCGSL_LOG_ERROR("nav page failed: unknown");
            m_currentTag.clear();
        }
        // 取证埋点(临时,前缀 probe:):第一行确认 ApplyTag 完整跑完(含建页、
        // 语言、主题画刷);第二行由导航后下一批 AppBus 派发打印 —— 若它不出现,
        // 说明死亡发生在「新页面内容装入 ContentFrame 之后的首次布局/渲染」。
        CCGSL_LOG_INFO("probe: nav " + t + " ApplyTag done");
        ccgsl::AppBus::instance().dispatch([t]() {
            CCGSL_LOG_INFO("probe: nav " + t + " post-nav tick alive");
        });
    }

    void MainWindow::SelectNavItem(const std::string& tag)
    {
        // 顶层 + 「下载」子项查找;命中子项时自动展开父级(下载栏)。
        // F-31:查找本身抽成单一实现(MainWindowNavItems.h),与教学路径共用同一口径
        // —— Tag 一律 toLower 归一后比较。
        NavigationViewItem parent = nullptr;
        const auto hit = findNavItemByTag(NavView(), tag, &parent);
        if (hit) {
            if (parent) {
                parent.IsExpanded(true); // 子项命中:自动展开「下载」
            }
            NavView().SelectedItem(hit);
            return;
        }
        if (tag == "settings") {
            // 内置设置项(SettingsNavigationViewItem)不在 MenuItems 里:
            // 直接打开设置页。
            ApplyTag("settings");
        }
    }

    void MainWindow::NavigateTo(const std::string& tag)
    {
        // Ensure we are on the UI thread.
        ccgsl::AppBus::instance().dispatch([this, tag]() {
            ApplyTag(tag);
            SelectNavItem(tag);
        });
    }
}
