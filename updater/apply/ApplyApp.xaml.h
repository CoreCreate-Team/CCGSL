#pragma once

#include "ApplyApp.xaml.g.h"

namespace winrt::CCGSLApply::implementation
{
    struct App : AppT<App>
    {
        App();

        // 主程序的主题设置(0=浅色 1=深色 2=跟随系统),在构造函数里就要定下来。
        int m_themeMode = 2;

        void OnLaunched(winrt::Microsoft::UI::Xaml::LaunchActivatedEventArgs const& args);
    };
}
