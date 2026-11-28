// CCGSLApply.exe —— 更新落地执行体(WinUI 3 界面)。
//
// 与主程序同一套 WinUI 3 控件与视觉风格:进度条 + 阶段文案 + 失败时的 InfoBar。
//
// 硬约束:它必须是"另一个进程",而且必须从新包目录启动:
//   任何 WinUI 程序启动时都会加载/映射**自己所在目录**的 Microsoft.ui.xaml.dll、
//   Microsoft.WindowsAppRuntime.dll 与 *.pri。若它在安装目录里运行,这些文件在
//   它工作期间被锁,覆盖必然失败;把失败当"内容不变"静默跳过就会装出
//   "新 exe + 旧运行时"的混合安装(启动数秒即崩溃且不弹任何错误框)。
//   本程序由更新流程从 <目标>\.update\new\ 启动 —— 那里是新包自己的目录,运行时
//   随新包加载,安装目录里的文件对它零占用,界面照常显示、替换照常完成。
//
// 用法: CCGSLApply.exe <stagingDir> <targetDir> [waitPid ...]
#include "pch.h"
#include "ApplyApp.xaml.h"
#if __has_include("ApplyApp.g.cpp")
#include "ApplyApp.g.cpp"
#endif

#include "ApplyCore.h"
#include "ApplyStrings.h"

#include <shellapi.h>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

namespace winrt::CCGSLApply::implementation
{
    // 界面文案一律经 ccgslapply::tr() 取(表见 ApplyStrings.cpp;语言读主程序的
    // CCGSL_Config.json ⇒ Software.language)。**日志不受影响**:本文件与 ApplyCore.cpp
    // 里所有 logLine(...) 保持中文 —— 那是给排查问题的人看的,不是界面。
    using ccgslapply::tr;

    namespace {

    constexpr int kWindowLogicalW = 560;
    constexpr int kWindowLogicalH = 300;
    constexpr double kBaseDpi = 96.0;
    constexpr DWORD kDoneDisplayMs = 1500;

    struct ApplyArgs {
        std::wstring staging;
        std::wstring target;
        std::vector<DWORD> pids;
        bool runningFromTarget = false;
    };

    // 解析命令行;<staging> <target> 缺失时按用量错误退出。
    ApplyArgs parseApplyArgs()
    {
        ApplyArgs args;
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv && argc >= 3) {
            args.staging = argv[1];
            args.target = argv[2];
            for (int i = 3; i < argc; ++i) {
                args.pids.push_back(static_cast<DWORD>(_wtoi(argv[i])));
            }
        }
        if (argv) {
            LocalFree(argv);
        }
        while (!args.staging.empty() && (args.staging.back() == L'\\' || args.staging.back() == L'/')) {
            args.staging.pop_back();
        }
        while (!args.target.empty() && (args.target.back() == L'\\' || args.target.back() == L'/')) {
            args.target.pop_back();
        }
        if (args.staging.empty() || args.target.empty()) {
            ExitProcess(ccgsl_update::kExitUsage);
        }
        // 从安装目录直接运行(手动双击)时,自己就锁着要替换的文件 —— 如实提示,
        // 不装作一切正常。
        wchar_t mod[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, mod, MAX_PATH)) {
            std::wstring dir(mod);
            const size_t p = dir.find_last_of(L"\\/");
            if (p != std::wstring::npos) {
                dir = dir.substr(0, p);
            }
            std::wstring a = dir;
            std::wstring b = args.target;
            for (auto& c : a) { if (c >= L'A' && c <= L'Z') c = c - L'A' + L'a'; }
            for (auto& c : b) { if (c >= L'A' && c <= L'Z') c = c - L'A' + L'a'; }
            args.runningFromTarget = (a == b);
        }
        return args;
    }

    // 窗口图标(主程序 Logo)与按显示器 DPI 缩放尺寸。
    void applyWindowIconAndSize(const Window& window, const std::wstring& logoPath, int themeMode)
    {
        try {
            const auto aw = window.AppWindow();
            if (!aw) {
                return;
            }
            // 标题栏默认跟随系统主题,不跟随内容:显式对齐,免得深色内容配一条
            // 白色标题栏。
            if (themeMode == 0 || themeMode == 1) {
                const bool dark = (themeMode == 1);
                const winrt::Windows::UI::Color bg =
                    dark ? winrt::Windows::UI::ColorHelper::FromArgb(255, 32, 32, 32)
                         : winrt::Windows::UI::ColorHelper::FromArgb(255, 243, 243, 243);
                const winrt::Windows::UI::Color fg =
                    dark ? winrt::Windows::UI::ColorHelper::FromArgb(255, 255, 255, 255)
                         : winrt::Windows::UI::ColorHelper::FromArgb(255, 0, 0, 0);
                if (const auto tb = aw.TitleBar()) {
                    tb.BackgroundColor(bg);
                    tb.ForegroundColor(fg);
                    tb.ButtonBackgroundColor(bg);
                    tb.ButtonForegroundColor(fg);
                    tb.ButtonHoverBackgroundColor(
                        dark ? winrt::Windows::UI::ColorHelper::FromArgb(255, 58, 58, 58)
                             : winrt::Windows::UI::ColorHelper::FromArgb(255, 229, 229, 229));
                    tb.ButtonHoverForegroundColor(fg);
                }
            }
            HWND hwnd = nullptr;
            double scale = 1.0;
            if (const auto native = window.try_as<::IWindowNative>()) {
                native->get_WindowHandle(&hwnd);
            }
            if (hwnd) {
                scale = GetDpiForWindow(hwnd) / kBaseDpi;
            }
            const bool hasLogo = GetFileAttributesW(logoPath.c_str()) != INVALID_FILE_ATTRIBUTES;
            if (hwnd && hasLogo) {
                if (const HICON hicon = static_cast<HICON>(LoadImageW(
                        nullptr, logoPath.c_str(), IMAGE_ICON, 0, 0, LR_LOADFROMFILE))) {
                    SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hicon));
                    SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hicon));
                }
            }
            if (hasLogo) {
                try {
                    aw.SetIcon(hstring(logoPath));
                } catch (...) {
                }
            }
            const auto area = Microsoft::UI::Windowing::DisplayArea::GetFromWindowId(
                aw.Id(), Microsoft::UI::Windowing::DisplayAreaFallback::Nearest);
            const auto wr = area.WorkArea();
            const int w = static_cast<int>(kWindowLogicalW * scale);
            const int h = static_cast<int>(kWindowLogicalH * scale);
            aw.Move(winrt::Windows::Graphics::PointInt32{ wr.X + (wr.Width - w) / 2,
                                                          wr.Y + (wr.Height - h) / 2 });
            aw.Resize(winrt::Windows::Graphics::SizeInt32{ w, h });
        } catch (...) {
        }
    }

    // 更新界面:与主程序一致的一套 WinUI 3 控件。
    struct ApplyUi {
        Window window;
        StackPanel panel;
        TextBlock headline;
        TextBlock detail;
        ProgressBar bar;
        InfoBar info;
        Button closeButton;
        Button openLogButton;
    };

    ApplyUi buildUi(const std::wstring& logDir, int themeMode)
    {
        ApplyUi ui;
        ui.window.Title(tr(L"CCGSL 更新"));

        Grid root;
        root.Padding(ThicknessHelper::FromLengths(28, 24, 28, 24));
        // 显式给出主题背景:只设元素主题时文字会跟随深色变白,而窗口背景仍是
        // 浅色 —— 白字白底,整个窗口内容等于消失。主题本身在 OnLaunched
        // 里通过 Application.RequestedTheme 设置。
        if (themeMode == 0 || themeMode == 1) {
            root.RequestedTheme(themeMode == 1 ? ElementTheme::Dark : ElementTheme::Light);
        }
        try {
            // 明确指定主题时直接给出对应的窗口底色(与 WinUI 的
            // SolidBackgroundFillColorBase 一致),避免"文字跟主题、背景跟系统"的
            // 错配(深色下会出现整片白字白底);跟随系统时才走主题资源。
            Microsoft::UI::Xaml::Media::Brush bg{ nullptr };
            if (themeMode == 1) {
                bg = Microsoft::UI::Xaml::Media::SolidColorBrush(
                    winrt::Windows::UI::ColorHelper::FromArgb(255, 32, 32, 32));
            } else if (themeMode == 0) {
                bg = Microsoft::UI::Xaml::Media::SolidColorBrush(
                    winrt::Windows::UI::ColorHelper::FromArgb(255, 243, 243, 243));
            } else {
                bg = Application::Current()
                         .Resources()
                         .Lookup(box_value(L"SolidBackgroundFillColorBaseBrush"))
                         .try_as<Microsoft::UI::Xaml::Media::Brush>();
            }
            if (bg) {
                root.Background(bg);
            }
        } catch (...) {
        }
        StackPanel panel;
        panel.Spacing(14);
        ui.panel = panel;

        ui.headline.Text(tr(L"正在更新 CCGSL"));
        ui.headline.FontSize(22);
        ui.headline.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        panel.Children().Append(ui.headline);

        ui.detail.Text(tr(L"正在准备…"));
        ui.detail.Opacity(0.8);
        ui.detail.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(ui.detail);

        ui.bar.Minimum(0);
        ui.bar.Maximum(100);
        ui.bar.Value(0);
        ui.bar.Height(6);
        ui.bar.CornerRadius(CornerRadiusHelper::FromUniformRadius(3));
        panel.Children().Append(ui.bar);

        TextBlock note;
        note.Text(tr(L"更新期间请勿关闭电脑。更新完成后 CCGSL 会自动启动。"));
        note.FontSize(12);
        note.Opacity(0.6);
        note.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(note);

        // InfoBar 不预先放进布局:关闭状态的 InfoBar 会在底部留下一条分隔线。
        // 需要提示时才插入(见 showInfo)。
        ui.info.Severity(InfoBarSeverity::Error);
        ui.info.IsClosable(false);

        StackPanel actions;
        actions.Orientation(Orientation::Horizontal);
        actions.Spacing(10);
        ui.openLogButton.Content(box_value(hstring(tr(L"打开日志文件夹"))));
        ui.openLogButton.Visibility(Visibility::Collapsed);
        ui.openLogButton.Click([logDir](auto const&, auto const&) {
            ShellExecuteW(nullptr, L"open", logDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        });
        actions.Children().Append(ui.openLogButton);
        ui.closeButton.Content(box_value(hstring(tr(L"关闭"))));
        ui.closeButton.Visibility(Visibility::Collapsed);
        ui.closeButton.Click([](auto const&, auto const&) { ExitProcess(ccgsl_update::kExitCopyFailed); });
        actions.Children().Append(ui.closeButton);
        panel.Children().Append(actions);

        root.Children().Append(panel);
        ui.window.Content(root);
        return ui;
    }

    // 需要提示时才把 InfoBar 插进布局并展开。
    void showInfo(const ApplyUi& ui, InfoBarSeverity severity, const std::wstring& title,
                  const std::wstring& message)
    {
        try {
            if (!ui.info.Parent()) {
                ui.panel.Children().Append(ui.info);
            }
            ui.info.Severity(severity);
            ui.info.Title(title);
            ui.info.Message(message);
            ui.info.IsOpen(true);
        } catch (...) {
        }
    }

    } // namespace

    App::App()
    {
        // 主题必须在建窗口/内容之前定下来:在 OnLaunched 里设
        // Application.RequestedTheme 会被忽略(深色配置下窗口仍是浅色)。
        const ApplyArgs args = parseApplyArgs();
        m_themeMode = ccgslapply::readThemeMode(args.target);
        // 界面语言同理:必须在**任何** tr() 之前定下来,而且只在这里写一次 ——
        // 之后 runApply 的工作线程只读它,所以不需要加锁。
        // 来源与主程序同一个键:<target>\CCGSL\CCGSL_Config.json 的 Software.language
        // (读不到 = 中文)。注意这里读的是**旧安装目录**的配置,正是用户当前的语言。
        ccgslapply::setLanguageFromConfig(args.target);
        try {
            if (m_themeMode == 0) {
                Application::Current().RequestedTheme(ApplicationTheme::Light);
            } else if (m_themeMode == 1) {
                Application::Current().RequestedTheme(ApplicationTheme::Dark);
            }
        } catch (...) {
        }
        InitializeComponent();
    }

    void App::OnLaunched(LaunchActivatedEventArgs const&)
    {
        const ApplyArgs args = parseApplyArgs();
        // 跟随主程序的主题设置(读不到就用系统主题)。必须在建界面之前设置:
        // 运行期只改元素主题会让文字与窗口背景分属两个主题(白字白底)。
        const int themeMode = m_themeMode;   // 已在构造函数里设定
        const std::wstring logoPath = args.target + L"\\CCGSL\\CoreLogos\\CCGSL.png";
        const std::wstring logDir = args.target + L"\\CCGSL\\Logs";
        ApplyUi ui = buildUi(logDir, themeMode);

        ui.window.Activate();
        const auto dq = ui.window.DispatcherQueue();
        dq.TryEnqueue([window = ui.window, logoPath, themeMode]() {
            applyWindowIconAndSize(window, logoPath, themeMode);
        });

        if (args.runningFromTarget) {
            showInfo(ui, InfoBarSeverity::Warning, tr(L"提示"),
                     tr(L"当前是从安装目录直接运行的更新程序。个别正在被占用的文件可能无法替换,"
                        L"建议改用软件内的「检查更新」。"));
        }

        ccgslapply::Options options;
        options.staging = args.staging;
        options.target = args.target;
        options.waitPids = args.pids;
        options.runningFromTarget = args.runningFromTarget;

        const auto headline = ui.headline;
        const auto detail = ui.detail;
        const auto bar = ui.bar;
        const auto info = ui.info;
        const auto panel = ui.panel;
        const auto closeButton = ui.closeButton;
        const auto openLogButton = ui.openLogButton;

        std::thread([options, dq, headline, detail, bar, info, panel, closeButton, openLogButton]() {
            const UINT code = ccgslapply::runApply(
                options, [dq, headline, detail, bar, info, panel](const ccgslapply::Progress& p) {
                    dq.TryEnqueue([headline, detail, bar, info, panel, p]() {
                        try {
                            switch (p.phase) {
                            case ccgslapply::Phase::Waiting:
                                headline.Text(tr(L"正在更新 CCGSL"));
                                bar.IsIndeterminate(true);
                                break;
                            case ccgslapply::Phase::Copying:
                                headline.Text(tr(L"正在替换程序文件"));
                                bar.IsIndeterminate(false);
                                bar.Value(static_cast<double>(p.percent));
                                break;
                            case ccgslapply::Phase::Pruning:
                            case ccgslapply::Phase::Verifying:
                            case ccgslapply::Phase::Launching:
                                bar.IsIndeterminate(true);
                                break;
                            case ccgslapply::Phase::Done:
                                headline.Text(tr(L"更新完成"));
                                bar.IsIndeterminate(false);
                                bar.Value(100);
                                break;
                            case ccgslapply::Phase::Failed:
                                headline.Text(tr(L"更新未完成"));
                                bar.IsIndeterminate(false);
                                if (!info.Parent()) {
                                    panel.Children().Append(info);
                                }
                                info.Severity(InfoBarSeverity::Error);
                                info.Title(tr(L"更新失败"));
                                info.Message(p.error.empty() ? p.detail : p.error);
                                info.IsOpen(true);
                                break;
                            }
                            if (!p.detail.empty()) {
                                detail.Text(p.detail);
                            }
                        } catch (...) {
                        }
                    });
                });

            if (code == ccgsl_update::kExitOk) {
                Sleep(kDoneDisplayMs);
                ExitProcess(ccgsl_update::kExitOk);
            }
            // 失败时把窗口留在屏幕上,让用户看清原因再自己关掉。
            dq.TryEnqueue([closeButton, openLogButton]() {
                closeButton.Visibility(Visibility::Visible);
                openLogButton.Visibility(Visibility::Visible);
            });
        }).detach();
    }
}
