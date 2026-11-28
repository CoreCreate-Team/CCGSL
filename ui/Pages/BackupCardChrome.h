#pragma once

// 服务器卡片外壳规格单一来源(P5:备份页的「服务器卡片」与服务器管理页同款)。
//
// 为什么有这个头:
//   ui/Pages/ServerManagerPageCards.cpp:43-93 的 makeCardShell / appendCardRows /
//   appendHeaderColumns 是服务器卡片的**视觉规格来源**(圆角 8、内边距 14/12、
//   最小 300×140、正文四行 标题/Auto + 24 + 24 + 32、标题行 36px 图标 + Star + Auto)。
//   SPEC §B7.2 明确要求备份页的服务器卡片**复用**这三件,不许另发明一套视觉语言;
//   而它们在那个文件的**匿名命名空间**里,别处拿不到 ⇒ 按 SPEC §B7.2 的原话提这个共享头。
//
// ⚠ 现状与待合并项(诚实登记,别当它不存在):
//   ServerManagerPageCards.cpp 里的那三份**还在原地**(本批没有动那个文件:它不在本批的
//   变更轴上,而且 macOS 上编不了 WinRT TU —— 盲改别人的文件有把整客户端编挂的风险)。
//   ⇒ 现在有**两份同值的规格**。为了让"两份慢慢漂开"这件事**不可能静默发生**,
//   scripts/run_p5p7_wiring_check.sh 里有一条静态判据:逐条比对两边的数值,任一不一致
//   就变红(判据 6)。把 ServerManagerPageCards.cpp 切到这个头是**一行 include + 删三份
//   本地定义**的机械改动,留待有 Windows 构建可验证时做。
//
// 包含方式(照 ui/Pages/CoreCardChrome.h 的纪律):本头自带 include,**在文件作用域**
// 包含(不要放进 XAML TU 的 `namespace winrt::CCGSL::implementation` 里 —— 那会在该
// 命名空间内声明嵌套的 ccgsl,之后同 TU 所有 `ccgsl::xxx` 都会先命中它)。

#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Windows.Foundation.h>

#include "ui/ThemeBrush.h" // kFallbackCardBg / kFallbackCardStroke

namespace ccgsl::ui {

// 卡片外壳:圆角 8、1px 主题描边、内边距 14,12,14,12、最小 300×140、四周 8 留白。
inline winrt::Microsoft::UI::Xaml::Controls::Border makeBackupCardShell()
{
    using winrt::Microsoft::UI::Xaml::CornerRadiusHelper;
    using winrt::Microsoft::UI::Xaml::ThicknessHelper;
    winrt::Microsoft::UI::Xaml::Controls::Border card;
    card.Background(themeBrush(L"CardBackgroundFillColorDefaultBrush", kFallbackCardBg));
    card.BorderBrush(themeBrush(L"CardStrokeColorDefaultBrush", kFallbackCardStroke));
    card.BorderThickness(ThicknessHelper::FromUniformLength(1));
    card.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
    card.Margin(ThicknessHelper::FromLengths(8, 8, 8, 8));
    card.Padding(ThicknessHelper::FromLengths(14, 12, 14, 12));
    card.MinWidth(300);
    card.MinHeight(140);
    return card;
}

// 卡片正文的 4 行骨架:标题行自适应,下面三行固定高(24/24/32)。
inline void appendBackupCardRows(const winrt::Microsoft::UI::Xaml::Controls::Grid& grid)
{
    using winrt::Microsoft::UI::Xaml::GridLengthHelper;
    using winrt::Microsoft::UI::Xaml::GridLength;
    const double heights[4] = { 0.0, 24.0, 24.0, 32.0 };
    for (int i = 0; i < 4; ++i) {
        winrt::Microsoft::UI::Xaml::Controls::RowDefinition rd;
        if (i == 0) {
            rd.Height(GridLengthHelper::Auto());
        } else {
            rd.Height(GridLengthHelper::FromPixels(heights[i]));
        }
        grid.RowDefinitions().Append(rd);
    }
}

// 标题行栅格:图标 36px / 正文 Star / 右侧状态 Auto。
inline void appendBackupCardHeaderColumns(const winrt::Microsoft::UI::Xaml::Controls::Grid& header)
{
    using winrt::Microsoft::UI::Xaml::GridLengthHelper;
    using winrt::Microsoft::UI::Xaml::GridLength;
    using winrt::Microsoft::UI::Xaml::GridUnitType;
    winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition c0;
    c0.Width(GridLengthHelper::FromPixels(36));
    header.ColumnDefinitions().Append(c0);
    winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition c1;
    c1.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
    header.ColumnDefinitions().Append(c1);
    winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition c2;
    c2.Width(GridLengthHelper::Auto());
    header.ColumnDefinitions().Append(c2);
}

} // namespace ccgsl::ui
