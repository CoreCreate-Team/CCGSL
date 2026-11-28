#pragma once

#include "ServerOverviewPage.g.h"
#include "ui/ServerDetailContext.h"

#include "core/CCGSLModInfo.h"
#include "core/CCGSLResourceMonitor.h"

#include "nlohmann/json.hpp"

#include <winrt/Microsoft.UI.Dispatching.h>   // m_configRetryTimer(配置概览自动重读)

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace winrt::CCGSL::implementation
{
    struct ServerOverviewPage : ServerOverviewPageT<ServerOverviewPage>
    {
        ServerOverviewPage();
        explicit ServerOverviewPage(ccgsl::ui::ServerDetailContextPtr owner);
        ~ServerOverviewPage();

        void ConfigSaveButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                    winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void StartStopButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                   winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ForceStopButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                   winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void OpenFolderButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                    winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void BackupSavesButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                     winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void BackupServerButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                       winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void GenRunScriptButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                       winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CloudUploadButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                     winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

        // 界面是否还可用(口径同 DownloadPage::uiAlive;仅 UI 线程):「上传到云」
        // 的完成回调可能在页面切走之后才回来,那时不得再碰本页元素。
        bool uiAlive() const { return IsLoaded(); }

    private:
        ccgsl::ui::ServerDetailContextPtr m_owner;
        ccgsl::ui::ServerDetailSnapshot ownerSnapshot() const {
            return m_owner ? m_owner->snapshot() : ccgsl::ui::ServerDetailSnapshot{};
        }
        void LoadConfig();
        void UpdateRunningState();
        void RefreshPlayers();
        void UpdateSteamVisibility();
        void UpdateSteamPorts(const nlohmann::json& cfg);
        void BackupSaves();
        void BackupServer();
        void GenRunScript();
        // 上传到云(云存档,SPEC 第 11 节冻结接口 runBackup;单个服务器)。
        void CloudUpload();
        // 信息面板: 在线玩家 | 模组/插件 | 配置概览(server.properties)
        void LoadConfigOverview();
        void SaveConfigOverview();
        // 稍后重读配置概览(单次定时器,delayMs 毫秒后触发一次):
        // 命中"服务端正在重写 server.properties"的窗口时用它,而不是在 UI 线程 sleep。
        void scheduleConfigReload(int delayMs);
        // 无采样时的统一占位("-" + 副标题)并重画历史曲线:
        // 监控分离(采样回调)与进程退出(状态切换)两条路径共用一份。
        void resetStatsPlaceholder();
        void RefreshMods();
        void ApplyModInfo(const std::vector<ccgsl::ModInfoEntry>& mods);
        // 禁用/启用单个模组/插件(改名 jar <-> jar.lock)。
        void ToggleResourceDisabled(const std::wstring& fileName, bool disabled);
        void LoadAvatar(const winrt::Microsoft::UI::Xaml::Controls::PersonPicture& target,
                        const std::wstring& player);
        // 资源监控折线图:渲染中心历史(跨页面持久),悬停读取缓存。
        void UpdateCharts();
        // 名字必须与行为一致:它**不清空**历史曲线 —— 清完缓存立刻
        // UpdateCharts() 又把 m_*Cache 里的历史重新画回来。真正要"清线"
        // 是产品决策(见方案 §6 第 23 条),这里只做重命名。
        void RefreshChartsFromHistory();

    private:
        struct ConfigProp {
            std::string key;
            bool isBool = false;
            winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch toggle{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBox box{ nullptr };
        };
        std::vector<std::wstring> m_lastPlayers;
        std::vector<ConfigProp> m_configProps;
        // 配置概览的"文件在但读成空"自动重读:定时器 + 已重试次数
        // (上限 kMaxConfigRetry,避免读不到时无限重读)。
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_configRetryTimer{ nullptr };
        int m_configRetryCount = 0;
        uint64_t m_statsToken = 0;
        uint64_t m_stateToken = 0;
        uint64_t m_outputToken = 0;
        std::deque<double> m_cpuCache;   // 中心历史缓存(UpdateCharts 填充,悬停共用)
        std::deque<double> m_memCache;
        std::deque<double> m_netCache;
        std::vector<uint64_t> m_ticks;   // 样本时间戳(GetTickCount64)
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct ServerOverviewPage : ServerOverviewPageT<ServerOverviewPage, implementation::ServerOverviewPage>
    {
    };
}
