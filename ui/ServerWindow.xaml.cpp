#include "pch.h"
#include "ServerWindow.xaml.h"
#if __has_include("ServerWindow.g.cpp")
#include "ServerWindow.g.cpp"
#endif

#include <microsoft.ui.xaml.window.h>

#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/I18nApply.h"
#include "ui/IconUtils.h"
#include "ui/PageRegistry.h"
#include "ui/ThemeUtils.h"
#include "ui/ThemeUtils.h"
#include "ui/WindowLayout.h"
#include "ui/WindowSizing.h"

#include <filesystem>
#include <stdexcept>

#include "nlohmann/json.hpp"

using json = nlohmann::json;

#include "core/CCGSLFolderImport.h" // serverConfigHasMcFeatures:功能页归属判定
#include "ui/Pages/ServerOverviewPage.xaml.h"
#include "ui/Pages/ServerFilesPage.xaml.h"
#include "ui/Pages/ServerCommandPage.xaml.h"
#include "ui/Pages/ServerSchedulerPage.xaml.h"
#include "ui/Pages/ServerAiPage.xaml.h"
#include "ui/Pages/ServerSettingsPage.xaml.h"

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

namespace winrt::CCGSL::implementation
{
    namespace {
    // Readable fallback page when a page ctor throws (see ApplyTag).
    FrameworkElement makeErrorPage(const std::wstring& message)
    {
        ScrollViewer sv;
        TextBlock tb;
        tb.Text(message.empty() ? ccgsl::tr(L"页面加载失败") : hstring(message));
        tb.TextWrapping(TextWrapping::Wrap);
        tb.Margin(ThicknessHelper::FromLengths(24, 24, 24, 24));
        tb.Opacity(0.8);
        sv.Content(tb);
        return sv;
    }
    } // namespace

    ServerWindow::~ServerWindow()
    {
        // "已销毁"必须先置位:标题栏图标的异步解码回来时不得再碰本窗口
        // (窗口关闭后其元素全部脱离视觉树,见 uiAlive)。
        m_disposed.store(true);
        if (m_owner) m_owner->invalidate();
    }

    ServerWindow::ServerWindow()
        : ServerWindow(ccgsl::ui::makeServerDetailContext(
              ccgsl::AppBus::instance().currentServerName())) {}

    ServerWindow::ServerWindow(ccgsl::ui::ServerDetailContextPtr owner)
        : m_owner(std::move(owner))
    {
        const json initialConfig = ccgsl::ui::serverDetailConfig(m_owner->snapshot());
        if (!initialConfig.is_object()) throw std::runtime_error("服务器正忙，请稍后重新打开详情。");
        // XAML elements are only available after explicit initialization
        // (the auto-InitializeComponent runs after construction).
        InitializeComponent();
        // Install once even when this server has no custom icon.
        try {
            if (const auto native = try_as<::IWindowNative>()) {
                HWND hwnd = nullptr;
                winrt::check_hresult(native->get_WindowHandle(&hwnd));
                ccgsl::ui::installMinimumWindowSize(hwnd);
            }
        } catch (...) {
        }
        try {
            // F-233:`Window.Title` 不在 `ui/I18nApply.h` 的遍历范围内(Window 不是
            // DependencyObject,反查表够不到)⇒ XAML 里那句 `Title="服务器"` 在 en_US
            // 下原样渲染汉字,只补词条**不生效**。改成构造时显式赋值
            // (SetServerName 随后会覆盖成「服务器 - <名字>」,那条本来就走 trs)。
            Title(ccgsl::tr(L"服务器"));
            // 主题读取统一走 themeModeFromConfig(ThemeUtils 单一实现)。
            RootGrid().RequestedTheme(
                ccgsl::ui::themeFromMode(ccgsl::ui::themeModeFromConfig()));
            // #16 与主窗口一致的标题栏处理:内容延伸进标题栏消除顶部
            // 纯白割裂,AppTitleBar 作为拖拽区(系统按钮自动随主题着色)。
            ExtendsContentIntoTitleBar(true);
            SetTitleBar(AppTitleBar());
            // 功能页归属:只有"确认不是 MC 服务端"的服务器才精简成 概览 + 快捷终端。
            //
            // 原判定是「server_type == custom 就隐藏四个页」,可脚本启动方式(custom)
            // 并不等于"不是 MC":整合包与服主自带的 start.sh 后面往往就是 MC 服务端,
            // 那种情况应当保留与自带开服完全一致的功能
            // (编辑配置文件 / 计划任务 / 错误分析 / 服务器设置)。
            // 现在按导入时探测并记录的 extra_data.mc_server 判断(旧记录按目录痕迹兜底)。
            {
                m_mcFeatures = ccgsl::serverConfigHasMcFeatures(initialConfig);
                if (!m_mcFeatures) {
                    for (const auto& item : NavView().MenuItems()) {
                        if (const auto nvi = item.try_as<NavigationViewItem>()) {
                            const auto tag = winrt::unbox_value_or<hstring>(nvi.Tag(), hstring{});
                            const std::string t = ccgsl::toLower(winrt::to_string(tag));
                            if (t == "files" || t == "scheduler" || t == "ai"
                                || t == "settings") {
                                nvi.Visibility(Visibility::Collapsed);
                            }
                        }
                    }
                }
            }
            // Select the first item: SelectionChanged -> ApplyTag creates exactly
            // one page (setting Content directly AND selecting would double-create
            // the page, racing resource-monitor attach/detach).
            NavView().SelectedItem(NavView().MenuItems().GetAt(0));
            // The SelectionChanged handler defers page creation via a weak-ref
            // dispatch; during construction that dispatch can be dropped, so
            // create the first page synchronously as a fallback (the deferred
            // dispatch later becomes a no-op thanks to the m_currentTag guard).
            if (m_currentTag.empty()) {
                ApplyTag("overview");
            }
            // 语言批量替换:详情窗口的导航栏/标题栏与子页面在创建后走
            // 同一套遍历替换(主窗口在启动与导航时应用)。
            ccgsl::ui::applyLanguageToTree(RootGrid());
            // 首次激活时设置默认窗口尺寸(宽 1555px,居中,高度 = 工作区 × 17/20)。
            const auto weak = get_weak();
            Activated([weak](auto&&, auto&&) {
                if (const auto strong = weak.get()) {
                    strong.get()->EnsureDefaultSize();
                }
            });
        } catch (const winrt::hresult_error& e) {
            CCGSL_LOG_ERROR("server window init failed: 0x"
                            + ccgsl::hresultHex(static_cast<unsigned>(e.code())) + " "
                            + winrt::to_string(e.message()));
        } catch (const std::exception& e) {
            CCGSL_LOG_ERROR("server window init failed: " + std::string(e.what()));
        } catch (...) {
            CCGSL_LOG_ERROR("server window init failed: unknown");
        }
    }

    void ServerWindow::ApplyTheme(ccgsl::ui::ThemeMode mode)
    {
        RootGrid().RequestedTheme(ccgsl::ui::themeFromMode(mode));
    }

    void ServerWindow::SetServerName(winrt::hstring const& name)
    {
        const auto request = m_owner->snapshot();
        if (!request.current() || request.name != winrt::to_string(name)) return;
        m_serverName = request.name;
        Title(hstring(ccgsl::trs(L"服务器 - ") + ccgsl::utf8ToWide(m_serverName)));
        // 标题栏副标题回显服务器名 + 左侧显示服务器 Logo(#16 自定义标题栏)。
        try {
            TitleBarServerText().Text(name);
            auto lease = request.acquireLease();
            if (!lease) {
                TitleBarLogo().Visibility(Visibility::Collapsed);
                SyncSizeToMainWindow();
                return;
            }
            const std::string icon = ccgsl::ui::serverIconPathFor(m_serverName);
            Microsoft::UI::Xaml::Media::Imaging::BitmapImage bmp;
            if (!icon.empty()
                && ccgsl::ui::bitmapFromLocalFile(
                    icon, 0, bmp, {}, [weak = get_weak(), request]() {
                        const auto strong = weak.get();
                        return strong && request.current() && strong->uiAlive();
                    },
                    ccgsl::ui::DecodeSource{ "ServerWindow.xaml.cpp 标题栏服务器图标",
                                             ccgsl::ui::decodeFileBaseName(icon) })) {
                TitleBarLogo().Source(bmp);
                TitleBarLogo().Visibility(Visibility::Visible);
            } else {
                TitleBarLogo().Visibility(Visibility::Collapsed);
            }
        } catch (...) {
        }
        // 详情窗口尺寸/位置与主窗口保持一致(每次打开都重新同步,
        // 主窗口被用户调整过大小后,详情窗口跟随最新尺寸)。
        SyncSizeToMainWindow();
        // 窗口图标:使用游戏/核心图标(steam → 游戏图标;mc → 核心
        // Logo;均缺失时回退软件 Logo)。失败静默降级(默认图标)。
        try {
            auto lease = request.acquireLease();
            if (!lease) return;
            const std::string icon = ccgsl::ui::serverIconPathFor(m_serverName);
            if (!icon.empty()) {
                if (const auto aw = AppWindow()) {
                    const std::wstring absIcon =
                        std::filesystem::absolute(ccgsl::utf8ToWide(icon)).wstring();
                    aw.SetIcon(winrt::hstring(absIcon));
                    CCGSL_LOG_INFO("server window icon set: " + ccgsl::wideToUtf8(absIcon));
                }
                // 任务栏图标:直接 WM_SETICON 到 HWND(AppWindow.SetIcon
                // 不更新任务栏,窗口类默认图标优先)。
                if (const auto native = try_as<::IWindowNative>()) {
                    HWND hwnd = nullptr;
                    winrt::check_hresult(native->get_WindowHandle(&hwnd));
                    ccgsl::ui::applyHwndIcon(hwnd, icon, 32);
                }
            } else {
                CCGSL_LOG_WARNING("server window icon missing for: " + m_serverName);
            }
        } catch (...) {
        }
    }

    void ServerWindow::OpenPage(const std::string& tag)
    {
        try {
            const hstring target = winrt::to_hstring(tag);
            for (const auto& menuItem : NavView().MenuItems()) {
                if (const auto item = menuItem.try_as<NavigationViewItem>()) {
                    const auto itemTag = winrt::unbox_value_or<hstring>(item.Tag(), hstring{});
                    if (itemTag == target && item.Visibility() == Visibility::Visible) {
                        NavView().SelectedItem(item);
                        return;
                    }
                }
            }
        } catch (const winrt::hresult_error& e) {
            CCGSL_LOG_ERROR("OpenPage failed (hr=0x"
                            + ccgsl::hresultHex(static_cast<unsigned>(e.code()))
                            + ") tag=" + tag + ": " + winrt::to_string(e.message()));
        } catch (const std::exception& e) {
            CCGSL_LOG_ERROR("OpenPage failed tag=" + tag + ": " + std::string(e.what()));
        } catch (...) {
            CCGSL_LOG_ERROR("OpenPage failed tag=" + tag + ": unknown");
        }
    }

    void ServerWindow::SyncSizeToMainWindow()
    {
        try {
            const HWND mainHwnd = ccgsl::AppBus::instance().mainWindowHandle();
            RECT rc{};
            if (mainHwnd && IsWindow(mainHwnd) && GetWindowRect(mainHwnd, &rc)) {
                if (const auto appWindow = AppWindow()) {
                    const winrt::Windows::Graphics::SizeInt32 size{
                        rc.right - rc.left, rc.bottom - rc.top };
                    appWindow.Resize(size);
                    appWindow.Move(winrt::Windows::Graphics::PointInt32{ rc.left, rc.top });
                    // 同步成功:阻止 Activated 回调再用默认尺寸覆盖本次同步。
                    m_sizedOnce = true;
                    return;
                }
            }
            // 主窗口句柄不可用时回退默认尺寸策略。
            EnsureDefaultSize();
        } catch (...) {
            EnsureDefaultSize();
        }
    }

    void ServerWindow::EnsureDefaultSize()
    {
        if (m_sizedOnce) {
            return;
        }
        m_sizedOnce = true;
        try {
            if (const auto appWindow = AppWindow()) {
                RECT wa{};
                if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) {
                    const int waW = wa.right - wa.left;
                    const int waH = wa.bottom - wa.top;
                    // 概览页信息三栏含日历,需要更高的默认窗口(85% 工作区)。
                    const auto size = ccgsl::ui::defaultWindowSize(
                        waW, waH, static_cast<double>(ccgsl::ui::kServerWindowHeightNumerator)
                                      / ccgsl::ui::kServerWindowHeightDenominator);
                    appWindow.Resize(size);
                    appWindow.Move(ccgsl::ui::centeredOrigin(wa.left, wa.top, waW, waH, size));
                }
            }
        } catch (...) {
        }
    }

    void ServerWindow::ApplyTag(const std::string& tag)
    {
        const auto request = m_owner->snapshot();
        if (!request.current()) return;
        if (!m_mcFeatures && (tag == "files" || tag == "scheduler"
            || tag == "ai" || tag == "settings")) return;
        if (tag == m_currentTag) return;
        m_currentTag = tag;
        // A throwing page ctor must never escape a XAML event handler
        // (uncaught -> fail-fast -> the whole app dies). Fall back to a
        // readable error page instead.
        try {
            // tag → 页面工厂注册表见 ui/PageRegistry(单一实现)。
            const auto factories = ccgsl::ui::serverPageFactories(m_owner);
            const auto it = factories.find(tag);
            if (it != factories.end()) {
                ContentFrame().Content(it->second());
                // 新子页面挂载后立即应用语言遍历替换(静态 XAML 文案)。
                if (const auto content = ContentFrame().Content().try_as<Microsoft::UI::Xaml::DependencyObject>()) {
                    ccgsl::ui::applyLanguageToTree(content);
                }
            }
            // 子页面切换入场动画(下一 UI tick 执行,确保页面已挂载)。
            const auto weak = get_weak();
            ccgsl::AppBus::instance().dispatch([weak, tag, request]() {
                if (!request.current()) return;
                if (const auto strong = weak.get()) {
                    if (tag != strong.get()->m_currentTag) {
                        return;
                    }
                    if (const auto content = strong.get()->ContentFrame().Content()) {
                        if (const auto root = content.try_as<Microsoft::UI::Xaml::FrameworkElement>()) {
                            ccgsl::ui::animatePageEntrance(root);
                        }
                    }
                }
            });
        } catch (const winrt::hresult_error& e) {
            const std::string hr = ccgsl::hresultHex(static_cast<unsigned>(e.code()));
            CCGSL_LOG_ERROR("server window page failed (hr=0x" + hr
                            + "): " + winrt::to_string(e.message()));
            m_currentTag.clear();
            ContentFrame().Content(makeErrorPage(L"页面加载失败 (0x" + ccgsl::utf8ToWide(hr)
                                                + L")\n" + e.message().c_str()));
        } catch (const std::exception& e) {
            CCGSL_LOG_ERROR("server window page failed: " + std::string(e.what()));
            m_currentTag.clear();
            ContentFrame().Content(makeErrorPage(L"页面加载失败\n" + ccgsl::utf8ToWide(e.what())));
        } catch (...) {
            CCGSL_LOG_ERROR("server window page failed: unknown");
            m_currentTag.clear();
            ContentFrame().Content(makeErrorPage(L"页面加载失败（未知错误）"));
        }
    }

    void ServerWindow::NavView_SelectionChanged(
        NavigationView const&, NavigationViewSelectionChangedEventArgs const& args)
    {
        if (const auto item = args.SelectedItemContainer().try_as<NavigationViewItem>()) {
            const auto tag = winrt::unbox_value_or<hstring>(item.Tag(), hstring{});
            if (!tag.empty()) {
                // Defer page creation out of the input-synchronous dispatch:
                // constructing a XAML page inside the click event can
                // fail-fast the whole app (RPC_E_CANNOT_MAKE_CALL).
                const std::string tagStr = winrt::to_string(tag);
                const auto weak = get_weak();
                const auto request = m_owner->snapshot();
                ccgsl::AppBus::instance().dispatch([weak, tagStr, request]() {
                    if (!request.current()) return;
                    if (const auto strong = weak.get()) {
                        strong.get()->ApplyTag(tagStr);
                    }
                });
            }
        }
    }
}
