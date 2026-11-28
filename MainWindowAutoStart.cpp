// MainWindowAutoStart.cpp - 自启动服务器策略。
//
// 从 MainWindow.xaml.cpp 按变化轴拆出(B10-5 / F-32):自启动来源
// (Server.autoRunLastServer / Server.autoStartServers)与缺失服务器处理
// 只落在本文件。类声明 MainWindow.xaml.h 未改动。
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

    void MainWindow::ApplyAutoStartServers()
    {
        try {
            std::set<std::string> want;
            if (ccgsl::CCGSLConfigManager::instance().boolValue("Server", "autoRunLastServer", false)) {
                const std::string last =
                    ccgsl::CCGSLConfigManager::instance().value("Other", "lastServer", "");
                if (!last.empty()) {
                    want.insert(last);
                }
            }
            try {
                const json list = json::parse(ccgsl::CCGSLConfigManager::instance().value(
                    "Server", "autoStartServers", "[]"));
                if (list.is_array()) {
                    for (const auto& s : list) {
                        if (s.is_string() && !s.get<std::string>().empty()) {
                            want.insert(s.get<std::string>());
                        }
                    }
                }
            } catch (...) {
            }
            if (want.empty()) {
                return;
            }
            const json servers = ccgsl::CCGSLServerManager::instance().serverList();
            ccgsl::AppBus::instance().runWorker([want, servers]() {
                for (const auto& name : want) {
                    bool exists = false;
                    if (servers.is_array()) {
                        for (const auto& s : servers) {
                            if (s.is_object()
                                && ccgsl::jget(s, "name", std::string()) == name) {
                                exists = true;
                                break;
                            }
                        }
                    }
                    if (!exists) {
                        CCGSL_LOG_INFO("autostart: skip missing server " + name);
                        continue;
                    }
                    if (ccgsl::CCGSLServerProcess::instance().isRunning(name)) {
                        continue;
                    }
                    const std::string err =
                        ccgsl::CCGSLServerProcess::instance().startServer(name);
                    if (!err.empty()) {
                        CCGSL_LOG_WARNING("autostart: " + name + " failed - " + err);
                    } else {
                        CCGSL_LOG_INFO("autostart: started " + name);
                    }
                }
            });
        } catch (const std::exception& e) {
            CCGSL_LOG_WARNING("autostart: apply failed - " + std::string(e.what()));
        } catch (...) {
        }
    }
}
