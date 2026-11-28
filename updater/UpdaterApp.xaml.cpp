// CCGSLUpdater.exe - WinUI 3 更新器(安装阶段)。
//
// 主程序退出后,由它把 <staging>\new 覆盖到应用目录并重启 CCGSL。
//
// 用法: CCGSLUpdater.exe <stagingDir> <targetDir> [parentPid]
//
#include "pch.h"
#include "UpdaterApp.xaml.h"

// 受保护目录清单 + 退出码协议(都与执行体 CCGSLApply 共用同一份)。
#include "UpdateProtectedPaths.h"
#include "UpdateExitCodes.h"
#if __has_include("UpdaterApp.g.cpp")
#include "UpdaterApp.g.cpp"
#endif

#include <shellapi.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

namespace winrt::CCGSLUpdater::implementation
{
    namespace {

    // 退出码协议在 updater/UpdateExitCodes.h(与执行体 CCGSLApply **同一份**)——
    // 原来这里抄了一份、名字还与执行体不同(smell-check B6/F-631)。
    // 注意:今天**没有**任何进程读取更新器的退出码(主程序只 CreateProcessW 就返回),
    // 旧注释"主程序按此判断是否提示重试"与事实不符。

    // 等待父进程退出(同步句柄)/ 无父进程时的固定等待。
    constexpr DWORD kWaitParentMs = 30000;
    constexpr DWORD kWaitNoParentMs = 4000;
    // 安装失败提示停留时间 / 启动新版本前的短暂延迟。
    constexpr DWORD kFailDisplayMs = 4000;
    constexpr DWORD kLaunchDelayMs = 900;

    // 窗口逻辑尺寸(物理像素 = 逻辑 × DPI 缩放)与基准 DPI。
    constexpr int kWindowLogicalW = 520;
    constexpr int kWindowLogicalH = 280;
    constexpr double kBaseDpi = 96.0;

    struct UpdateArgs {
        std::wstring staging;
        std::wstring target;
        DWORD parentPid = 0;
    };

    // 单次复制:失败时由调用方按 isLockError 决定跳过还是中止。
    // 不做重试——被锁文件 = 更新器自己加载的运行时(内容不变,跳过无害),
    // 逐个重试会把几十个 DLL 拖成几十秒。
    bool copyFileOnce(const std::wstring& from, const std::wstring& to)
    {
        return CopyFileW(from.c_str(), to.c_str(), FALSE) != FALSE;
    }

    bool isLockError()
    {
        const DWORD err = GetLastError();
        return err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION
            || err == ERROR_LOCK_VIOLATION || err == ERROR_USER_MAPPED_FILE;
    }

    // 解析命令行 <stagingDir> <targetDir> [parentPid];参数缺失直接退出。
    UpdateArgs parseUpdateArgs()
    {
        UpdateArgs args;
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv && argc >= 3) {
            args.staging = argv[1];
            args.target = argv[2];
            if (argc >= 4) {
                args.parentPid = static_cast<DWORD>(_wtoi(argv[3]));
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
        return args;
    }

    // 更新窗口 UI;工作线程需要更新的控件随结构返回。
    struct UpdateUi {
        Window window;
        TextBlock detail;
        ProgressBar bar;
    };

    UpdateUi buildUpdateWindow()
    {
        UpdateUi ui;
        ui.window.Title(L"CCGSL 更新");

        Grid root;
        root.Padding(ThicknessHelper::FromLengths(24, 20, 24, 20));
        StackPanel panel;
        panel.Spacing(10);
        TextBlock title;
        title.Text(L"正在安装更新");
        title.FontSize(20);
        title.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        panel.Children().Append(title);
        ui.detail.Text(L"正在准备…");
        ui.detail.Opacity(0.8);
        ui.detail.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(ui.detail);
        ui.bar.Minimum(0);
        ui.bar.Maximum(100);
        ui.bar.Value(0);
        ui.bar.Height(6);
        panel.Children().Append(ui.bar);
        TextBlock note;
        note.Text(L"安装完成后将自动启动新版,请勿关闭电脑。");
        note.FontSize(12);
        note.Opacity(0.6);
        note.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(note);
        root.Children().Append(panel);
        ui.window.Content(root);
        return ui;
    }

    // 设置窗口图标(标题栏 + 任务栏,使用 CCGSL 主 Logo)并按显示器 DPI 缩放
    // 窗口尺寸——AppWindow 的 Move/Resize 使用物理像素,固定 520×280 逻辑
    // 尺寸在高 DPI 下只有 320×153 逻辑尺寸,内容被遮挡。
    void applyWindowIconAndSize(const Window& window, const std::wstring& logoPath)
    {
        try {
            const auto aw = window.AppWindow();
            if (!aw) {
                return;
            }
            HWND hwnd = nullptr;
            double scale = 1.0;
            if (const auto native = window.try_as<::IWindowNative>()) {
                native->get_WindowHandle(&hwnd);
            }
            if (hwnd) {
                scale = GetDpiForWindow(hwnd) / kBaseDpi;
            }
            const bool hasLogo =
                GetFileAttributesW(logoPath.c_str()) != INVALID_FILE_ATTRIBUTES;
            if (hwnd && hasLogo) {
                if (const HICON hicon = static_cast<HICON>(LoadImageW(
                        nullptr, logoPath.c_str(), IMAGE_ICON, 0, 0, LR_LOADFROMFILE))) {
                    SendMessageW(hwnd, WM_SETICON, ICON_BIG,
                                 reinterpret_cast<LPARAM>(hicon));
                    SendMessageW(hwnd, WM_SETICON, ICON_SMALL,
                                 reinterpret_cast<LPARAM>(hicon));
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
            aw.Move(winrt::Windows::Graphics::PointInt32{
                wr.X + (wr.Width - w) / 2, wr.Y + (wr.Height - h) / 2 });
            aw.Resize(winrt::Windows::Graphics::SizeInt32{ w, h });
        } catch (...) {
        }
    }

    // 受保护目录:更新绝不触碰用户数据(Servers/ 服务器目录、serverconfig/
    // 每服务器配置、CCGSL/ 应用数据)。新包即使误带这些目录也一律跳过。
    // 清单与判定本体在 updater/UpdateProtectedPaths.h(与执行体 CCGSLApply
    // **同一份**)—— 原来这里抄了一份,漏改任一份都会删用户数据
    // (smell-check B6/F-631)。

    // ---- 安装阶段 ---------------------------------------------------------
    //
    // 真正替换文件的**不是**本进程,而是 CCGSLApply.exe(纯 Win32,见
    // apply/ApplyMain.cpp)。原因:本进程是 WinUI 程序,启动即加载/映射同目录的
    // Microsoft.ui.xaml.dll、Microsoft.WindowsAppRuntime.dll 与 resources.pri,
    // 覆盖这些文件必然失败;把这种失败当成"版本固定、内容不变,跳过无害"静默
    // 略过,就会漏掉 1.8→3.2 的运行时替换,装出"新 exe + 旧运行时"的混合
    // 安装 —— 启动数秒后 0xC000027B / 0xC0000005 闪退的来源。
    //
    // 本进程只显示进度并交接;执行体不加载任何 WinUI 组件,等主程序与更新器
    // 都退出后才动手,因此能真正完成替换,并按新包内容清理旧文件。

    constexpr DWORD kHandoffDisplayMs = 1200;

    std::string narrow(const std::wstring& w)
    {
        if (w.empty()) {
            return std::string();
        }
        const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                          nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n,
                            nullptr, nullptr);
        return out;
    }

    void updaterLog(const std::wstring& target, const std::string& line)
    {
        try {
            const std::wstring dir = target + L"\\CCGSL\\Logs";
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(dir), ec);
            SYSTEMTIME st{};
            GetLocalTime(&st);
            char stamp[32]{};
            std::snprintf(stamp, sizeof(stamp), "%04d-%02d-%02d %02d:%02d:%02d ", st.wYear,
                          st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            std::ofstream f(std::filesystem::path(dir + L"\\updater.log"),
                            std::ios::binary | std::ios::app);
            if (f) {
                f << stamp << line << "\r\n";
            }
        } catch (...) {
        }
    }

    // 大小相同 = 内容未变,跳过确实无害。把**所有**锁错误都当成这种情况,
    // 就会造成混合安装。
    bool sameSize(const std::wstring& a, const std::wstring& b)
    {
        WIN32_FILE_ATTRIBUTE_DATA fa{}, fb{};
        if (!GetFileAttributesExW(a.c_str(), GetFileExInfoStandard, &fa)) {
            return false;
        }
        if (!GetFileAttributesExW(b.c_str(), GetFileExInfoStandard, &fb)) {
            return false;
        }
        return fa.nFileSizeHigh == fb.nFileSizeHigh && fa.nFileSizeLow == fb.nFileSizeLow;
    }

    // 启动执行体:优先用**新包**里的那份(它一定是最新的,且不在运行状态),
    // 退回安装目录里的旧份。参数: <staging> <target> <主程序pid> <更新器pid>。
    bool launchApplyHelper(const UpdateArgs& args)
    {
        const std::wstring candidates[] = { args.staging + L"\\new\\CCGSLApply.exe",
                                            args.target + L"\\CCGSLApply.exe" };
        for (const auto& helper : candidates) {
            if (GetFileAttributesW(helper.c_str()) == INVALID_FILE_ATTRIBUTES) {
                continue;
            }
            std::wstring cmd = L"\"" + helper + L"\" \"" + args.staging + L"\" \"" + args.target
                + L"\" " + std::to_wstring(args.parentPid) + L" "
                + std::to_wstring(GetCurrentProcessId());
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            std::vector<wchar_t> buf(cmd.begin(), cmd.end());
            buf.push_back(L'\0');
            const BOOL ok = CreateProcessW(helper.c_str(), buf.data(), nullptr, nullptr, FALSE,
                                           CREATE_NO_WINDOW, nullptr, args.target.c_str(), &si, &pi);
            if (ok) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                updaterLog(args.target, "updater: handed off to " + narrow(helper));
                return true;
            }
            updaterLog(args.target, "updater: 启动执行体失败,改试下一处");
        }
        return false;
    }

    // 执行体缺失时(极老的新包)的就地回退:仍然不再静默跳过内容不同的文件。
    void legacyInstall(const UpdateArgs& args,
                       const Microsoft::UI::Dispatching::DispatcherQueue& dq,
                       const TextBlock& detail, const ProgressBar& bar)
    {
        const auto setText = [&](const std::wstring& text) {
            dq.TryEnqueue(Microsoft::UI::Dispatching::DispatcherQueueHandler(
                [detail, text]() { detail.Text(text); }));
        };
        if (args.parentPid) {
            const HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, args.parentPid);
            if (h) {
                WaitForSingleObject(h, kWaitParentMs);
                CloseHandle(h);
            }
        } else {
            Sleep(kWaitNoParentMs);
        }
        std::vector<std::wstring> dirs;
        std::vector<std::wstring> files;
        {
            std::error_code ec;
            const std::wstring src = args.staging + L"\\new";
            for (auto it = std::filesystem::recursive_directory_iterator(src, ec);
                 it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
                if (ec) {
                    break;
                }
                const auto rel = std::filesystem::relative(it->path(), src, ec);
                if (ec) {
                    break;
                }
                const std::wstring relW = rel.wstring();
                if (ccgsl_update::isProtectedTop(relW)) {
                    it.disable_recursion_pending();
                    continue;
                }
                std::error_code ec2;
                if (it->is_directory(ec2)) {
                    dirs.push_back(relW);
                } else {
                    files.push_back(relW);
                }
            }
        }
        bool ok = files.size() > 0;
        size_t skipped = 0;
        std::wstring blocked;
        if (ok) {
            for (const auto& d : dirs) {
                CreateDirectoryW((args.target + L"\\" + d).c_str(), nullptr);
            }
            size_t done = 0;
            for (const auto& f : files) {
                const std::wstring from = args.staging + L"\\new\\" + f;
                const std::wstring to = args.target + L"\\" + f;
                if (!copyFileOnce(from, to)) {
                    if (isLockError() && sameSize(from, to)) {
                        ++skipped; // 内容确实没变
                    } else {
                        ok = false;
                        blocked = f;
                        break;
                    }
                }
                ++done;
                dq.TryEnqueue(Microsoft::UI::Dispatching::DispatcherQueueHandler(
                    [bar, done, total = files.size()]() {
                        bar.Maximum(static_cast<double>(total));
                        bar.Value(static_cast<double>(done));
                    }));
            }
        }
        if (ok) {
            setText(L"安装完成,正在启动…");
            ShellExecuteW(nullptr, L"open", (args.target + L"\\CCGSL.exe").c_str(), nullptr,
                          args.target.c_str(), SW_SHOWNORMAL);
            std::error_code ec;
            std::filesystem::remove_all(args.staging, ec);
            Sleep(kLaunchDelayMs);
            ExitProcess(ccgsl_update::kExitOk);
        }
        updaterLog(args.target, "updater: 就地安装失败,被占用文件 = " + narrow(blocked));
        setText(L"更新失败:程序文件被占用,请关闭 CCGSL 与杀毒软件后重试,"
                L"或重新下载完整安装包解压到空目录");
        Sleep(kFailDisplayMs * 2);
        ExitProcess(ccgsl_update::kExitCopyFailed);
    }

    // 安装工作线程:显示进度 → 交接给 CCGSLApply.exe → 本进程退出,
    // 让执行体可以连带替换更新器自己加载的那些文件。
    void runInstallWorker(const UpdateArgs& args,
                          const Microsoft::UI::Dispatching::DispatcherQueue& dq,
                          const TextBlock& detail, const ProgressBar& bar)
    {
        try {
            dq.TryEnqueue(Microsoft::UI::Dispatching::DispatcherQueueHandler([detail]() {
                detail.Text(L"正在应用更新,程序将自动重启…");
            }));
            if (launchApplyHelper(args)) {
                Sleep(kHandoffDisplayMs);
                ExitProcess(ccgsl_update::kExitOk);
            }
            // 新包与安装目录里都没有执行体:退化为就地安装(不再静默跳过)。
            legacyInstall(args, dq, detail, bar);
        } catch (...) {
            ExitProcess(ccgsl_update::kExitCopyFailed);
        }
    }
    } // namespace

    App::App()
    {
        InitializeComponent();
    }

    void App::OnLaunched(LaunchActivatedEventArgs const&)
    {
        const UpdateArgs args = parseUpdateArgs();
        const UpdateUi ui = buildUpdateWindow();

        // 应用目录(图标与更新目标都以 exe 所在目录为锚,与启动 cwd 无关)。
        wchar_t modBuf[MAX_PATH]{};
        std::wstring appDir;
        if (GetModuleFileNameW(nullptr, modBuf, MAX_PATH)) {
            const std::wstring m(modBuf);
            const size_t p = m.find_last_of(L"\\/");
            if (p != std::wstring::npos) {
                appDir = m.substr(0, p);
            }
        }
        const std::wstring logoPath = appDir + L"\\CCGSL\\CoreLogos\\CCGSL.png";

        ui.window.Activate();
        // 激活后再取 HWND(applyWindowIconAndSize 需要窗口句柄与 DPI)。
        const auto dq = ui.window.DispatcherQueue();
        dq.TryEnqueue([window = ui.window, logoPath]() {
            applyWindowIconAndSize(window, logoPath);
        });
        std::thread([args, dq, detail = ui.detail, bar = ui.bar]() {
            runInstallWorker(args, dq, detail, bar);
        }).detach();
    }
}
