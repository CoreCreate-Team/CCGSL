// ConfigurePageCustom.cpp - 自定义启动脚本(.bat/.cmd)服务器:外部控制器模式。
//
// 从 ConfigurePage.xaml.cpp 按变化轴拆出(B10-6 / F-416):脚本选取过滤器与
// 「不复制文件、只记录脚本路径」的创建流程只落在本文件。类声明
// ConfigurePage.xaml.h 未改动。

#include "pch.h"
#include "ConfigurePage.xaml.h"
#if __has_include("ConfigurePage.g.cpp")
#include "ConfigurePage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLDownloadEntries.h"
#include "core/CCGSLFabricInstaller.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLForgeInstaller.h"
#include "core/CCGSLJavaDetector.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLModpackConverter.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLZipUtils.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
#include "ui/ServerDirPrompt.h"

#include "nlohmann/json.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <shobjidl_core.h>
#include <sstream>
#include <thread>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

#include "ConfigurePageDetail.h"

namespace winrt::CCGSL::implementation
{

    void ConfigurePage::PickCustomBatButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        std::string path;
        // 专用过滤器:.bat/.cmd 必须在默认视图里可见(复用 jar/zip 过滤器会让
        // 脚本文件不可见,「浏览」选不到脚本)。
        if (ccgsl::pickOpenFileFiltered(
                ccgsl::AppBus::instance().mainWindowHandle(),
                L"启动脚本 (*.bat;*.cmd)\0*.bat;*.cmd\0所有文件 (*.*)\0*.*\0",
                L"选择 .bat / .cmd 启动脚本", path)) {
            m_customBatPath = path;
            CustomBatBox().Text(hstring(ccgsl::utf8ToWide(path)));
            CustomStatusText().Text(ccgsl::tr(L""));
        }
    }

    void ConfigurePage::CreateCustomButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const std::string name = ccgsl::trim(winrt::to_string(CustomNameBox().Text()));
        const std::string batPath = m_customBatPath;
        if (name.empty()) {
            CustomStatusText().Text(ccgsl::tr(L"请填写服务器名称"));
            return;
        }
        if (batPath.empty() || !ccgsl::fileExists(batPath)) {
            CustomStatusText().Text(ccgsl::tr(L"请选择有效的 .bat / .cmd 启动脚本"));
            return;
        }
        if (ccgsl::CCGSLServerManager::instance().serverExists(name)) {
            CustomStatusText().Text(ccgsl::tr(L"已存在同名服务器"));
            return;
        }
        const size_t sep = batPath.find_last_of("/\\");
        const std::string base = sep == std::string::npos ? batPath : batPath.substr(sep + 1);
        const std::string dir = sep == std::string::npos ? std::string() : batPath.substr(0, sep);
        // 自定义 bat:不复制文件、不写入用户文件夹,仅记录脚本路径并代为
        // 管理启动/关闭/快捷终端(外部控制器模式)。
        nlohmann::json input = ccgsl::buildServerInputJson(
            name, "", 0, 0, "M", nlohmann::json::array(), "utf-8", "follow",
            "Grass.png", "custom", base,
            nlohmann::json{{"custom_kind", "bat"}, {"stop_method", "ctrl_c"},
                           {ccgsl::kExternalDirKey, dir}});
        input[ccgsl::kExternalDirInputKey] = dir;
        const auto weak = get_weak();
        ccgsl::ui::ensureServerDirChosen(
            XamlRoot(), [weak, input, name](bool proceed) {
                if (!proceed) {
                    if (const auto strong = weak.get()) {
                        strong->CustomStatusText().Text(ccgsl::tr(L"已取消创建服务器。"));
                    }
                    return;
                }
                if (const auto strong = weak.get()) {
                    strong->CustomStatusText().Text(
                        ccgsl::tr(L"正在创建服务器(不复制文件,直接管理原脚本)…"));
                }
                const std::string err =
                    ccgsl::CCGSLServerManager::instance().createServer(input, "", false);
                if (!err.empty()) {
                    if (const auto strong = weak.get()) {
                        strong->CustomStatusText().Text(hstring(ccgsl::utf8ToWide(err)));
                    }
                    return;
                }
                ccgsl::AppBus::instance().setCurrentServerName(name);
                ccgsl::AppBus::instance().requestNav("manager");
            });
    }
}
