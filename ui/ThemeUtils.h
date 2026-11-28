/*
 * CCGSL - CoreCreateGameServerLauncher
 * 主窗口/服务器窗口共享的主题档位与映射(单一来源)。
 */
#pragma once

#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "core/CCGSLConfigManager.h"

namespace ccgsl::ui {

// 主题档位。以前全仓把裸 int(0/1/其他)在 9 个文件里各判断一遍,
// "0 是浅色还是 1 是浅色""非法值该落哪一档"每次都要回读代码。
// JSON 里**仍然存 int**(0=Light 1=Dark 2=System,保持向后兼容);
// 非法值(含负数、越界、缺键)一律落 System —— 与历史行为一致。
enum class ThemeMode {
    Light = 0,
    Dark = 1,
    System = 2,
};

inline ThemeMode themeModeFromInt(int v)
{
    switch (v) {
    case static_cast<int>(ThemeMode::Light):
        return ThemeMode::Light;
    case static_cast<int>(ThemeMode::Dark):
        return ThemeMode::Dark;
    default:
        return ThemeMode::System;
    }
}

inline int themeModeToInt(ThemeMode m)
{
    return static_cast<int>(m);
}

inline winrt::Microsoft::UI::Xaml::ElementTheme themeFromMode(ThemeMode mode)
{
    using winrt::Microsoft::UI::Xaml::ElementTheme;
    if (mode == ThemeMode::Light) {
        return ElementTheme::Light;
    }
    if (mode == ThemeMode::Dark) {
        return ElementTheme::Dark;
    }
    return ElementTheme::Default;
}

inline ThemeMode themeModeFromConfig()
{
    return themeModeFromInt(CCGSLConfigManager::instance().intValue("QFluentWidgets", "ThemeMode", 2));
}

// 弹窗即时主题:ContentDialog 的 RequestedTheme 运行时有效(需在 XamlRoot
// 之后设置),弹层不跟随 Application.RequestedTheme(运行时不写);主题切换
// 后打开的弹窗立即按新主题渲染,无需重启。
inline void applyDialogTheme(winrt::Microsoft::UI::Xaml::Controls::ContentDialog& dlg)
{
    try {
        dlg.RequestedTheme(themeFromMode(themeModeFromConfig()));
    } catch (...) {
    }
}

} // namespace ccgsl::ui
