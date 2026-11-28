#include "pch.h"
#include "MainWindow.xaml.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif

#include <microsoft.ui.xaml.window.h>
#include <filesystem>
#include <shellapi.h>

#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLLogger.h"
#include "ui/AppBus.h"
#include "ui/DialogUtils.h"
#include "ui/IconUtils.h"

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

namespace winrt::CCGSL::implementation
{
#include "MainWindowDetail.h"

    LRESULT CALLBACK MainWindow::TrayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        auto* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (msg) {
        case WM_APP + 0x42:
            if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
                CCGSL_LOG_INFO("tray: lbutton callback");
                if (self) {
                    ccgsl::AppBus::instance().dispatch([self]() { self->RestoreFromTray(); });
                }
                return 0;
            }
            if (lp == WM_RBUTTONUP) {
                if (self) {
                    self->ShowTrayMenu(); // 弹菜单必须在托盘线程(其消息窗口为前台)
                }
                return 0;
            }
            break;
        case WM_COMMAND:
            if (LOWORD(wp) == kTrayCmdRestore) {
                if (self) {
                    ccgsl::AppBus::instance().dispatch([self]() { self->RestoreFromTray(); });
                }
                return 0;
            }
            if (LOWORD(wp) == kTrayCmdExit) {
                if (self) {
                    ccgsl::AppBus::instance().dispatch([self]() { self->ApproveAndClose(); });
                }
                return 0;
            }
            break;
        case WM_ENDSESSION:
        case WM_QUERYENDSESSION:
            // 系统注销/关机:不再弹选择框,直接放行关闭。
            if (self) {
                self->m_sessionEnding = true;
                ccgsl::AppBus::instance().dispatch([self]() {
                    self->m_closeApproved = true;
                    try {
                        self->Close();
                    } catch (...) {
                    }
                });
            }
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
        }
        if (self && self->m_taskbarCreatedMsg && msg == self->m_taskbarCreatedMsg) {
            // 资源管理器重启后托盘图标消失:重新添加。
            if (self->m_trayHwnd.load()) {
                Shell_NotifyIconW(NIM_ADD, &self->m_trayData);
            }
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void MainWindow::EnsureTrayIcon()
    {
        if (m_trayHwnd.load() != nullptr) {
            return; // 托盘线程已存在(图标由该线程维护)
        }
        m_trayThread = std::thread([this]() { TrayThreadMain(); });
    }

    void MainWindow::TrayThreadMain()
    {
        // 托盘线程需要 COM 才能用 WIC 解码 PNG Logo。
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSW wc{};
        wc.lpfnWndProc = TrayWndProc;
        wc.hInstance = inst;
        wc.lpszClassName = L"CCGSLTrayWndClass";
        if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            CoUninitialize();
            return;
        }
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"CCGSL Tray", 0, 0, 0, 0, 0,
                                    HWND_MESSAGE, nullptr, inst, nullptr);
        if (!hwnd) {
            CoUninitialize();
            return;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        m_trayHwnd = hwnd;
        m_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");

        HICON hIcon = loadTrayIcon();

        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        nid.uCallbackMessage = kTrayMsg;
        nid.hIcon = hIcon;
        wcscpy_s(nid.szTip, L"CCGSL 服务器启动器");
        m_trayData = nid;
        if (Shell_NotifyIconW(NIM_ADD, &nid)) {
            m_trayIconAdded = true;
        }
        if (m_trayBalloonPending.exchange(false)) {
            // 首次最小化:气泡提示用户在哪里找回窗口。
            NOTIFYICONDATAW info = nid;
            info.uFlags = NIF_INFO;
            info.dwInfoFlags = NIIF_INFO;
            wcscpy_s(info.szInfoTitle, L"CCGSL 已最小化到系统托盘");
            wcscpy_s(info.szInfo, L"单击托盘图标恢复主窗口;右键菜单可退出程序。");
            Shell_NotifyIconW(NIM_MODIFY, &info);
        }

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (m_trayIconAdded) {
            Shell_NotifyIconW(NIM_DELETE, &m_trayData);
            m_trayIconAdded = false;
        }
        if (hIcon) {
            DestroyIcon(hIcon);
        }
        m_trayHwnd = nullptr;
        CoUninitialize();
    }

    void MainWindow::MinimizeToTray()
    {
        m_trayBalloonPending = true;
        EnsureTrayIcon();
        // 首次最小化:在窗口内弹提示框,避免用户误以为程序崩溃
        // (Server Core/无 Explorer 托盘环境尤其需要可见反馈)。
        const std::string hintShown =
            ccgsl::CCGSLConfigManager::instance().value("App", "trayHintShown", "");
        if (hintShown != "1") {
            try {
                ContentDialog dlg;
                dlg.Title(box_value(ccgsl::tr(L"已最小化到系统托盘")));
                dlg.Content(box_value(ccgsl::trs(
                    L"CCGSL 仍在后台运行并托管服务器。\n\n单击系统托盘(通知区域)的 CCGSL 图标即可恢复窗口;右键托盘图标可退出程序。")));
                dlg.CloseButtonText(ccgsl::tr(L"知道了"));
                dlg.XamlRoot(RootGrid().XamlRoot());
                ccgsl::ui::applyDialogTheme(dlg);
                ccgsl::ui::showDialogTotal(dlg);
            } catch (...) {
            }
            ccgsl::CCGSLConfigManager::instance().setString("App", "trayHintShown", "1");
        }
        try {
            if (const auto aw = AppWindow()) {
                aw.Hide();
            }
        } catch (...) {
        }
    }

    void MainWindow::RestoreFromTray()
    {
        CCGSL_LOG_INFO("tray: restore called");
        try {
            if (const auto aw = AppWindow()) {
                aw.Show();
                CCGSL_LOG_INFO("tray: AppWindow.Show ok");
            } else {
                CCGSL_LOG_INFO("tray: no AppWindow");
            }
        } catch (...) {
            CCGSL_LOG_INFO("tray: AppWindow.Show threw");
        }
        try {
            const HWND hwnd = ccgsl::AppBus::instance().mainWindowHandle();
            if (hwnd) {
                ShowWindow(hwnd, SW_RESTORE);
                SetForegroundWindow(hwnd);
            }
        } catch (...) {
        }
    }

    void MainWindow::ShowTrayMenu()
    {
        const HWND hwnd = m_trayHwnd.load();
        if (!hwnd) {
            return;
        }
        POINT pt{};
        GetCursorPos(&pt);
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, kTrayCmdRestore, L"显示主窗口");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kTrayCmdExit, L"退出 CCGSL");
        SetForegroundWindow(hwnd);
        const UINT cmd = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                                        pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(menu);
        if (cmd == kTrayCmdRestore) {
            ccgsl::AppBus::instance().dispatch([this]() { RestoreFromTray(); });
        } else if (cmd == kTrayCmdExit) {
            ccgsl::AppBus::instance().dispatch([this]() { ApproveAndClose(); });
        }
    }

    void MainWindow::RemoveTrayIcon()
    {
        // 应用真正退出前移除托盘图标(进程退出也会自动消失,双保险)。
        if (m_trayIconAdded) {
            Shell_NotifyIconW(NIM_DELETE, &m_trayData);
            m_trayIconAdded = false;
        }
        if (const HWND hwnd = m_trayHwnd.load()) {
            PostMessageW(hwnd, WM_DESTROY, 0, 0);
        }
        m_trayHwnd = nullptr;
        if (m_trayThread.joinable()) {
            m_trayThread.detach(); // 进程即将退出,托盘线程随进程消亡
        }
    }
}

