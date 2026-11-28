// MainWindowChangelog.cpp - 更新完成后的首启更新日志弹窗。
// 更新前 core/CCGSLChangelog 已把发行说明写到 CCGSL/pending-changelog.json;
// 更新器替换文件并重启后,首启读回、版本对得上且没展示过才弹一次。
// 所有失败路径(没文件 / 损坏 / 版本不符 / 已展示过 / XamlRoot 未就绪)一律
// 静默跳过并写日志 —— 这里跑在启动路径上,弹空窗或异常冒泡都会毁掉整个启动。
#include "pch.h"
#include "MainWindow.xaml.h"

#include <chrono>
#include <memory>
#include <string>

#include "core/CCGSLChangelog.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLLogger.h"
#include "ui/DialogUtils.h"
#include "ui/ThemeUtils.h"

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

namespace winrt::CCGSL::implementation
{
namespace
{
// 展示上限:长说明在弹窗里滚到底的成本很高,前 2000 字足够说明这次改了什么。
constexpr size_t kMaxShownChars = 2000;
// XamlRoot 未就绪时的重试节奏(窗口 Activate 之前它是空的,
// 此时 ShowAsync 会抛,弹窗不会出现,而这次展示机会就白丢了)。
constexpr int kReadyRetryMs = 300;
constexpr int kReadyRetryMax = 20;

// 弹窗关闭之后才记账:ShowAsync 抛异常(例如同一 XamlRoot 上已有别的弹窗)时
// 保留 pending 文件,下次启动再展示,不会悄悄吞掉这次更新说明。
winrt::fire_and_forget showChangelogThenMark(ContentDialog dlg, std::string version)
{
    try {
        // 走**唯一出口**(同根串行化):同一 XamlRoot 上已有别的弹窗时,这一次会**排队**,
        // 而不是像以前那样抛掉这次展示机会(那种情况下的失败现在也照旧记账/可查)。
        const auto shown = co_await ccgsl::ui::showDialogQueued(dlg);
        (void)shown;
        ccgsl::markChangelogShown(version);
        CCGSL_LOG_INFO("changelog: 已展示更新日志 " + version);
    } catch (const winrt::hresult_error& e) {
        CCGSL_LOG_WARNING("changelog: 弹窗未展示 - " + winrt::to_string(e.message()));
    } catch (...) {
        CCGSL_LOG_WARNING("changelog: 弹窗未展示(未知错误)");
    }
}
} // namespace

void MainWindow::ShowUpdateChangelogIfAny()
{
    if (m_changelogPrompted) {
        return; // 每次启动只走一遍(就绪重试在本函数内部的定时器里完成)
    }
    try {
        // 该不该弹由 core/CCGSLChangelog 判定(每个分支都有无头自测),
        // 这里只负责"弹"和"等窗口就绪"。
        const ccgsl::ChangelogDisplay display =
            ccgsl::takePendingChangelogForDisplay(kMaxShownChars);
        if (display.decision == ccgsl::ChangelogDecision::NoRecord) {
            return; // 常规启动:没有待展示文件,静默
        }
        if (display.decision != ccgsl::ChangelogDecision::Show) {
            CCGSL_LOG_WARNING(std::string("changelog: 跳过(")
                              + ccgsl::changelogDecisionName(display.decision) + ") - "
                              + display.detail);
            return;
        }

        std::wstring text = ccgsl::utf8ToWide(display.text);
        if (display.truncated) {
            text += L"\n\n";
            text += ccgsl::trs(L"(更新说明较长,这里只显示前面一部分)");
        }
        m_changelogPrompted = true;
        const std::string version = display.version;

        // 等窗口就绪再弹:XamlRoot 为空时 ContentDialog 会抛,用户什么都看不到。
        const auto weak = get_weak();
        auto timer = DispatcherQueue().CreateTimer();
        timer.Interval(std::chrono::milliseconds(kReadyRetryMs));
        timer.IsRepeating(true);
        // 计数与文本放堆上:定时器回调可能比本函数活得久。
        auto attempts = std::make_shared<int>(0);
        timer.Tick([weak, timer, attempts, version, text](auto&&, auto&&) {
            try {
                *attempts += 1;
                const auto strong = weak.get();
                if (!strong || *attempts > kReadyRetryMax) {
                    timer.Stop();
                    CCGSL_LOG_WARNING("changelog: 窗口未就绪,本次不展示 " + version);
                    return;
                }
                if (strong->RootGrid().XamlRoot() == nullptr) {
                    return; // 还没就绪,下一个 tick 再试
                }
                timer.Stop();
                strong->ShowChangelogDialog(version, text);
            } catch (...) {
                // 定时器回调里抛异常会终结进程;这里吞掉并停表(文件仍在,
                // 下次启动还有机会)。
                timer.Stop();
                CCGSL_LOG_WARNING("changelog: 等待窗口就绪时异常,已放弃");
            }
        });
        timer.Start();
    } catch (...) {
        CCGSL_LOG_WARNING("changelog: 检查待展示日志时异常,已跳过");
    }
}

void MainWindow::ShowChangelogDialog(const std::string& version, const std::wstring& text)
{
    try {
        ContentDialog dlg;
        dlg.Title(box_value(hstring(ccgsl::trs(L"更新完成") + L" · " + ccgsl::utf8ToWide(version))));

        StackPanel panel;
        panel.Spacing(8);
        panel.MinWidth(460);
        TextBlock heading;
        heading.Text(ccgsl::tr(L"本次更新内容"));
        heading.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        panel.Children().Append(heading);

        // 正文纯文本 + 可滚动:更新说明长度不可控,长文交给滚动条。
        ScrollViewer scroll;
        scroll.MaxHeight(360);
        scroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        TextBlock body;
        body.Text(hstring(text));
        body.TextWrapping(TextWrapping::Wrap);
        body.IsTextSelectionEnabled(true); // 允许复制
        body.FontSize(13);
        scroll.Content(body);
        panel.Children().Append(scroll);

        dlg.Content(panel);
        dlg.CloseButtonText(ccgsl::tr(L"我知道了"));
        dlg.DefaultButton(ContentDialogButton::Close);
        dlg.XamlRoot(RootGrid().XamlRoot());
        ccgsl::ui::applyDialogTheme(dlg);
        showChangelogThenMark(dlg, version);
    } catch (const winrt::hresult_error& e) {
        CCGSL_LOG_WARNING("changelog: 弹窗构建失败 - " + winrt::to_string(e.message()));
    } catch (...) {
        CCGSL_LOG_WARNING("changelog: 弹窗构建失败(未知错误)");
    }
}

} // namespace winrt::CCGSL::implementation
