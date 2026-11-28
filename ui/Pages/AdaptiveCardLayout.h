#pragma once

// 「自适应卡片」挤压重排单一来源(B4b:F-500)。
//
// 为什么:模组页 appendModCard(ui/Pages/ModPageCards.cpp)与 Java 页
// AppendJavaCard(ui/Pages/JavaPage.xaml.cpp)编码同一套策略 ——
// Border 卡片 + 两行两列 Grid(图标列 Auto / 文本列 Star)+ 右侧下载按钮,
// 卡片被窗口挤窄时经 SizeChanged 切成上下布局(文本占满整行、按钮移到下行右对齐)。
// 两处的 SizeChanged lambda 逐字相同,只有**阈值与列宽不同**
// (模组页 <300 / 232px,Java 页 <320 / 200px)——
// 而且这两个数值各自满足"列和 < MaxWidth"的不变式(332<340、324<330),
// 所以这里抽机制、**不归一数值**:策略参数由各页面自己给。
//
// 包含方式:本头无 include(pch.h 已提供 WinRT 头),类型一律写全名,
// 不依赖调用方的 using 指令。
// **必须在文件作用域包含**(不要放进 `namespace winrt::CCGSL::implementation`
// 里:会造出嵌套的 ccgsl,遮蔽同 TU 后续所有 `ccgsl::xxx`)。

namespace ccgsl::ui {

// 挤压重排的两个策略参数(逐页面不同,故显式传入)。
struct AdaptiveCardMetrics {
    double squeezeBelow = 300;          // ActualWidth < 该值 → 上下布局
    double sideBySideColumnWidth = 232; // 并排时左列固定像素宽
};

// 卡片的两个形态在同一个 lambda 里各写一遍的判据(单一来源)。
inline bool adaptiveCardSqueezed(double actualWidth, const AdaptiveCardMetrics& m)
{
    return actualWidth < m.squeezeBelow;
}

// 上下布局:文本列改星号列(受卡片宽度约束,不会因无限测量把右对齐按钮
// 推出裁剪区);右侧留 6px,按钮圆角远离卡片圆角裁剪区。
inline void applyAdaptiveCardStacked(const winrt::Microsoft::UI::Xaml::FrameworkElement& left,
                                     const winrt::Microsoft::UI::Xaml::FrameworkElement& right,
                                     const winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition& c0)
{
    c0.Width(winrt::Microsoft::UI::Xaml::GridLengthHelper::FromValueAndType(
        1, winrt::Microsoft::UI::Xaml::GridUnitType::Star));
    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumnSpan(left, 2);
    winrt::Microsoft::UI::Xaml::Controls::Grid::SetRow(right, 1);
    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(right, 0);
    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumnSpan(right, 2);
    right.Margin(winrt::Microsoft::UI::Xaml::ThicknessHelper::FromLengths(10, 6, 6, 0));
}

// 并排布局:左列回到固定像素宽(列和 < MaxWidth 才不会有 2px 溢进右内边距)。
inline void applyAdaptiveCardSideBySide(const winrt::Microsoft::UI::Xaml::FrameworkElement& left,
                                        const winrt::Microsoft::UI::Xaml::FrameworkElement& right,
                                        const winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition& c0,
                                        const AdaptiveCardMetrics& m)
{
    c0.Width(winrt::Microsoft::UI::Xaml::GridLengthHelper::FromValueAndType(
        m.sideBySideColumnWidth, winrt::Microsoft::UI::Xaml::GridUnitType::Pixel));
    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumnSpan(left, 1);
    winrt::Microsoft::UI::Xaml::Controls::Grid::SetRow(right, 0);
    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumn(right, 1);
    winrt::Microsoft::UI::Xaml::Controls::Grid::SetColumnSpan(right, 1);
    right.Margin(winrt::Microsoft::UI::Xaml::ThicknessHelper::FromLengths(10, 0, 0, 0));
}

// SizeChanged 处理器真正执行的分派(独立成函数,无头夹具可以直接按宽度调用它,
// 断言两种形态的列宽/跨列/行号/边距 —— 事件本身在无窗口进程里发不出来)。
inline void applyAdaptiveCardWidth(const winrt::Microsoft::UI::Xaml::Controls::Border& card,
                                   const winrt::Microsoft::UI::Xaml::FrameworkElement& left,
                                   const winrt::Microsoft::UI::Xaml::FrameworkElement& right,
                                   const winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition& c0,
                                   double actualWidth, const AdaptiveCardMetrics& m)
{
    if (!card) {
        return;
    }
    if (adaptiveCardSqueezed(actualWidth, m)) {
        applyAdaptiveCardStacked(left, right, c0);
    } else {
        applyAdaptiveCardSideBySide(left, right, c0, m);
    }
}

// 把两个形态接到卡片的 SizeChanged 上(两处唯一实现)。
inline void wireAdaptiveCardLayout(const winrt::Microsoft::UI::Xaml::Controls::Border& card,
                                   const winrt::Microsoft::UI::Xaml::FrameworkElement& left,
                                   const winrt::Microsoft::UI::Xaml::FrameworkElement& right,
                                   const winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition& c0,
                                   const AdaptiveCardMetrics& m)
{
    card.SizeChanged([left, right, c0, m](winrt::Windows::Foundation::IInspectable const& sender,
                                          winrt::Microsoft::UI::Xaml::SizeChangedEventArgs const&) {
        try {
            const auto b = sender.try_as<winrt::Microsoft::UI::Xaml::Controls::Border>();
            if (!b) {
                return;
            }
            applyAdaptiveCardWidth(b, left, right, c0, b.ActualWidth(), m);
        } catch (...) {
        }
    });
}

} // namespace ccgsl::ui
