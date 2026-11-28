#include "pch.h"
#include "SettingsPage.xaml.h"
#if __has_include("SettingsPage.g.cpp")
#include "SettingsPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLStartupController.h"
#include "core/CCGSLSystemInfo.h"
#include "core/CCGSLAiClient.h"
#include "core/CCGSLUpdateService.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"

#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>

#include "nlohmann/json.hpp"

#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "SettingsPageDetail.h"

    void SettingsPage::buildAboutCard(CardHost& host)
    {
        {
            StackPanel rows = host.begin(L"关于");

            TextBlock version;
            version.Text(W(ccgsl::trs(L"CCGSL ") + ccgsl::utf8ToWide(
                ccgsl::CCGSLUpdateService::instance().currentVersion()) + L" (Preview)"));
            version.Opacity(0.9);
            rows.Children().Append(makeRow(L"版本", version));

            TextBlock copyright;
            copyright.Text(W(ccgsl::trs(L"© 2025-2026 上海芯创和网络科技有限公司 保留所有权利")));
            copyright.Opacity(0.7);
            copyright.Margin(ThicknessHelper::FromLengths(0, 4, 0, 0));
            rows.Children().Append(copyright);

            // 开源致谢:本项目部分功能源代码参考 / 引用了以下项目。
            {
                StackPanel credits;
                credits.Spacing(4);
                credits.Margin(ThicknessHelper::FromLengths(0, 10, 0, 0));

                TextBlock creditTitle;
                creditTitle.Text(W(ccgsl::trs(L"部分功能源代码参考 / 引用了以下开源项目:")));
                creditTitle.Opacity(0.7);
                credits.Children().Append(creditTitle);

                HyperlinkButton linkMCSL2;
                linkMCSL2.Content(box_value(W(ccgsl::trs(L"MCSL2 — https://github.com/MCSLTeam/MCSL2"))));
                linkMCSL2.Padding(ThicknessHelper::FromLengths(0, 2, 0, 2));
                linkMCSL2.Click([](auto&&, auto&&) {
                    ccgsl::openWebUrl("https://github.com/MCSLTeam/MCSL2");
                });
                credits.Children().Append(linkMCSL2);

                HyperlinkButton linkDeEarthX;
                linkDeEarthX.Content(box_value(W(ccgsl::trs(L"DeEarthX — https://github.com/Tianpao/DeEarthX"))));
                linkDeEarthX.Padding(ThicknessHelper::FromLengths(0, 2, 0, 2));
                linkDeEarthX.Click([](auto&&, auto&&) {
                    ccgsl::openWebUrl("https://github.com/Tianpao/DeEarthX");
                });
                credits.Children().Append(linkDeEarthX);

                TextBlock usedTitle;
                usedTitle.Text(W(ccgsl::trs(L"本软件使用了以下开源项目 / 服务:")));
                usedTitle.Opacity(0.7);
                usedTitle.Margin(ThicknessHelper::FromLengths(0, 6, 0, 0));
                credits.Children().Append(usedTitle);

                // BMCLAPI 加速声明:核心 / Forge / 模组等下载经由 BMCLAPI 镜像加速。
                TextBlock bmclapiNote;
                bmclapiNote.Text(W(ccgsl::trs(L"核心、Forge / NeoForge 与模组下载默认经由 BMCLAPI 镜像加速。")));
                bmclapiNote.Opacity(0.7);
                credits.Children().Append(bmclapiNote);

                HyperlinkButton linkBMCLAPI;
                linkBMCLAPI.Content(box_value(W(ccgsl::trs(L"BMCLAPI — https://bmclapidoc.bangbang93.com"))));
                linkBMCLAPI.Padding(ThicknessHelper::FromLengths(0, 2, 0, 2));
                linkBMCLAPI.Click([](auto&&, auto&&) {
                    ccgsl::openWebUrl("https://bmclapidoc.bangbang93.com");
                });
                credits.Children().Append(linkBMCLAPI);

                HyperlinkButton linkMCIM;
                linkMCIM.Content(box_value(ccgsl::tr(L"MCIM(模组信息镜像,翻译 / 加速服务)— https://github.com/mcmod-info-mirror")));
                linkMCIM.Padding(ThicknessHelper::FromLengths(0, 2, 0, 2));
                linkMCIM.Click([](auto&&, auto&&) {
                    ccgsl::openWebUrl("https://github.com/mcmod-info-mirror");
                });
                credits.Children().Append(linkMCIM);

                rows.Children().Append(credits);
            }

            // 更新区:内联状态 + 进度条 + 按钮(下载/安装进度都显示在页面内)。
            {
                StackPanel updatePanel;
                updatePanel.Spacing(8);
                updatePanel.Margin(ThicknessHelper::FromLengths(0, 12, 0, 0));

                m_updateStatus = TextBlock();
                m_updateStatus.Text(W(ccgsl::trs(L"点击「检查更新」获取最新版本。")));
                m_updateStatus.Opacity(0.8);
                m_updateStatus.TextWrapping(TextWrapping::Wrap);
                updatePanel.Children().Append(m_updateStatus);

                m_updateBar = ProgressBar();
                m_updateBar.Minimum(0);
                m_updateBar.Maximum(100);
                m_updateBar.Value(0);
                m_updateBar.Height(6);
                m_updateBar.Visibility(Visibility::Collapsed);
                updatePanel.Children().Append(m_updateBar);

                StackPanel aboutBtns;
                aboutBtns.Orientation(Orientation::Horizontal);
                aboutBtns.Spacing(8);

                m_checkUpdateBtn = Button();
                m_checkUpdateBtn.Content(box_value(W(ccgsl::trs(L"检查更新"))));
                m_checkUpdateBtn.Click([](auto&&, auto&&) { ccgsl::CCGSLUpdateService::instance().check(); });
                aboutBtns.Children().Append(m_checkUpdateBtn);

                m_updateNowBtn = Button();
                m_updateNowBtn.Content(box_value(W(ccgsl::trs(L"立即更新"))));
                m_updateNowBtn.Visibility(Visibility::Collapsed);
                if (Application::Current().Resources().HasKey(box_value(ccgsl::tr(L"AccentButtonStyle")))) {
                    if (const auto st = Application::Current()
                                            .Resources()
                                            .Lookup(box_value(ccgsl::tr(L"AccentButtonStyle")))
                                            .try_as<winrt::Microsoft::UI::Xaml::Style>()) {
                        m_updateNowBtn.Style(st);
                    }
                }
                aboutBtns.Children().Append(m_updateNowBtn);

                Button logs;
                logs.Content(box_value(W(ccgsl::trs(L"打开日志文件夹"))));
                logs.Click([](auto&&, auto&&) {
                    std::error_code ec;
                    std::filesystem::create_directories("CCGSL/Logs", ec);
                    ccgsl::openLocalFile("CCGSL/Logs");
                });
                aboutBtns.Children().Append(logs);

                Button report;
                report.Content(box_value(W(ccgsl::trs(L"系统报告"))));
                report.Click([this](auto&&, auto&&) { ShowSystemReport(); });
                aboutBtns.Children().Append(report);

                updatePanel.Children().Append(aboutBtns);
                rows.Children().Append(updatePanel);
            }
            host.commit();
        }
    }

    void SettingsPage::ConfigureAutoStartServers()
    {
        const json list = ccgsl::CCGSLServerManager::instance().serverList();
        json current = json::array();
        try {
            const std::string raw = ccgsl::CCGSLConfigManager::instance().value("Server", "autoStartServers", "[]");
            current = json::parse(raw);
            if (!current.is_array()) {
                current = json::array();
            }
        } catch (...) {
            current = json::array();
        }

        ContentDialog dialog;

        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(W(ccgsl::trs(L"自启动服务器"))));
        dialog.PrimaryButtonText(ccgsl::tr(L"保存"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Primary);
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        StackPanel panel;
        panel.Spacing(6);
        std::vector<CheckBox> boxes;
        std::vector<std::string> names;
        // Track the checked state via events; the checkboxes must not be
        // touched after ShowAsync returns (dialog content is torn down).
        auto checkedFlags = std::make_shared<std::vector<bool>>();
        if (list.is_array()) {
            for (const auto& s : list) {
                if (!s.is_object()) {
                    continue;
                }
                const std::string name = s.value("name", "");
                if (name.empty()) {
                    continue;
                }
                bool checked = false;
                for (const auto& c : current) {
                    if (c.is_string() && c.get<std::string>() == name) {
                        checked = true;
                        break;
                    }
                }
                CheckBox cb;
                cb.Content(box_value(H(name)));
                cb.IsChecked(checked);
                const size_t idx = checkedFlags->size();
                checkedFlags->push_back(checked);
                cb.Checked([checkedFlags, idx](auto&&, auto&&) { (*checkedFlags)[idx] = true; });
                cb.Unchecked([checkedFlags, idx](auto&&, auto&&) { (*checkedFlags)[idx] = false; });
                panel.Children().Append(cb);
                boxes.push_back(cb);
                names.push_back(name);
            }
        }
        if (names.empty()) {
            TextBlock tb;
            tb.Text(W(ccgsl::trs(L"还没有服务器。")));
            tb.Opacity(0.7);
            panel.Children().Append(tb);
        }

        ScrollViewer sv;
        sv.MaxHeight(400);
        sv.Content(panel);
        dialog.Content(sv);

        // 点「保存」时直接快照各复选框的真实状态:Checked/Unchecked 事件在
        // 部分交互(如辅助功能 Toggle 切换)下不触发,依赖事件会丢掉勾选
        // (生产反馈:配置自启动服务器后保存无效)。
        dialog.PrimaryButtonClick(
            [boxes, checkedFlags](ContentDialog const&,
                                  ContentDialogButtonClickEventArgs const&) {
                std::string states;
                for (size_t i = 0; i < boxes.size() && i < checkedFlags->size(); ++i) {
                    bool v = false;
                    try {
                        v = boxes[i].IsChecked().GetBoolean();
                    } catch (...) {
                    }
                    (*checkedFlags)[i] = v;
                    states += v ? "1" : "0";
                }
                CCGSL_LOG_INFO("autostart dialog snapshot: boxes="
                               + std::to_string(boxes.size()) + " states=" + states);
            });

        const auto show = [checkedFlags, names, dialog]() -> fire_and_forget {
            // 闭包对象在 ConfigureAutoStartServers 返回后即销毁:协程恢复时
            // 不能再读闭包捕获(生产反馈:恢复后读到的 vector 是垃圾,导致
            // 保存空数组)。首次挂起前把所有需要的捕获拷贝进协程帧局部变量。
            auto flags = checkedFlags;
            auto nameList = names;
            ContentDialog dlg = dialog;
            try {
                const auto result = co_await dlg.ShowAsync();
                const bool isPrimary = (result == ContentDialogResult::Primary);
                CCGSL_LOG_INFO("autostart dialog closed: result="
                               + std::to_string(static_cast<int>(result))
                               + " isPrimary=" + std::to_string(isPrimary));
                if (isPrimary) {
                    json selected = json::array();
                    for (size_t i = 0; i < nameList.size(); ++i) {
                        if (i < flags->size() && (*flags)[i]) {
                            selected.push_back(nameList[i]);
                        }
                    }
                    CCGSL_LOG_INFO("autostart dialog save: flags="
                                   + std::to_string(flags->size())
                                   + " selected=" + selected.dump());
                    ccgsl::CCGSLConfigManager::instance().setValue("Server", "autoStartServers", selected);
                    CCGSL_LOG_INFO("autostart dialog save: setValue done");
                }
            } catch (const std::exception& e) {
                CCGSL_LOG_ERROR("autostart dialog save failed: " + std::string(e.what()));
            } catch (...) {
                CCGSL_LOG_ERROR("autostart dialog save failed: unknown");
            }
        };
        show();
    }

    void SettingsPage::ShowSystemReport()
    {
        // version / toolchain / OS / CPU / arch / memory.
        const std::wstring text = L"CCGSL 系统报告\n\n"
                                + ccgsl::utf8ToWide(ccgsl::systemReport());

        ContentDialog dialog;

        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(W(ccgsl::trs(L"系统报告"))));
dialog.CloseButtonText(ccgsl::tr(L"确定"));
        dialog.PrimaryButtonText(ccgsl::tr(L"复制"));
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        TextBlock tb;
        tb.Text(hstring(text));
        tb.TextWrapping(TextWrapping::Wrap);
        tb.IsTextSelectionEnabled(true);
        dialog.Content(tb);

        const auto show = [dialog, text]() -> fire_and_forget {
            // 闭包随函数返回销毁:首次挂起前拷贝到协程帧局部变量。
            ContentDialog dlg = dialog;
            std::wstring textCopy = text;
            try {
                const auto result = co_await dlg.ShowAsync();
                if (result == ContentDialogResult::Primary) {
                    Windows::ApplicationModel::DataTransfer::DataPackage pkg;
                    pkg.SetText(hstring(textCopy));
                    Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(pkg);
                }
            } catch (...) {
            }
        };
        show();
    }
}

