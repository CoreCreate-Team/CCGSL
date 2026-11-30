#pragma once

#include <string>
#include <utility>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include "CloudDialogLayout.h"
#include "core/CCGSLI18n.h"

namespace ccgsl::ui {

// Production dialog and isolated UI tests share the same controls and defaults.
struct CloudUploadModeControls {
    winrt::Microsoft::UI::Xaml::Controls::StackPanel panel;
    winrt::Microsoft::UI::Xaml::Controls::ComboBox selector;
};

inline CloudUploadModeControls makeCloudUploadModeControls()
{
    using namespace winrt::Microsoft::UI::Xaml;
    using namespace winrt::Microsoft::UI::Xaml::Controls;
    CloudUploadModeControls controls;
    controls.panel.Spacing(10);
    controls.panel.MinWidth(0);
    controls.panel.HorizontalAlignment(HorizontalAlignment::Stretch);
    controls.selector.HorizontalAlignment(HorizontalAlignment::Stretch);
    controls.selector.Items().Append(winrt::box_value(ccgsl::tr(L"智能上传（推荐）")));
    controls.selector.Items().Append(winrt::box_value(ccgsl::tr(L"全量上传")));
    controls.selector.Items().Append(winrt::box_value(ccgsl::tr(L"自定义")));
    controls.selector.SelectedIndex(0);
    Automation::AutomationProperties::SetName(controls.selector, ccgsl::tr(L"上传方式"));
    Automation::AutomationProperties::SetAutomationId(controls.selector, L"CloudUploadModeSelector");
    controls.panel.Children().Append(controls.selector);
    TextBlock help;
    help.Text(ccgsl::tr(L"智能上传：备份 Minecraft Java 版的世界、模组、插件和配置，恢复时补齐运行环境。\n全量上传：同时备份核心和依赖文件。\n自定义：分别为每台服务器选择要备份的目录。"));
    help.TextWrapping(TextWrapping::Wrap);
    controls.panel.Children().Append(help);
    return controls;
}

// UI-thread-only navigation handoff; it selects a server but never starts an upload.
inline std::string& pendingCloudUploadTarget()
{
    static std::string name;
    return name;
}

inline void selectServerForCloudUpload(std::string name)
{
    pendingCloudUploadTarget() = std::move(name);
}

inline std::string takeServerForCloudUpload()
{
    std::string name = std::move(pendingCloudUploadTarget());
    pendingCloudUploadTarget().clear();
    return name;
}

} // namespace ccgsl::ui
