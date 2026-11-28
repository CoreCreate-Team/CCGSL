#include "pch.h"
#include "PageRegistry.h"

#include "ui/Pages/AiServerPage.xaml.h"
#include "ui/Pages/CloudSavePage.xaml.h"
#include "ui/Pages/ConfigurePage.xaml.h"
#include "ui/Pages/ConsoleCenterPage.xaml.h"
#include "ui/Pages/DownloadPage.xaml.h"
#include "ui/Pages/HomePage.xaml.h"
#include "ui/Pages/JavaPage.xaml.h"
#include "ui/Pages/ModPage.xaml.h"
#include "ui/Pages/ServerAiPage.xaml.h"
#include "ui/Pages/ServerCommandPage.xaml.h"
#include "ui/Pages/ServerFilesPage.xaml.h"
#include "ui/Pages/ServerManagerPage.xaml.h"
#include "ui/Pages/ServerOverviewPage.xaml.h"
#include "ui/Pages/ServerSchedulerPage.xaml.h"
#include "ui/Pages/ServerSettingsPage.xaml.h"
#include "ui/Pages/SettingsPage.xaml.h"
#include "ui/Pages/SteamPage.xaml.h"
#include "ui/Pages/TaskCenterPage.xaml.h"

namespace ccgsl::ui {

namespace {

template <typename TPage>
PageFactory makePageFactory()
{
    return []() -> winrt::Microsoft::UI::Xaml::FrameworkElement {
        return winrt::make<TPage>();
    };
}

namespace impl = winrt::CCGSL::implementation;

const std::map<std::string, PageFactory>& mainPages()
{
    static const std::map<std::string, PageFactory> m = {
        {"home", makePageFactory<impl::HomePage>()},
        {"aiserver", makePageFactory<impl::AiServerPage>()},
        {"configure", makePageFactory<impl::ConfigurePage>()},
        {"manager", makePageFactory<impl::ServerManagerPage>()},
        {"download", makePageFactory<impl::DownloadPage>()},
        {"mods", makePageFactory<impl::ModPage>()},
        {"java", makePageFactory<impl::JavaPage>()},
        {"steam", makePageFactory<impl::SteamPage>()},
        {"console", makePageFactory<impl::ConsoleCenterPage>()},
        {"tasks", makePageFactory<impl::TaskCenterPage>()},
        // 云存档(W-C4 集成):主窗口一级页,导航项 Tag="cloud"(MainWindow.xaml)。
        {"cloud", makePageFactory<impl::CloudSavePage>()},
        {"settings", makePageFactory<impl::SettingsPage>()},
    };
    return m;
}

const std::map<std::string, PageFactory>& serverPages()
{
    static const std::map<std::string, PageFactory> m = {
        {"overview", makePageFactory<impl::ServerOverviewPage>()},
        {"files", makePageFactory<impl::ServerFilesPage>()},
        {"command", makePageFactory<impl::ServerCommandPage>()},
        {"scheduler", makePageFactory<impl::ServerSchedulerPage>()},
        {"ai", makePageFactory<impl::ServerAiPage>()},
        {"settings", makePageFactory<impl::ServerSettingsPage>()},
    };
    return m;
}

} // namespace

const std::map<std::string, PageFactory>& mainPageFactories()
{
    return mainPages();
}

const std::map<std::string, PageFactory>& serverPageFactories()
{
    return serverPages();
}

std::map<std::string, PageFactory> serverPageFactories(const ServerDetailContextPtr& owner)
{
    return {
        {"overview", [owner] { return winrt::make<impl::ServerOverviewPage>(owner); }},
        {"files", [owner] { return winrt::make<impl::ServerFilesPage>(owner); }},
        {"command", [owner] { return winrt::make<impl::ServerCommandPage>(owner); }},
        {"scheduler", [owner] { return winrt::make<impl::ServerSchedulerPage>(owner); }},
        {"ai", [owner] { return winrt::make<impl::ServerAiPage>(owner); }},
        {"settings", [owner] { return winrt::make<impl::ServerSettingsPage>(owner); }},
    };
}

} // namespace ccgsl::ui
