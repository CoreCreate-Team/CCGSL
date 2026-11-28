#pragma once

#include "MainWindow.g.h"

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <shellapi.h>

namespace winrt::CCGSL::implementation
{
    struct MainWindow : MainWindowT<MainWindow>
    {
        MainWindow();

        void NavView_SelectionChanged(
            winrt::Microsoft::UI::Xaml::Controls::NavigationView const& sender,
            winrt::Microsoft::UI::Xaml::Controls::NavigationViewSelectionChangedEventArgs const& args);
        void NavView_ItemInvoked(
            winrt::Microsoft::UI::Xaml::Controls::NavigationView const& sender,
            winrt::Microsoft::UI::Xaml::Controls::NavigationViewItemInvokedEventArgs const& args);

        // Cross-page navigation request (e.g. from the home page buttons).
        void NavigateTo(const std::string& tag);

        // 最小化到托盘(隐藏窗口 + 托盘图标)。隐藏自测入口 --dev-tray-test
        // 也直接调用,用于验证托盘 Logo 图标。
        void MinimizeToTray();

    private:
        void ApplyTag(const std::string& tag);
        // 按 tag 创建页面(异常抛给 ApplyTag 兜底);返回是否创建了页面内容。
        bool createPageForTag(const std::string& tag);
        void SelectNavItem(const std::string& tag);
        // 关闭选择:询问用户退出 / 最小化到托盘(支持记住选择)。
        void PromptCloseChoice();
        // 弹出退出 / 最小化到托盘选择框(默认 ask 分支)。
        void showCloseChoiceDialog();
        // 勾选「记住我的选择」时把决定写入配置(容错)。
        void rememberCloseAction(const winrt::Microsoft::UI::Xaml::Controls::CheckBox& remember,
                                 const std::string& action);
        // 安全退出:运行中的服务器先经强关确认,再真正关闭窗口。
        void ApproveAndClose();
        // 托盘:恢复窗口与其余托盘管理。
        void RestoreFromTray();
        void EnsureTrayIcon();
        void ShowTrayMenu();
        void RemoveTrayIcon();
        // 托盘线程:消息窗口 + Shell_NotifyIcon + 消息泵(托盘回调是
        // PostMessage,必须有自己的 GetMessage 循环;不占用 UI 线程)。
        void TrayThreadMain();
        // 托盘回调窗口过程(Shell_NotifyIcon 回调 / 任务栏重建 / 会话结束)。
        static LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
        // 后台任务红点刷新(管理项 InfoBadge)。
        void RefreshTaskBadge();
        // AI 开服任务红点刷新(AI 开服项 InfoBadge;后台执行跨页面显示)。
        void RefreshAiTaskBadge();
        // 服务器异常崩溃弹窗:「XXX 服务器貌似异常崩溃,是否需要 AI 协助排查?」
        void ShowCrashDialog(const std::string& name, const std::string& detail);
        // 服务器仍在运行的退出提示(优先级高于退出/最小化选择框)。
        void showServersRunningPrompt(const std::vector<std::string>& running);
        // 首次启动全功能教学(TeachingTip 引导,可跳过;完成后写配置)。
        void StartFeatureTour();
        void ShowTourStep(int index);
        void FinishFeatureTour();
        // 按配置自动启动上次/勾选的服务器(启动后延迟执行)。
        void ApplyAutoStartServers();
        // 更新完成后的首启更新日志:读 CCGSL/pending-changelog.json,
        // 版本与当前程序一致且没展示过才弹一次(实现在 MainWindowChangelog.cpp)。
        void ShowUpdateChangelogIfAny();
        void ShowChangelogDialog(const std::string& version, const std::wstring& text);

        std::string m_currentTag;
        bool m_closeApproved = false;
        bool m_closePromptOpen = false; // 选择框已弹出时忽略重复关闭请求
        bool m_serversAck = false;      // 已确认「服务器仍在运行」仍要退出(本会话)
        bool m_sessionEnding = false; // 系统注销/关机:不再拦截关闭
        bool m_trayIconAdded = false;
        int m_tourStep = -1;
        bool m_tourAdvance = false; // 点击「下一步」后,等气泡 Closed 再推进
        bool m_changelogPrompted = false; // 本次启动已决定过更新日志弹窗(避免重复读文件)
        winrt::Microsoft::UI::Xaml::Controls::TeachingTip m_tourTip{ nullptr };
        std::atomic<bool> m_trayBalloonPending{ false }; // 最小化后提示一次气泡
        std::atomic<HWND> m_trayHwnd{ nullptr };
        UINT m_taskbarCreatedMsg = 0; // RegisterWindowMessage("TaskbarCreated")
        std::thread m_trayThread;
        NOTIFYICONDATAW m_trayData{};
        uint64_t m_tasksToken = 0;
        uint64_t m_aiTaskToken = 0;
        uint64_t m_crashToken = 0;
        std::string m_crashPendingName; // 弹窗期间记录的崩溃服务器(防止重复弹窗)
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow>
    {
    };
}
