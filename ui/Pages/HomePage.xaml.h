#pragma once

#include "HomePage.g.h"

namespace winrt::CCGSL::implementation
{
    struct HomePage : HomePageT<HomePage>
    {
        HomePage();

        void CreateCard_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ManagerCard_Click(winrt::Windows::Foundation::IInspectable const& sender,
                               winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void AiSend_Click(winrt::Windows::Foundation::IInspectable const& sender,
                          winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void AiInputBox_KeyDown(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e);

    private:
        // 按实际宽度切换两张主卡片布局:宽窗口并排,窄窗口上下堆叠。
        void UpdateCardLayout();
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct HomePage : HomePageT<HomePage, implementation::HomePage>
    {
    };
}
