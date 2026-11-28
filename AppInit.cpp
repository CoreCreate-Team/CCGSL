#include "pch.h"
#include "App.xaml.h"
#include "MainWindow.xaml.h"

#include <microsoft.ui.xaml.window.h>

#include <dbghelp.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>
#include <shellapi.h>
#include <tlhelp32.h>

#include "core/CCGSLAssetRepo.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLDownloadEntries.h"
#include "core/CCGSLDownloadTask.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLFolderImport.h"
#include "core/CCGSLSystemInfo.h"
#include "core/CCGSLForgeInstaller.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLMcpServer.h"
#include "core/CCGSLProbe.h"
#include "core/CCGSLRconClient.h"
#include "core/CCGSLScheduler.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerManagerUtils.h"
#include "core/CCGSLServerProcess.h"
#include "core/CCGSLZipUtils.h"
#include "ui/ActionGuard.h"
#include "ui/DecodeQueueStats.h"
#include "ui/AppBus.h"
#include "ui/IconUtils.h"
#include "ui/WindowLayout.h"
#include "ui/WindowSizing.h"

using namespace winrt;
using namespace Microsoft::UI::Xaml;

#include "AppCrashDetail.h"

#include "core/CCGSLCrashReporter.h"

namespace winrt::CCGSL::implementation
{
    void App::initSingleInstanceGuard()
    {
        // MCP stdio 不建窗口；普通 GUI 通过系统级互斥体保持单实例。
        if (isHeadlessMode()) {
            return;
        }
        {
            static HANDLE s_instanceMutex = nullptr;
            HANDLE m = CreateMutexW(nullptr, FALSE,
                                    L"Global\\CoreCreateGameServerLauncher_SingleInstance");
            if (!m) {
                m = CreateMutexW(nullptr, FALSE,
                                 L"Local\\CoreCreateGameServerLauncher_SingleInstance");
            }
            if (m && GetLastError() == ERROR_ALREADY_EXISTS) {
                CloseHandle(m);
                MessageBoxW(nullptr,
                            L"CCGSL 已经在运行。\n\n同一台计算机上同时只能运行一个 CCGSL 实例。\n"
                            L"请使用已经打开的 CCGSL 窗口;如需重新启动,请先退出当前实例。",
                            L"CCGSL 已在运行",
                            MB_OK | MB_ICONINFORMATION);
                ExitProcess(0);
            }
            if (m) {
                s_instanceMutex = m; // 保持存活至进程结束,占住单实例锁
            }
        }
    }

    void App::initCrashReporting()
    {
        // 崩溃前错误弹窗自处理:抑制系统 WER 弹窗(SEM_NOGPFAULTERRORBOX),
        // 避免我们的错误弹窗之后又出现「程序已停止工作」。
        SetErrorMode(SetErrorMode(0) | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);

        installCrashFilter();
        // 终结器不在本函数注册:std::set_terminate 是**替换**而非链式,而全进程
        // 还要在 initVectoredCrashCapture()(App 构造里紧接着调用)装一份更完整的
        // ——两份并存时只有后者生效,先装那份写的文件名就永远不会出现。
    }

    void App::initVectoredCrashCapture()
    {
        // VEH crash capture: records EVERY exception of interest (capped),
        // so the final entry in veh.log is the one that actually killed the
        // app even when earlier first-chance exceptions were caught.
        // 硬故障(AV/栈溢出/除零等)在 UI 线程上会被 XAML 的 __except 拦截,
        // 未经未处理异常过滤器进程就退出 —— 因此在 VEH(第一机会)里
        // 弹错误弹窗:即使异常随后被处理,弹窗也保证了「崩溃闪退前
        // 展示错误信息」;弹窗全局只弹一次,避免重复打扰。
        static LONG(WINAPI* s_veh)(PEXCEPTION_POINTERS) = nullptr;
        if (!s_veh) {
            s_veh = [](PEXCEPTION_POINTERS ep) -> LONG {
                const DWORD code = ep->ExceptionRecord->ExceptionCode;
                const bool interesting = isInterestingCrashCode(code);
                if (!interesting) {
                    return EXCEPTION_CONTINUE_SEARCH;
                }
                // 硬故障:无论是否会被上层处理,先弹错误弹窗(阻塞,
                // 等用户确认后再继续派发)。
                const bool fatalFault = isFatalFaultCode(code);
                if (fatalFault) {
                    void* fframes[32];
                    const USHORT fn = CaptureStackBackTrace(0, 32, fframes, nullptr);
                    // 严重问题探针:硬故障(AV/栈溢出/fail-fast)在 UI 线程上会被
                    // XAML 的 __except 拦下,**走不到未处理异常过滤器**,所以
                    // 上报必须挂在这里 —— 否则最典型的一类崩溃(实测
                    // --crash-test 的空指针写)在 issues 里完全看不见。
                    // 内部按"同码 3 秒内只记一次"去重,避免 VEH 与 crashFilter
                    // 同时命中时产生两条记录。
                    ccgsl::crashreport::onFatalFault(
                        code, std::string("硬故障(第一机会异常): ")
                                  + ccgsl::wideToUtf8(std::wstring(friendlyExceptionName(code))));
                    showCrashDialog({ friendlyExceptionName(code), code,
                                      ep->ExceptionRecord->ExceptionAddress,
                                      nullptr, fframes, fn });
                }
                if (!ccgsl::CCGSLLogger::instance().enabled()) {
                    return EXCEPTION_CONTINUE_SEARCH; // 开发模式关闭:不落盘
                }
                static std::atomic<unsigned long> count{ 0 };
                if (count.fetch_add(1) >= 256) {
                    return EXCEPTION_CONTINUE_SEARCH; // keep the log bounded
                }
                void* frames[32];
                const USHORT n = CaptureStackBackTrace(0, 32, frames, nullptr);
                FILE* f = nullptr;
                _wfopen_s(&f, L"CCGSL\\veh.log", L"a");
                if (f) {
                    fprintf(f, "veh t=%lu code=0x%08lX rip=%p\n",
                            GetTickCount(),
                            static_cast<unsigned long>(code),
                            reinterpret_cast<void*>(static_cast<uintptr_t>(ep->ContextRecord->Rip)));
                    // 崩前最后完成到哪一步(取证埋点的全局阶段标记)。
                    fprintf(f, "  last-stage: %s\n", ccgsl::probeLastStage().c_str());
                    if (code == 0xC0000005 && ep->ExceptionRecord->NumberParameters >= 2) {
                        fprintf(f, "  AV addr=%p access=%lu\n",
                                reinterpret_cast<void*>(static_cast<uintptr_t>(ep->ExceptionRecord->ExceptionInformation[1])),
                                static_cast<unsigned long>(ep->ExceptionRecord->ExceptionInformation[0]));
                    }
                    for (USHORT i = 0; i < n; ++i) {
                        fprintf(f, "  %p\n", frames[i]);
                    }
                    fclose(f);
                }
                // Always keep the MOST RECENT exception in a separate file,
                // so the final exception before a crash is never lost even
                // when the main log hits its cap.
                FILE* g = nullptr;
                _wfopen_s(&g, L"CCGSL\\veh-last.log", L"w");
                if (g) {
                    fprintf(g, "veh t=%lu code=0x%08lX rip=%p\n",
                            GetTickCount(),
                            static_cast<unsigned long>(code),
                            reinterpret_cast<void*>(static_cast<uintptr_t>(ep->ContextRecord->Rip)));
                    // 崩前最后完成到哪一步:这一行让 veh-last.log 不必再靠时间戳猜。
                    fprintf(g, "  last-stage: %s\n", ccgsl::probeLastStage().c_str());
                    if (code == 0xC0000005 && ep->ExceptionRecord->NumberParameters >= 2) {
                        fprintf(g, "  AV addr=%p access=%lu\n",
                                reinterpret_cast<void*>(static_cast<uintptr_t>(ep->ExceptionRecord->ExceptionInformation[1])),
                                static_cast<unsigned long>(ep->ExceptionRecord->ExceptionInformation[0]));
                    }
                    for (USHORT i = 0; i < n; ++i) {
                        fprintf(g, "  %p\n", frames[i]);
                    }
                    fclose(g);
                }
                return EXCEPTION_CONTINUE_SEARCH;
            };
            AddVectoredExceptionHandler(1, s_veh);
        }
        // Fatal-termination capture: std::terminate / unhandled SEH paths.
        // 未处理 SEH 由 crashFilter(启动早期 + OnLaunched 末尾两次安装,
        // 对抗 XAML 覆盖)处理;这里补 std::terminate 的落盘与弹窗。
        // 全进程唯一的 std::set_terminate 注册点:两份处理器并存时只有后装的生效。
        {
            static bool terminateHookInstalled = false;
            if (!terminateHookInstalled) {
                terminateHookInstalled = true;
                std::set_terminate([]() {
                    void* frames[32];
                    const USHORT n = CaptureStackBackTrace(0, 32, frames, nullptr);
                    // 崩前最后完成到哪一步:无条件落盘(不依赖开发模式开关)。
                    ccgsl::ui::recordUiFailure("ui-fatal: std::terminate; 最后阶段: "
                                               + ccgsl::probeLastStage());
                    // 严重问题探针:落盘待上报(开发模式),下次启动补交 issue。
                    ccgsl::crashreport::onTerminate("std::terminate; 最后阶段: "
                                                    + ccgsl::probeLastStage());
                    if (ccgsl::CCGSLLogger::instance().enabled()) {
                        // 两份现场都写:terminate.log 是「terminate 兜底」对外的
                        // 文件名,fatal.log 是既有取证文件名;同一份现场一次采集,
                        // 避免两个文件字段口径不同。
                        static const wchar_t* const kFiles[] = { L"CCGSL\\terminate.log",
                                                                 L"CCGSL\\fatal.log" };
                        for (const wchar_t* name : kFiles) {
                            FILE* f = nullptr;
                            _wfopen_s(&f, name, L"a");
                            if (f) {
                                fprintf(f, "terminate t=%lu stage=%s\n", GetTickCount(),
                                        ccgsl::probeLastStage().c_str());
                                for (USHORT i = 0; i < n; ++i) {
                                    fprintf(f, "  %p\n", frames[i]);
                                }
                                fclose(f);
                            }
                        }
                    }
                    showCrashDialog({ L"程序异常终止(std::terminate)", 0, nullptr,
                                      nullptr, frames, n });
                    // ExitProcess 而非 abort():避免 WER 二次弹窗/进程挂起。
                    ExitProcess(3);
                });
            }
        }
    }

    void App::initCoreServices()
    {
        // 核心服务启动:先建目录 + 读配置,再按「开发模式」决定是否启用日志。
        ccgsl::initializeCCGSL();
        ccgsl::CCGSLConfigManager::instance().initialize();
        ccgsl::CCGSLLogger::instance().setEnabled(
            ccgsl::CCGSLConfigManager::instance().boolValue("Software", "devMode", false));
        ccgsl::CCGSLLogger::instance().init("CCGSL/Logs");
        ccgsl::CCGSLLogger::instance().info("App::App start");
        // 严重问题探针(崩溃/卡死/闪退 → 本机报告 + 反馈弹窗,仅开发模式):
        // 必须在日志器就绪之后安装,这样"上次异常退出"的提示能带上当次日志。
        ccgsl::crashreport::install();
        // Module map (name + load base) for post-mortem symbolization of the
        // raw addresses in veh.log. Only written in dev mode.
        {
            if (ccgsl::CCGSLLogger::instance().enabled()) {
                const HANDLE snap = CreateToolhelp32Snapshot(
                    TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
                if (snap != INVALID_HANDLE_VALUE) {
                    MODULEENTRY32W me{ sizeof(me) };
                    FILE* f = nullptr;
                    _wfopen_s(&f, L"CCGSL\\veh_modules.log", L"w");
                    if (Module32FirstW(snap, &me)) {
                        do {
                            if (f) {
                                fprintf(f, "%p %ls\n", static_cast<void*>(me.modBaseAddr),
                                        me.szModule);
                            }
                        } while (Module32NextW(snap, &me));
                    }
                    if (f) {
                        fclose(f);
                    }
                    CloseHandle(snap);
                }
            }
        }
        // Log unhandled XAML exceptions + 崩溃前弹窗:把错误信息展示给用户,
        // 确定后保持未处理状态,进程按正常路径退出。
        UnhandledException([](IInspectable const&, UnhandledExceptionEventArgs const& e) {
            const std::wstring msg = e.Message().c_str();
            ccgsl::CCGSLLogger::instance().critical("UnhandledException: " + ccgsl::wideToUtf8(msg));
            // 无条件落盘:开发模式关闭时 CCGSLLogger 完全不写文件,而这条消息
            // 往往就是「框架即将 fail-fast 终结进程」前的唯一原因文本。
            ccgsl::ui::recordUiFailure("ui-fatal: XAML UnhandledException: "
                                       + ccgsl::wideToUtf8(msg)
                                       + "; 最后阶段: " + ccgsl::probeLastStage());
            showCrashDialog({ L"界面未处理异常", 0, nullptr, msg.c_str(), nullptr, 0 });
            if (IsDebuggerPresent()) {
                __debugbreak();
            }
        });
        // Core services start up once at application construction.
        ccgsl::CCGSLLogger::instance().info("init scheduler");
        // Scheduler (cron + output patterns) runs for the whole session.
        ccgsl::CCGSLScheduler::instance();
        ccgsl::CCGSLLogger::instance().info("init process");

        // 资源仓库(egg/SteamIcons,Gitee 远程):启动即后台拉取并内存缓存,
        // 不进行本地存储。
        ccgsl::CCGSLAssetRepo::instance().ensureLoaded();

        // Wire core events into the UI bus (marshaled to the UI thread there).
        ccgsl::CCGSLServerProcess::instance().setOutputCallback(
            [](const std::string& name, const std::wstring& text) {
                ccgsl::AppBus::instance().fireServerOutput(name, text);
            });
        ccgsl::CCGSLServerProcess::instance().setErrorCallback(
            [](const std::string& name, const std::wstring& text) {
                ccgsl::AppBus::instance().fireServerError(name, text);
            });
        ccgsl::CCGSLServerProcess::instance().setStateCallback(
            [](const std::string& name, bool running) {
                ccgsl::AppBus::instance().fireServerState(name, running);
            });
        ccgsl::CCGSLServerProcess::instance().setCrashCallback(
            [](const std::string& name, const std::string& detail) {
                ccgsl::AppBus::instance().fireServerCrash(name, detail);
            });
        ccgsl::CCGSLServerManager::instance().setChangeCallback([]() {
            ccgsl::AppBus::instance().fireServersChanged();
        });
        // MCP 服务(本地 HTTP,127.0.0.1:8700):AI 开服/外部智能体工具通道。
        ccgsl::CCGSLMcpServer::instance().startFromConfig();
        ccgsl::CCGSLLogger::instance().info("App::App done");
    }

    void App::initWindowAndBridge()
    {
        ccgsl::CCGSLLogger::instance().info("OnLaunched start");
        window = make<MainWindow>();
        ccgsl::CCGSLLogger::instance().info("MainWindow created");
        window.Activate();
        // 安装完整性自检:混合安装(新 exe + 旧运行时)会以 0xC000027B / 0xC0000005
        // 闪退,而且**不弹任何错误框**,用户只能反复"更新/重装"却始终不知道原因。
        // 这里直接对照安装包留下的清单元数据,把结论讲清楚并给出唯一有效的处置办法。
        if (const std::string issue = ccgsl::installIntegrityIssue(); !issue.empty()) {
            CCGSL_LOG_ERROR("install integrity: " + issue);
            const std::wstring text = L"检测到安装文件不完整(新旧文件混杂):\n\n"
                + ccgsl::utf8ToWide(issue)
                + L"\n\n这会导致启动后闪退,而且不会弹出错误提示。\n\n"
                  L"处置办法:把整个安装目录改名备份,再把最新安装包解压到一个**空的**"
                  L"目录后运行(不要解压到旧目录上覆盖)。";
            MessageBoxW(nullptr, text.c_str(), L"CCGSL 安装文件不完整",
                        MB_OK | MB_ICONWARNING | MB_TOPMOST);
        } else {
            // 通过时也记一行:否则"自检到底跑没跑"在售后日志里无从判断。
            CCGSL_LOG_INFO("install integrity: ok (运行时 " + ccgsl::winAppSdkVersion() + ")");
        }
        // 默认窗口尺寸与居中策略见 ui/WindowLayout.h(与服务器窗口共享)。
        if (const auto appWindow = window.AppWindow()) {
            RECT wa{};
            if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) {
                const int waW = wa.right - wa.left;
                const int waH = wa.bottom - wa.top;
                const auto size = ccgsl::ui::defaultWindowSize(
                    waW, waH, ccgsl::ui::kDefaultWindowHeightRatio);
                appWindow.Resize(size);
                appWindow.Move(ccgsl::ui::centeredOrigin(wa.left, wa.top, waW, waH, size));
            }
            // 软件 Logo:主窗口图标用 CoreLogos/CCGSL.png(任务栏/标题栏/Alt-Tab)。
            try {
                const std::string logo = ccgsl::ui::appLogoPath();
                if (!logo.empty()) {
                    const std::wstring absLogo =
                        std::filesystem::absolute(ccgsl::utf8ToWide(logo)).wstring();
                    appWindow.SetIcon(winrt::hstring(absLogo));
                    CCGSL_LOG_INFO("app icon set: " + ccgsl::wideToUtf8(absLogo));
                } else {
                    CCGSL_LOG_WARNING("app icon missing: CCGSL/CoreLogos/CCGSL.png");
                }
            } catch (...) {
            }
        }
        // Publish the native HWND so modal Win32 dialogs (file picker) can
        // be parented to the main window.
        if (const auto native = window.try_as<::IWindowNative>()) {
            HWND hwnd = nullptr;
            winrt::check_hresult(native->get_WindowHandle(&hwnd));
            ccgsl::AppBus::instance().setMainWindowHandle(hwnd);
            if (!ccgsl::ui::installMinimumWindowSize(hwnd)) {
                CCGSL_LOG_WARNING("main window minimum size could not be installed");
            }
            CCGSL_LOG_INFO("mw: hwnd " + ccgsl::hwndText(hwnd));
            // 任务栏图标:AppWindow.SetIcon 不更新任务栏(窗口类默认图标
            // 优先),直接 WM_SETICON 到 HWND 才能让任务栏显示 Logo。
            try {
                const std::string logo = ccgsl::ui::appLogoPath();
                ccgsl::ui::applyHwndIcon(hwnd, logo, 32);
                CCGSL_LOG_INFO("mw icon applied to hwnd: " + (logo.empty() ? std::string("(missing)") : logo));
            } catch (...) {
            }
        }
        ccgsl::CCGSLLogger::instance().info("MainWindow activated");
    }

}

