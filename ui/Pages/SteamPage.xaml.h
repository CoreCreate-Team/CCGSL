#pragma once

#include "SteamPage.g.h"

#include "nlohmann/json.hpp"
#include "core/CCGSLServerManager.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace winrt::CCGSL::implementation
{
    struct SteamPage : SteamPageT<SteamPage>
    {
        SteamPage();
        ~SteamPage();

        // 界面是否还可用(见 DownloadPage::uiAlive 的完整说明)。
        bool uiAlive() const { return !m_disposed.load() && IsLoaded(); }
        std::atomic<bool> m_disposed{ false };

        void RefreshButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                 winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void InstallSteamCmdButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                         winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void OpenSteamDirButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                      winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void LookupNameButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                    winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void DeployAppIdButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                     winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void GameSearchBox_TextChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                       winrt::Microsoft::UI::Xaml::Controls::TextChangedEventArgs const& e);
        void PrevPageButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                  winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void NextPageButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                  winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

    private:
        void wireInstallCallbacks();
        void wireDeployCallbacks();
        void wireAppidNameCallback();
        void wireRefreshAndRepo();
        void RefreshAll();
        void RenderSteamCmdStatus();
        void RenderGames();
        void RenderGamesChunk();
        void RenderDeployed();
        void RenderCurrentPage();
        void UpdatePager();
        winrt::Microsoft::UI::Xaml::FrameworkElement BuildGameCard(const nlohmann::json& game);
        winrt::Microsoft::UI::Xaml::FrameworkElement BuildDeployedCard(const nlohmann::json& server,
                                                                       int globalIndex);
        void StartDeploy(const nlohmann::json& server);
        void ShowDeployDialog();
        void RefreshDeployLog();
        void RenderDeployTerminal(bool ok, bool cancelled, const std::string& message);
        void PromptDeploy(const nlohmann::json& game);
        void ShowGameDetail(const nlohmann::json& game);
        winrt::Microsoft::UI::Xaml::Controls::StackPanel buildEggVarRows(
            const nlohmann::json& vars,
            const std::shared_ptr<std::vector<winrt::Microsoft::UI::Xaml::Controls::TextBox>>& editors,
            const std::shared_ptr<std::vector<std::string>>& envNames);
        bool validateAndStartDeploy(
            const nlohmann::json& game,
            const std::string& name,
            const std::shared_ptr<std::vector<winrt::Microsoft::UI::Xaml::Controls::TextBox>>& editors,
            const std::shared_ptr<std::vector<std::string>>& envNames,
            std::string& validationMessage);
        void StartServer(const std::string& name);
        void StopServer(const std::string& name);
        void EditServer(const std::string& name);
        void RemoveServer(int globalIndex, const std::string& name);
        void OpenServerFolder(const std::string& name);

        nlohmann::json m_games = nlohmann::json::array();
        std::vector<nlohmann::json> m_filteredGames; // 过滤(搜索)后的完整列表
        std::vector<nlohmann::json> m_renderQueue;   // 当前页的渲染队列
        size_t m_renderIndex = 0;
        size_t m_page = 0;       // 当前页码(0 起)
        size_t m_pageSize = 24;  // 每页卡片数
        nlohmann::json m_pendingServer = nlohmann::json::object();
        ccgsl::ServerInstanceToken m_pendingServerInstance;
        std::vector<std::string> m_running;
        std::string m_appidResolvedName;
        std::string m_appidResolvedFor;
        bool m_deployDone = false;
        bool m_deployDialogOpen = false;
        bool m_repoFailed = false; // 资源仓库加载失败:回退内置列表渲染
        uint64_t m_serversToken = 0;
        uint64_t m_stateToken = 0;

        winrt::Microsoft::UI::Xaml::Controls::ContentDialog m_deployDialog;
        winrt::Microsoft::UI::Xaml::Controls::TextBox m_deployLog;
        winrt::Microsoft::UI::Xaml::Controls::ProgressBar m_deployProgress;
        winrt::Microsoft::UI::Xaml::Controls::TextBlock m_deployStatus;
        winrt::Microsoft::UI::Xaml::DispatcherTimer m_deployTimer{ nullptr };
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct SteamPage : SteamPageT<SteamPage, implementation::SteamPage>
    {
    };
}
