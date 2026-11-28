#include "pch.h"
#include "HomePage.xaml.h"
#if __has_include("HomePage.g.cpp")
#include "HomePage.g.cpp"
#endif

#include <winrt/Windows.System.h>

#include "core/CCGSLI18n.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

namespace winrt::CCGSL::implementation
{
    HomePage::HomePage()
    {
        InitializeComponent();
        // AI 输入占位文案按当前语言设置(TextBox.PlaceholderText 不参与
        // 树遍历翻译,必须在此显式 tr)。
        AiInputBox().PlaceholderText(
            ccgsl::tr(L"描述你的开服需求,AI 帮你定制核心与插件…(Enter 发送)"));
        // AI 图标:与「AI 思考中」状态一致的火花图标(见 CardUtils)。
        HomeAiIcon().Data(ccgsl::ui::aiThinkingIconGeometry(18.0));
        // 窗口尺寸变化时切换主卡片布局(并排/堆叠),窄窗口不裁切。
        RootGrid().SizeChanged([weak = get_weak()](auto&&, auto&&) {
            if (const auto strong = weak.get()) {
                strong.get()->UpdateCardLayout();
            }
        });
        UpdateCardLayout();
    }

    void HomePage::UpdateCardLayout()
    {
        // 按内容区宽度切列:RootGrid 的实际宽度还包含左右各 24 DIP 内边距。
        // 宽窗两列均分剩余宽度,内容区不足 800 DIP 时改为上下堆叠。
        const auto padding = RootGrid().Padding();
        const double contentWidth = RootGrid().ActualWidth() - padding.Left - padding.Right;
        const bool stack = contentWidth < 800.0;
        if (stack) {
            Grid::SetRow(CreateCardBtn(), 0);
            Grid::SetColumn(CreateCardBtn(), 0);
            Grid::SetColumnSpan(CreateCardBtn(), 2);
            CreateCardBtn().Margin(ThicknessHelper::FromLengths(0, 0, 0, 12));
            Grid::SetRow(ManagerCardBtn(), 1);
            Grid::SetColumn(ManagerCardBtn(), 0);
            Grid::SetColumnSpan(ManagerCardBtn(), 2);
            ManagerCardBtn().Margin(ThicknessHelper::FromLengths(0, 0, 0, 0));
        } else {
            Grid::SetRow(CreateCardBtn(), 0);
            Grid::SetColumn(CreateCardBtn(), 0);
            Grid::SetColumnSpan(CreateCardBtn(), 1);
            CreateCardBtn().Margin(ThicknessHelper::FromLengths(0, 0, 12, 0));
            Grid::SetRow(ManagerCardBtn(), 0);
            Grid::SetColumn(ManagerCardBtn(), 1);
            Grid::SetColumnSpan(ManagerCardBtn(), 1);
            ManagerCardBtn().Margin(ThicknessHelper::FromLengths(12, 0, 0, 0));
        }
    }

    void HomePage::CreateCard_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::AppBus::instance().requestNav("configure");
    }

    void HomePage::ManagerCard_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::AppBus::instance().requestNav("manager");
    }

    // 底部 AI 对话框:把输入交给 AI 开服页自动发送。
    void HomePage::AiSend_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const std::string text = to_string(AiInputBox().Text());
        if (text.empty()) {
            return;
        }
        AiInputBox().Text(L"");
        ccgsl::AppBus::instance().setPendingAiInput(text);
        ccgsl::AppBus::instance().requestNav("aiserver");
    }

    void HomePage::AiInputBox_KeyDown(IInspectable const&,
                                      Input::KeyRoutedEventArgs const& e)
    {
        if (e.Key() == Windows::System::VirtualKey::Enter) {
            AiSend_Click(nullptr, nullptr);
            e.Handled(true);
        }
    }
}
