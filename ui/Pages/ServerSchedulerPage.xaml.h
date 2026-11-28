#pragma once

#include "ServerSchedulerPage.g.h"
#include "ui/ServerDetailContext.h"

#include "nlohmann/json.hpp"

#include <string>
#include <vector>

namespace winrt::CCGSL::implementation
{
    struct ServerSchedulerPage : ServerSchedulerPageT<ServerSchedulerPage>
    {
        ServerSchedulerPage();
        explicit ServerSchedulerPage(ccgsl::ui::ServerDetailContextPtr owner);

        void NewTaskButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                 winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void RefreshButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                 winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ImportButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ExportButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void TriggerTypeBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                             winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void SaveTaskButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                  winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CancelEditButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                    winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

    private:
        void RefreshTasks();
        void RenderTasks();
        void StartEdit(const nlohmann::json& task, int64_t taskId);
        void Save();
        // #8 Cron 视觉化选择器:构建/清空快速设置面板,自动生成五段表达式。
        void BuildCronPicker(bool cronMode);
        // 智能触发器面板:interval=每 N 秒/分/时/天执行一次;once=延时单次。
        void BuildSmartPanel(const std::string& type);

        ccgsl::ui::ServerDetailContextPtr m_owner;
        nlohmann::json m_tasks = nlohmann::json::array();
        int64_t m_editingId = -1; // task id being edited; -1 = new
        // 智能触发器控件(代码构建,Save 时读取)。
        winrt::Microsoft::UI::Xaml::Controls::NumberBox m_intervalValueBox{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ComboBox m_intervalUnitBox{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::NumberBox m_onceDayBox{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::NumberBox m_onceHourBox{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::NumberBox m_onceSecBox{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock m_smartPreview{ nullptr };
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct ServerSchedulerPage : ServerSchedulerPageT<ServerSchedulerPage, implementation::ServerSchedulerPage>
    {
    };
}
