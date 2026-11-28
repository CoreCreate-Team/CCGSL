#pragma once

#include "CloudDialogLayoutPolicy.h"

#include <memory>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>

namespace ccgsl::ui {
namespace cloudDialogLayoutDetail {

inline void updateWidth(winrt::Microsoft::UI::Xaml::Controls::ContentDialog const& dialog)
{
    try {
        const auto root = dialog.XamlRoot();
        if (!root) return;
        const auto width = cloudDialogWidthForRoot(root.Size().Width);
        if (width.card <= 0) return; // Let the platform measure until the root is ready.
        const auto resources = dialog.Resources();
        resources.Insert(winrt::box_value(L"ContentDialogMinWidth"), winrt::box_value(width.card));
        resources.Insert(winrt::box_value(L"ContentDialogMaxWidth"), winrt::box_value(width.card));
        if (const auto content = dialog.Content().try_as<winrt::Microsoft::UI::Xaml::FrameworkElement>()) {
            content.MinWidth(0);
            content.MaxWidth(width.content);
            content.Width(width.content);
            content.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Stretch);
        }
    } catch (...) {
        // A root can be torn down while its popup is closing; layout must not
        // turn a canceled/closed dialog into an application failure.
    }
}

struct WidthBinding {
    winrt::weak_ref<winrt::Microsoft::UI::Xaml::XamlRoot> root;
    winrt::event_token changed{};
};

} // namespace cloudDialogLayoutDetail

// Opt-in only: other application dialogs keep their existing layout. This
// touches width, not max-height, scrolling, buttons, validation or risk gates.
inline void applyCloudDialogLayout(winrt::Microsoft::UI::Xaml::Controls::ContentDialog const& dialog)
{
    using namespace winrt;
    cloudDialogLayoutDetail::updateWidth(dialog);
    const auto key = box_value(L"CCGSL.CloudDialogStableWidth");
    if (dialog.Resources().HasKey(key)) return;
    dialog.Resources().Insert(key, box_value(true));
    const auto weak = make_weak(dialog);
    const auto binding = std::make_shared<cloudDialogLayoutDetail::WidthBinding>();
    dialog.Opened([weak, binding](auto const&, auto const&) {
        try {
            if (const auto current = weak.get()) {
                cloudDialogLayoutDetail::updateWidth(current);
                if (const auto root = current.XamlRoot()) {
                    binding->root = make_weak(root);
                    binding->changed = root.Changed([weak](auto const&, auto const&) {
                        if (const auto current = weak.get()) cloudDialogLayoutDetail::updateWidth(current);
                    });
                }
            }
        } catch (...) { }
    });
    dialog.Closed([binding](auto const&, auto const&) {
        try {
            if (const auto root = binding->root.get(); root && binding->changed.value) {
                root.Changed(binding->changed);
                binding->changed = {};
            }
        } catch (...) { }
    });
}

} // namespace ccgsl::ui
