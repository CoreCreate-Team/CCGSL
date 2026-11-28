#pragma once
// NOTE: 本头**故意不含任何 #include**(只有文本包含,与本仓其它 XxxPageDetail.h 同约定)。
// 必须在 `#include "pch.h"` 与全局 using-directive(using namespace winrt;
// using namespace Microsoft::UI::Xaml; using namespace Microsoft::UI::Xaml::Controls;
// using namespace Microsoft::UI::Xaml::Media;)之后、于
// `namespace winrt::CCGSL::implementation` 内部(匿名命名空间)包含。
//
// 云存档页页面侧的小工具:共用工具见 CloudUiHelpers.h(phase 中文映射等,
// 与「上传到云」按钮共用一份),这里只放需要 XAML 控件/弹窗的那两件。

namespace {

#include "PageHelpers.h"     // H()/lookupBrush() 单一来源
#include "CloudUiHelpers.h"  // 云存档文案/数值/探测(单一实现,页面与概览页共用)

// 强调色按钮:代码构建的按钮拿不到 XAML 的 {StaticResource AccentButtonStyle},
// 这里查一次应用资源(取不到就保持默认样式,不抛)。
void cloudApplyAccent(const Button& btn)
{
    try {
        const auto res = Application::Current().Resources();
        if (res.HasKey(box_value(L"AccentButtonStyle"))) {
            if (const auto st = res.Lookup(box_value(L"AccentButtonStyle"))
                                    .try_as<Microsoft::UI::Xaml::Style>()) {
                btn.Style(st);
            }
        }
    } catch (...) {
    }
}

// 只带「知道了」的提示框。**唯一的 ShowAsync 出口**是 ui::showDialogTotal
// (协程里抛异常 = std::terminate,见 ui/DialogUtils.h)。
void showCloudInfoDialog(const winrt::Microsoft::UI::Xaml::XamlRoot& root,
                         const std::wstring& title, const std::wstring& body)
{
    if (!root) {
        return;
    }
    ContentDialog dlg;
    ccgsl::ui::applyDialogTheme(dlg);
    dlg.Title(box_value(hstring(title)));
    dlg.CloseButtonText(ccgsl::tr(L"知道了"));
    dlg.XamlRoot(root);
    ccgsl::ui::applyCloudDialogLayout(dlg);
    TextBlock tb;
    tb.Text(hstring(body));
    tb.TextWrapping(TextWrapping::Wrap);
    dlg.Content(tb);
    ccgsl::ui::applyDialogTheme(dlg);
    ccgsl::ui::showDialogTotal(dlg);
}

} // namespace
