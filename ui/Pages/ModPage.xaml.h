#pragma once

#include "ModPage.g.h"
#include "ModProjectInfo.h"

#include "ui/Pages/ModLoaderChoice.h"

#include "nlohmann/json.hpp"

#include <winrt/Microsoft.UI.Xaml.Input.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace winrt::CCGSL::implementation
{
    // 图标批量换装槽:本页所有图标就绪后一次性应用,避免逐个弹出闪烁。
    struct ModIconSlot {
        winrt::Microsoft::UI::Xaml::Controls::Image img{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Border skeletonBox{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Border letterBox{ nullptr };
        std::string url;
    };
    struct ModIconBatch {
        int gen = 0;
        std::vector<ModIconSlot> slots;
    };

    struct ModPage : ModPageT<ModPage>
    {
        ModPage();
        ~ModPage();

        // 界面是否还可用:本页把回调/异步解码挂在全局单例与图标缓存上,它们
        // 回来时页面可能已被导航切走(对象还活着、但已脱离视觉树)。此时再碰
        // 它的元素、或让 XAML 去处理本页发起的 BitmapImage,XAML 会抛
        // E_UNEXPECTED 并**直接 fail-fast**(0xC000027B,无弹窗无报告)。
        // 口径与 DownloadPage::uiAlive 完全一致(仅 UI 线程可调用)。
        bool uiAlive() const
        {
            return !m_disposed.load() && IsLoaded();
        }
        std::atomic<bool> m_disposed{ false };

        void ModCardPanel_SizeChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                      winrt::Microsoft::UI::Xaml::SizeChangedEventArgs const& args);
        void SearchButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void SearchBox_KeyDown(winrt::Windows::Foundation::IInspectable const& sender,
                               winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e);
        void SourceBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                        winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void VersionBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                         winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void TypeBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                      winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void McimToggle_Changed(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ServerOnlyToggle_Changed(winrt::Windows::Foundation::IInspectable const& sender,
                                      winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PrevPage_Click(winrt::Windows::Foundation::IInspectable const& sender,
                            winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void NextPage_Click(winrt::Windows::Foundation::IInspectable const& sender,
                            winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

        void QueueToggle_Click(winrt::Windows::Foundation::IInspectable const&,
                               winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void QueueInstall_Click(winrt::Windows::Foundation::IInspectable const&,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void QueueCancel_Click(winrt::Windows::Foundation::IInspectable const&,
                               winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
        void QueueServer_SelectionChanged(winrt::Windows::Foundation::IInspectable const&,
                               winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);

    private:
        // 首次进入可视树后的初始化(懒加载落点,见 .cpp 构造函数末尾的注释)。
        void StartInitialLoad();
        bool m_initialLoadStarted = false;

        void Refresh();
        void LoadVersionList();
        void ApplyList(const std::string& text, int gen);
        void BuildCards(const nlohmann::json& data);
        void FetchTranslations();
        void UpdatePager();
        void AddToQueue(const ProjectInfo& project);
        void RefreshCart(bool rebuildRows);
        void LoadQueueServers();
        void OpenInstallOptions(const ProjectInfo& project, const std::string& serverName);
        void ShowResult(const std::wstring& message);
        void appendModCard(const ProjectInfo& project, const std::shared_ptr<ModIconBatch>& batch);
        bool m_updatingServerList = false;

        std::vector<ProjectInfo> m_projects;
        std::vector<winrt::Microsoft::UI::Xaml::Controls::TextBlock> m_descBoxes;
        int m_page = 0;        // 0 起
        int m_totalCount = 0;  // 平台返回的总数
        int m_listGen = 0;     // 列表代数(翻译回填/过期响应校验,避免串页)
        bool m_ready = false;  // 构造函数完成后才允许刷新(XAML 事件在初始化期会触发)
        bool m_versionBoxLoading = false; // 版本列表回填期间抑制 SelectionChanged 刷新
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct ModPage : ModPageT<ModPage, implementation::ModPage>
    {
    };
}
