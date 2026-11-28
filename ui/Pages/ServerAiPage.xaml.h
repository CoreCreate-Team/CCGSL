#pragma once

#include "ServerAiPage.g.h"
#include "ui/ServerDetailContext.h"

namespace winrt::CCGSL::implementation
{
    struct ServerAiPage : ServerAiPageT<ServerAiPage>
    {
        ServerAiPage();
        explicit ServerAiPage(ccgsl::ui::ServerDetailContextPtr owner);

        void AiAssistantButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                     winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
    private:
        ccgsl::ui::ServerDetailContextPtr m_owner;
        ccgsl::ui::ServerDetailSnapshot ownerSnapshot() const {
            return m_owner ? m_owner->snapshot() : ccgsl::ui::ServerDetailSnapshot{};
        }
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct ServerAiPage : ServerAiPageT<ServerAiPage, implementation::ServerAiPage>
    {
    };
}
