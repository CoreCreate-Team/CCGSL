/*
 * CCGSL - CoreCreateGameServerLauncher
 * 主窗口/服务器窗口共享的默认尺寸与居中策略。
 */
#pragma once

#include <windows.h>

#include <winrt/Windows.Graphics.h>

namespace ccgsl::ui {

// 默认窗口宽度(不超过工作区宽度)。
inline constexpr int kDefaultWindowWidth = 1555;

// 主窗口默认高度 = 工作区高度 / 1.5。
inline constexpr double kDefaultWindowHeightRatio = 1.5;
// 服务器窗口默认高度 = 工作区高度 × 17/20(概览页三栏含日历,需要更高)。
inline constexpr int kServerWindowHeightNumerator = 17;
inline constexpr int kServerWindowHeightDenominator = 20;

// 取「默认宽度与工作区宽度中较小者」+ 按比例得出高度。
inline winrt::Windows::Graphics::SizeInt32 defaultWindowSize(int workW, int workH,
                                                             double heightRatio)
{
    const int w = kDefaultWindowWidth < workW ? kDefaultWindowWidth : workW;
    const int h = static_cast<int>(workH / heightRatio);
    return winrt::Windows::Graphics::SizeInt32{w, h};
}

// 让指定尺寸的窗口在工作区内居中。
inline winrt::Windows::Graphics::PointInt32 centeredOrigin(int workLeft, int workTop,
                                                           int workW, int workH,
                                                           winrt::Windows::Graphics::SizeInt32 size)
{
    return winrt::Windows::Graphics::PointInt32{
        workLeft + (workW - size.Width) / 2,
        workTop + (workH - size.Height) / 2,
    };
}

} // namespace ccgsl::ui
