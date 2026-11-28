#pragma once

#include "UpdaterApp.xaml.g.h"

namespace winrt::CCGSLUpdater::implementation
{
    struct App : AppT<App>
    {
        App();

        void OnLaunched(winrt::Microsoft::UI::Xaml::LaunchActivatedEventArgs const& args);
    };
}
