// MainWindowBadge.cpp - 主窗口侧栏红点(后台任务 / AI 开服任务)。
//
// 从 MainWindow.xaml.cpp 按变化轴拆出(B10-5 / F-32):两个 InfoBadge 的
// 显示规则只落在本文件。类声明 MainWindow.xaml.h 未改动。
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

    void MainWindow::RefreshTaskBadge()
    {
        try {
            const int n = ccgsl::AppBus::instance().taskCount();
            if (n > 0) {
                ManagerTaskBadge().Visibility(Visibility::Visible);
                ManagerTaskBadge().Value(n);
            } else {
                ManagerTaskBadge().Visibility(Visibility::Collapsed);
            }
            // 侧边导航「任务中心」红点:显示活动任务数。
            if (n > 0) {
                TasksBadge().Visibility(Visibility::Visible);
                TasksBadge().Value(n);
            } else {
                TasksBadge().Visibility(Visibility::Collapsed);
            }
        } catch (...) {
        }
    }

    void MainWindow::RefreshAiTaskBadge()
    {
        try {
            AiTaskBadge().Visibility(ccgsl::AppBus::instance().aiTaskRunning()
                                         ? Visibility::Visible
                                         : Visibility::Collapsed);
        } catch (...) {
        }
    }
}
