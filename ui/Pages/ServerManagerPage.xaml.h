#pragma once

#include "ServerManagerPage.g.h"

#include "ui/AppBus.h"

#include "nlohmann/json.hpp"

#include <winrt/Microsoft.UI.Dispatching.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace winrt::CCGSL::implementation
{
    struct ServerManagerPage : ServerManagerPageT<ServerManagerPage>
    {
        ServerManagerPage();
        ~ServerManagerPage();

        // 界面是否还可用(见 DownloadPage::uiAlive 的完整说明)。
        bool uiAlive() const { return !m_disposed.load() && IsLoaded(); }
        std::atomic<bool> m_disposed{ false };

        void CreateButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void RefreshButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                 winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

    private:
        void RefreshList();
        winrt::Microsoft::UI::Xaml::FrameworkElement BuildCard(const nlohmann::json& server);
        void buildCardIcon(winrt::Microsoft::UI::Xaml::Controls::Grid const& header,
                           const nlohmann::json& server, const std::string& name,
                           const std::string& core, const std::string& type);
        void buildCardHeaderText(winrt::Microsoft::UI::Xaml::Controls::Grid const& header,
                                 const std::string& name, const std::string& type, bool running,
                                 winrt::Microsoft::UI::Xaml::Media::Brush const& fgBrush);
        void buildCardInfoRows(winrt::Microsoft::UI::Xaml::Controls::Grid const& grid,
                               const std::string& core, int minMem, int maxMem,
                               const std::string& unit,
                               winrt::Microsoft::UI::Xaml::Media::Brush const& fgSecondary);
        void buildCardActions(winrt::Microsoft::UI::Xaml::Controls::Grid const& grid,
                              const std::string& name, const std::string& type, bool running);
        // 整合包转服务端后台任务卡片(列表顶部,实时状态 + 进度)。
        winrt::Microsoft::UI::Xaml::FrameworkElement BuildConvertTaskCard(const ccgsl::AppBus::BackgroundTask& task);
        void UpdateConvertCard();
        void StartServer(const std::string& name);
        void StopServer(const std::string& name);
        void ForceKillServer(const std::string& name);
        void ConfirmDelete(const std::string& name);
        void EditServer(const std::string& name);
        void EditConfig(const std::string& name);
        void OpenFolder(const std::string& name);
        void BackupServer(const std::string& name);
        void BackupSaves(const std::string& name);
        void ShowResult(const std::wstring& message);

        std::vector<std::string> m_running;
        uint64_t m_serversToken = 0;
        uint64_t m_stateToken = 0;
        uint64_t m_tasksToken = 0;
        winrt::Microsoft::UI::Xaml::Controls::ProgressBar m_convertBar{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock m_convertStatus{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_convertTimer{ nullptr };
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct ServerManagerPage : ServerManagerPageT<ServerManagerPage, implementation::ServerManagerPage>
    {
    };
}
