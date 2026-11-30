#pragma once

#include "core/CCGSLCloudBackup.h"
#include "core/CCGSLEncoding.h"
#include "core/CCGSLI18n.h"
#include "CloudDialogLayout.h"
#include <memory>
#include <string>
#include <vector>
#include <winrt/Microsoft.UI.Text.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>

namespace ccgsl::ui {

struct RestoreSettingControls {
    std::string keyPath;
    winrt::Microsoft::UI::Xaml::Controls::TextBox box{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::CheckBox useSuggested{nullptr};
};

struct RestoreConfirmControls {
    winrt::Microsoft::UI::Xaml::Controls::ScrollViewer content;
    winrt::Microsoft::UI::Xaml::Controls::Expander advanced;
    winrt::Microsoft::UI::Xaml::Controls::Expander details;
    winrt::Microsoft::UI::Xaml::Controls::CheckBox identityCheck{nullptr};
    bool smartRestoreAvailable = false;
    std::shared_ptr<std::vector<RestoreSettingControls>> settings =
        std::make_shared<std::vector<RestoreSettingControls>>();
};

inline const wchar_t* restoreSettingLabel(const std::string& key)
{
    if (key == "name") return L"服务器名称";
    if (key == "java_path") return L"Java 位置";
    if (key == "extra_data.external_dir") return L"自定义服务器文件夹";
    if (key == "extra_data.server_id" || key == "__attribution__") return L"服务器识别信息";
    if (key == "extra_data.server_names") return L"服务器曾用名";
    if (key == "extra_data.stop_command") return L"停止服务器的命令";
    if (key == "extra_data.backup_content") return L"备份内容设置";
    if (key == "core_file_name" || (key.size() >= 4 && key.substr(key.size() - 4) == ".jar"))
        return L"服务器核心";
    return nullptr;
}

// Shared with the account-free UI preview. No download, file write or restore.
inline RestoreConfirmControls makeRestoreConfirmControls(
    const cloud::RestorePreview& preview, const std::wstring& sizeText,
    const std::wstring& targetPath, bool smartRestoreAvailable)
{
    using namespace winrt;
    using namespace Microsoft::UI::Xaml;
    using namespace Microsoft::UI::Xaml::Controls;
    RestoreConfirmControls controls;
    controls.smartRestoreAvailable = smartRestoreAvailable;
    StackPanel panel;
    panel.Spacing(12);
    panel.HorizontalAlignment(HorizontalAlignment::Stretch);

    const auto text = [](const std::wstring& value, const wchar_t* id, bool emphasized = false) {
        TextBlock block;
        block.Text(value);
        block.TextWrapping(TextWrapping::Wrap);
        if (emphasized) block.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        Automation::AutomationProperties::SetAutomationId(block, id);
        return block;
    };
    panel.Children().Append(text(ccgsl::trs(L"恢复到：") + utf8ToWide(preview.targetServerName),
                                 L"RestoreTargetSummary", true));
    auto count = text(std::to_wstring(preview.entries) + ccgsl::trs(L" 个文件 · ") + sizeText,
                      L"RestoreFileSummary");
    count.FontSize(12);
    count.Opacity(0.7);
    panel.Children().Append(count);
    const std::wstring effect = preview.targetIsNewServer
        ? ccgsl::trs(L"将新建一台服务器。")
        : (preview.classification.overwriteCount > 0
            ? ccgsl::trs(L"将覆盖 ") + std::to_wstring(preview.classification.overwriteCount)
                + ccgsl::trs(L" 个同名文件，其它文件保留。")
            : ccgsl::trs(L"同名文件会被覆盖，其它文件保留。"));
    panel.Children().Append(text(effect, L"RestoreOverwriteNotice", !preview.targetIsNewServer));
    const auto environment = smartRestoreAvailable
        ? ccgsl::trs(L"智能恢复会下载核心，并配置 Java 和启动命令。")
        : (!preview.cloudInit.present
            ? ccgsl::trs(L"缺少 CCGSL-CLOUD-INIT.json，必须手动配置核心、Java 和启动命令。")
            : (preview.smartRestoreUnavailableReason.empty()
                ? ccgsl::trs(L"此备份的环境清单暂不支持智能恢复。请手动配置核心、Java 和启动命令。")
                : utf8ToWide(preview.smartRestoreUnavailableReason)));
    panel.Children().Append(text(environment, L"RestoreEnvironmentSummary"));

    if (preview.attribution.needsUserDecision) {
        panel.Children().Append(text(ccgsl::trs(L"这份备份可能来自另一台服务器。"),
                                     L"RestoreIdentityWarning", true));
        controls.identityCheck = CheckBox();
        controls.identityCheck.Content(text(ccgsl::trs(L"确认恢复到「")
            + utf8ToWide(preview.targetServerName) + ccgsl::trs(L"」"), L"RestoreIdentityTarget"));
        controls.identityCheck.HorizontalAlignment(HorizontalAlignment::Stretch);
        controls.identityCheck.HorizontalContentAlignment(HorizontalAlignment::Stretch);
        controls.identityCheck.IsChecked(false);
        Automation::AutomationProperties::SetAutomationId(controls.identityCheck,
                                                            L"RestoreIdentityAcknowledgment");
        panel.Children().Append(controls.identityCheck);
    }

    if (!preview.checklist.empty()) {
        controls.advanced.Header(box_value(ccgsl::tr(L"更多设置")));
        controls.advanced.IsExpanded(false);
        controls.advanced.HorizontalAlignment(HorizontalAlignment::Stretch);
        controls.advanced.HorizontalContentAlignment(HorizontalAlignment::Stretch);
        Automation::AutomationProperties::SetAutomationId(controls.advanced, L"RestoreAdvancedSettings");
        StackPanel settings;
        settings.Spacing(12);
        settings.HorizontalAlignment(HorizontalAlignment::Stretch);
        size_t visibleSettings = 0;
        for (const auto& item : preview.checklist.items) {
            StackPanel row;
            row.Spacing(4);
            const auto label = restoreSettingLabel(item.keyPath);
            row.Children().Append(text(label ? ccgsl::trs(label) : utf8ToWide(item.keyPath), L""));
            TextBox box;
            box.HorizontalAlignment(HorizontalAlignment::Stretch);
            box.Text(utf8ToWide(item.keyPath == "__attribution__"
                ? preview.targetServerName : item.suggestedValue));
            box.PlaceholderText(ccgsl::tr(L"留空，恢复后再设置"));
            Automation::AutomationProperties::SetAutomationId(box,
                L"RestoreSetting:" + utf8ToWide(item.keyPath));
            row.Children().Append(box);
            CheckBox use;
            use.Content(box_value(ccgsl::tr(L"使用推荐值")));
            use.IsChecked(!item.suggestedValue.empty());
            use.IsEnabled(!item.suggestedValue.empty());
            Automation::AutomationProperties::SetAutomationId(use,
                L"RestoreSuggested:" + utf8ToWide(item.keyPath));
            // Editing a value selects the typed value, rather than silently
            // accepting the old recommendation behind the displayed text.
            const auto weakToggle = make_weak(use);
            const auto weakBox = make_weak(box);
            const auto suggested = utf8ToWide(item.suggestedValue);
            box.TextChanged([weakToggle, weakBox, expected = item.suggestedValue](auto const&, auto const&) {
                if (const auto input = weakBox.get(); input && winrt::to_string(input.Text()) != expected)
                    if (const auto toggle = weakToggle.get()) toggle.IsChecked(false);
            });
            use.Checked([weakBox, suggested](auto const&, auto const&) {
                if (const auto input = weakBox.get()) input.Text(suggested);
            });
            row.Children().Append(use);
            if (item.keyPath != "__attribution__") {
                settings.Children().Append(row);
                ++visibleSettings;
            }
            controls.settings->push_back({item.keyPath, box, use});
        }
        controls.advanced.Content(settings);
        if (visibleSettings > 0) panel.Children().Append(controls.advanced);
    }

    controls.details.Header(box_value(ccgsl::tr(L"查看备份详情")));
    controls.details.IsExpanded(false);
    controls.details.HorizontalAlignment(HorizontalAlignment::Stretch);
    controls.details.HorizontalContentAlignment(HorizontalAlignment::Stretch);
    Automation::AutomationProperties::SetAutomationId(controls.details, L"RestoreDetails");
    std::wstring detail = ccgsl::trs(L"恢复位置：") + targetPath;
    detail += ccgsl::trs(L"\n新增文件：") + std::to_wstring(preview.classification.newCount);
    if (preview.parts > 1)
        detail += ccgsl::trs(L"\n备份分为 ") + std::to_wstring(preview.parts) + ccgsl::trs(L" 份，已检查完整性。");
    if (preview.cloudInit.present) {
        detail += L"\nMinecraft " + utf8ToWide(preview.cloudInit.minecraftVersion);
        detail += L" · " + utf8ToWide(preview.cloudInit.serverType);
        if (!preview.cloudInit.coreVersion.empty()) detail += L" " + utf8ToWide(preview.cloudInit.coreVersion);
        if (preview.cloudInit.javaMajor > 0) detail += L" · Java " + std::to_wstring(preview.cloudInit.javaMajor);
    }
    controls.details.Content(text(detail, L"RestoreTechnicalDetails"));
    panel.Children().Append(controls.details);
    auto privacy = text(ccgsl::trs(L"云端管理员可读取备份。"), L"RestorePrivacyNotice");
    privacy.FontSize(12);
    privacy.Opacity(0.65);
    panel.Children().Append(privacy);

    controls.content.MaxHeight(400);
    controls.content.HorizontalScrollMode(ScrollMode::Disabled);
    controls.content.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    controls.content.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    controls.content.HorizontalContentAlignment(HorizontalAlignment::Stretch);
    controls.content.Content(panel);
    return controls;
}

inline void attachRestoreConfirmControls(
    winrt::Microsoft::UI::Xaml::Controls::ContentDialog const& dialog,
    RestoreConfirmControls const& controls)
{
    dialog.Content(controls.content);
    applyCloudDialogLayout(dialog);
    dialog.PrimaryButtonText(ccgsl::tr(L"智能恢复（推荐）"));
    dialog.SecondaryButtonText(ccgsl::tr(L"手动配置"));
    dialog.CloseButtonText(ccgsl::tr(L"取消"));
    dialog.DefaultButton(winrt::Microsoft::UI::Xaml::Controls::ContentDialogButton::Close);
    const bool identityAccepted = !controls.identityCheck || winrt::unbox_value_or<bool>(
        controls.identityCheck.IsChecked(), false);
    dialog.IsPrimaryButtonEnabled(controls.smartRestoreAvailable && identityAccepted);
    dialog.IsSecondaryButtonEnabled(identityAccepted);
    if (!controls.identityCheck) return;
    const auto weak = winrt::make_weak(dialog);
    controls.identityCheck.Checked([weak, smart = controls.smartRestoreAvailable](auto const&, auto const&) {
        if (const auto current = weak.get()) {
            current.IsPrimaryButtonEnabled(smart);
            current.IsSecondaryButtonEnabled(true);
        }
    });
    controls.identityCheck.Unchecked([weak](auto const&, auto const&) {
        if (const auto current = weak.get()) {
            current.IsPrimaryButtonEnabled(false);
            current.IsSecondaryButtonEnabled(false);
        }
    });
}

inline cloud::RestoreChecklist restoreConfirmDecisions(const cloud::RestoreChecklist& original,
                                                        const RestoreConfirmControls& controls)
{
    auto decided = original;
    for (const auto& row : *controls.settings) {
        const bool use = winrt::unbox_value_or<bool>(row.useSuggested.IsChecked(), false);
        const auto typed = winrt::to_string(row.box.Text());
        (void)cloud::decideChecklistItem(decided, row.keyPath, typed, use && !typed.empty());
    }
    return decided;
}

} // namespace ccgsl::ui
