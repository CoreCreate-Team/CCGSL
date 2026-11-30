#include "pch.h"
#include "ServerAiPage.xaml.h"
#include <utility>
#if __has_include("ServerAiPage.g.cpp")
#include "ServerAiPage.g.cpp"
#endif

#include "core/CCGSLAiSession.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"

using namespace winrt;
using namespace Microsoft::UI::Xaml;

namespace winrt::CCGSL::implementation
{
    ServerAiPage::ServerAiPage()
        : ServerAiPage(ccgsl::ui::makeServerDetailContext(
              ccgsl::AppBus::instance().currentServerName()))
    {
    }

    ServerAiPage::ServerAiPage(ccgsl::ui::ServerDetailContextPtr owner)
        : m_owner(std::move(owner))
    {
        InitializeComponent();
        if (!m_owner || !m_owner->snapshot().current()) {
            IsEnabled(false);
            return;
        }
    }

    void ServerAiPage::AiAssistantButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const auto weak = get_weak();
        ccgsl::ui::ensureAiTermsThen(
            XamlRoot(),
            [weak, snapshot]() {
                const auto strong = weak.get();
                if (!strong || !snapshot.current()) return;
                strong->AiAssistantStatus().Text(
                    ccgsl::tr(L"已提交日志分析请求。请在主窗口的“AI 开服”页查看结果。"));
                ccgsl::CCGSLAiSession::instance().send(
                    "请分析服务器「" + snapshot.name + "」的最新日志:自行读取服务器日志,定位报错原因,并给出解决方案。");
                ccgsl::AppBus::instance().requestNav("aiserver");
                ccgsl::AppBus::instance().showMainWindow();
            },
            [weak, snapshot]() {
                if (const auto strong = weak.get(); strong && snapshot.current()) {
                    strong->AiAssistantStatus().Text(
                        ccgsl::tr(L"使用官方 AI 服务前，需接受《CCGSL AI服务条款》。")
                        + ccgsl::tr(L"可重新打开服务条款，或在设置中配置其他 AI 服务。"));
                }
            });
    }
}
