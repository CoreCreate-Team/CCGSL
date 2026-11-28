#include "pch.h"
#include "StatusDialogs.h"

#include "core/CCGSLCommon.h" // utf8ToWide(搬出来时要显式带上的依赖)
#include "core/CCGSLI18n.h"
#include "core/CCGSLModpackConverter.h"
#include "core/CCGSLSteamService.h"
#include "ui/DialogUtils.h"

#include <winrt/Microsoft.UI.Input.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Media.Animation.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Windows.UI.h>

#include <functional>
#include <string>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

namespace ccgsl::ui {

// 后台任务实时状态弹窗的通用骨架:进度条 + 状态 + 滚动日志,周期刷新。
// autoCloseWhenIdle=true 时轮询判定任务结束后自动关闭。
struct TaskStatusSource {
    std::function<double()> percent;  // <0 表示不定进度
    std::function<std::string()> status;
    std::function<std::string()> log;
    std::function<bool()> active;
};

void showTaskStatusDialog(XamlRoot const& root, const std::wstring& title,
                          const std::wstring& closeText, int minWidth, int refreshMs,
                          bool autoCloseWhenIdle, const TaskStatusSource& src)
{
    try {
        ContentDialog dialog;
        dialog.Title(box_value(hstring(title)));
        dialog.CloseButtonText(hstring(closeText));
        dialog.XamlRoot(root);

        ccgsl::ui::applyDialogTheme(dialog);
        StackPanel panel;
        panel.Spacing(8);
        panel.MinWidth(minWidth);

        ProgressBar bar;
        bar.Minimum(0);
        bar.Maximum(100);
        const double p0 = src.percent();
        if (p0 >= 0.0) {
            bar.IsIndeterminate(false);
            bar.Value(p0);
        } else {
            bar.IsIndeterminate(true);
        }
        panel.Children().Append(bar);

        TextBlock status;
        status.Text(hstring(ccgsl::utf8ToWide(src.status())));
        status.Opacity(0.7);
        status.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(status);

        TextBox log;
        log.IsReadOnly(true);
        log.AcceptsReturn(true);
        log.TextWrapping(TextWrapping::Wrap);
        log.MinHeight(200);
        log.MaxHeight(300);
        log.Text(hstring(ccgsl::utf8ToWide(src.log())));
        panel.Children().Append(log);

        dialog.Content(panel);

        auto timer = dialog.DispatcherQueue().CreateTimer();
        timer.Interval(std::chrono::milliseconds(refreshMs));
        timer.IsRepeating(true);
        auto lastLen = std::make_shared<size_t>(log.Text().size());
        timer.Tick([timer, bar, status, log, lastLen, autoCloseWhenIdle, dialog, src](
                       auto&&, auto&&) {
            try {
                const bool active = src.active();
                const double pc = src.percent();
                bar.IsIndeterminate(pc < 0.0);
                if (pc >= 0.0) {
                    bar.Value(pc);
                }
                status.Text(hstring(ccgsl::utf8ToWide(src.status())));
                const std::string buf = src.log();
                if (buf.size() != *lastLen) {
                    *lastLen = buf.size();
                    log.Text(hstring(ccgsl::utf8ToWide(buf)));
                    try {
                        log.SelectionStart(log.Text().size());
                    } catch (...) {
                    }
                }
                if (!active) {
                    timer.Stop();
                    if (autoCloseWhenIdle) {
                        try {
                            dialog.Hide();
                        } catch (...) {
                        }
                    }
                }
            } catch (...) {
            }
        });
        timer.Start();
        dialog.Closed([timer](ContentDialog const&, ContentDialogClosedEventArgs const&) {
            try {
                timer.Stop();
            } catch (...) {
            }
        });
        ccgsl::ui::showDialogTotal(dialog);
    } catch (...) {
    }
}

void showDeployStatusDialog(XamlRoot const& root, const std::string& serverName)
{
    // 部署进行中点击服务器卡片:弹出实时部署状态弹窗(进度条按日志
    // 0-100%,状态 + 安装日志滚动刷新)。关闭弹窗不影响部署。
    auto& svc = ccgsl::CCGSLSteamService::instance();
    showTaskStatusDialog(root, ccgsl::trs(L"部署进度") + L" - " + ccgsl::utf8ToWide(serverName), L"知道了",
                         420, 1000, false,
                         TaskStatusSource{
                             [&svc] { return svc.deployPercent(); },
                             [&svc] { return svc.deployStatusText(); },
                             [&svc] { return svc.deployLogBuffer(); },
                             [&svc] { return svc.deploying(); },
                         });
}

void showConvertStatusDialog(XamlRoot const& root)
{
    // 整合包转服务端后台转换的实时查看弹窗(进度条 + 状态 + 日志);
    // 转换结束自动关闭,手动关闭不影响后台转换。
    auto& svc = ccgsl::CCGSLModpackConverter::instance();
    showTaskStatusDialog(root, L"整合包转服务端 - 转换中", L"后台运行",
                         460, 500, true,
                         TaskStatusSource{
                             [&svc] { return svc.percent(); },
                             [&svc] { return svc.statusText(); },
                             [&svc] { return svc.logBuffer(); },
                             [&svc] { return svc.active(); },
                         });
}

// 图表悬停气泡:指针移动时在指针上方显示 textFor(0..1 横向比例)
// 返回的文本(值 + 时间),离开图表自动隐藏。监控折线图共用。
void attachChartHover(
    const winrt::Microsoft::UI::Xaml::Controls::Canvas& canvas,
    const std::function<std::wstring(double fraction)>& textFor)
{
    winrt::Microsoft::UI::Xaml::Controls::Primitives::Popup popup;
    winrt::Microsoft::UI::Xaml::Controls::Border border;
    winrt::Microsoft::UI::Xaml::Media::SolidColorBrush bg;
    bg.Color(Windows::UI::Color{ 0xF0, 0x20, 0x20, 0x20 });
    border.Background(bg);
    border.CornerRadius(winrt::Microsoft::UI::Xaml::CornerRadiusHelper::FromUniformRadius(4));
    border.Padding(winrt::Microsoft::UI::Xaml::ThicknessHelper::FromLengths(8, 4, 8, 4));
    winrt::Microsoft::UI::Xaml::Controls::TextBlock tb;
    tb.FontSize(12);
    winrt::Microsoft::UI::Xaml::Media::SolidColorBrush fg;
    fg.Color(Windows::UI::Color{ 0xFF, 0xFF, 0xFF, 0xFF });
    tb.Foreground(fg);
    border.Child(tb);
    popup.Child(border);
    popup.IsLightDismissEnabled(false);
    popup.IsHitTestVisible(false);
    canvas.PointerMoved([canvas, popup, tb, textFor](
                            winrt::Windows::Foundation::IInspectable const&,
                            winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e) {
        try {
            const auto pt = e.GetCurrentPoint(canvas).Position();
            const double w = canvas.ActualWidth();
            if (w <= 4.0) {
                popup.IsOpen(false);
                return;
            }
            double frac = (static_cast<double>(pt.X) - 1.0) / (w - 2.0);
            frac = (std::max)(0.0, (std::min)(1.0, frac));
            tb.Text(winrt::hstring(textFor(frac)));
            // 定位到指针上方(窗口客户区坐标)。
            const auto gt = canvas.TransformToVisual(nullptr);
            const auto origin = gt.TransformPoint(
                winrt::Windows::Foundation::Point{ 0.0f, 0.0f });
            popup.HorizontalOffset(origin.X + static_cast<double>(pt.X) - 36.0);
            popup.VerticalOffset(origin.Y + static_cast<double>(pt.Y) - 42.0);
            popup.IsOpen(true);
        } catch (...) {
            try {
                popup.IsOpen(false);
            } catch (...) {
            }
        }
    });
    canvas.PointerExited([popup](winrt::Windows::Foundation::IInspectable const&,
                                 winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&) {
        try {
            popup.IsOpen(false);
        } catch (...) {
        }
    });
}

} // namespace ccgsl::ui
