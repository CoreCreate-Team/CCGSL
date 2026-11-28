// ConfigurePageCore.cpp - 服务器核心文件(jar / zip 整合包)的选取与「创建」入口。
//
// 从 ConfigurePage.xaml.cpp 按变化轴拆出(B10-6 / F-416):核心路径框与
// m_corePath / m_extractDir 的同步、两条选文件入口、以及创建按钮按模式派发
// (Create / CreateImportFolder)只落在本文件。类声明 ConfigurePage.xaml.h 未改动。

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

    void ConfigurePage::ImportPickZipButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        // Reuse the existing core/zip picker flow; ApplyPickedCore detects a zip and
        // fills ZipCoreBox with the root jars.
        std::string path;
        if (ccgsl::pickOpenFile(
                ccgsl::AppBus::instance().mainWindowHandle(), path)) {
            ApplyPickedCore(path);
        }
    }

    void ConfigurePage::PickCoreButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        // Win32 common file dialog: the WinRT FileOpenPicker fail-fasts in
        // unpackaged WinUI 3 apps; this matches modal file picker behavior.
        std::string path;
        if (ccgsl::pickOpenFile(
                ccgsl::AppBus::instance().mainWindowHandle(), path)) {
            ApplyPickedCore(path);
        }
    }

    void ConfigurePage::CorePathBox_TextChanged(IInspectable const&, TextChangedEventArgs const&)
    {
        // Keep the create path in sync when the user pastes/edits the path.
        const auto path = winrt::to_string(CorePathBox().Text());
        // ApplyPickedCore updates m_corePath before assigning Text, so its
        // synchronous TextChanged notification does not start a second scan.
        if (path != m_corePath) ApplyPickedCore(path);
    }

    void ConfigurePage::CreateButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_mode == "importfolder") {
            CreateImportFolder();
            return;
        }
        Create();
    }
}
