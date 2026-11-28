#pragma once

#include "ConsoleCenterPage.g.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace winrt::CCGSL::implementation
{
    struct ConsoleCenterPage : ConsoleCenterPageT<ConsoleCenterPage>
    {
        ConsoleCenterPage();
        ~ConsoleCenterPage();

        void RefreshButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                 winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

    private:
        void RefreshList();
        void RenderLegend();
        void RenderCharts();
        void AttachHovers();

        uint64_t m_stateToken = 0;
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_timer{ nullptr };
        // 勾选状态(服务器名 → 是否纳入总占用统计);新服务器默认勾选。
        std::map<std::string, bool> m_showServer;
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct ConsoleCenterPage : ConsoleCenterPageT<ConsoleCenterPage, implementation::ConsoleCenterPage>
    {
    };
}
