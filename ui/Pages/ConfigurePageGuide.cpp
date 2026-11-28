// ConfigurePageGuide.cpp - 新建服务器的引导向导(L1/L2/L3 层级与模式入口)。
//
// 从 ConfigurePage.xaml.cpp 按变化轴拆出(B10-6 / F-416):引导层级结构、各模式
// 入口与「返回上一层」的改动只落在本文件。类声明 ConfigurePage.xaml.h 未改动
// —— 这些仍是 ConfigurePage 的成员函数。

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

    void ConfigurePage::McGuide_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowGuideLevel(2);
    }

    void ConfigurePage::SteamGuide_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::AppBus::instance().requestNav("steam");
    }

    void ConfigurePage::CustomGuide_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowMode("custom");
    }

    void ConfigurePage::GuideL2Back_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowGuideLevel(1);
    }

    void ConfigurePage::GuideL3Back_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowGuideLevel(2);
    }

    void ConfigurePage::NoviceGuide_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::AppBus::instance().setPendingSimple();
        ccgsl::AppBus::instance().requestNav("download");
    }

    void ConfigurePage::ExpertGuide_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowMode("advanced");
    }

    void ConfigurePage::PackGuide_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowGuideLevel(3);
    }

    void ConfigurePage::ImportServerGuide_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowMode("import");
    }

    void ConfigurePage::BackToGuide_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowGuideLevel(m_guideLevel);
    }
}
