#pragma once

#include "App.xaml.g.h"

namespace winrt::CCGSL::implementation
{
    struct App : AppT<App>
    {
        App();

        void OnLaunched(Microsoft::UI::Xaml::LaunchActivatedEventArgs const&);

    private:
        void initSingleInstanceGuard();
        void initCrashReporting();
        void initVectoredCrashCapture();
        void initCoreServices();
        void initWindowAndBridge();

        winrt::Microsoft::UI::Xaml::Window window{ nullptr };
    };
}
