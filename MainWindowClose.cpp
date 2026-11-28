// MainWindowClose.cpp - 主窗口退出编排与三种弹窗。
//
// 从 MainWindow.xaml.cpp 按变化轴拆出(B10-5 / F-32):关闭策略
// (App.CloseAction)、运行中服务器判定、强关确认与三种弹窗文案的改动
// 只落在本文件。类声明 MainWindow.xaml.h 未改动。
#include "pch.h"
#include "MainWindow.xaml.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif

#include <microsoft.ui.xaml.window.h>
#include <chrono>
#include <filesystem>
#include <set>
#include <shellapi.h>

#include "core/CCGSLConfigManager.h"
#include "core/CCGSLCrashReporter.h"
#include "core/CCGSLAiSession.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerProcess.h"
#include "core/CCGSLUpdateService.h"
#include "core/CCGSLCommon.h"
#include "nlohmann/json.hpp"
#include "ui/AppBus.h"
#include "ui/ActionGuard.h"
#include "ui/PageRegistry.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
#include "ui/IconUtils.h"
#include "ui/ThemeUtils.h"
#include "ui/Pages/HomePage.xaml.h"
#include "ui/Pages/AiServerPage.xaml.h"
#include "ui/Pages/ConfigurePage.xaml.h"
#include "ui/Pages/ServerManagerPage.xaml.h"
#include "ui/Pages/DownloadPage.xaml.h"
#include "ui/Pages/ModPage.xaml.h"
#include "ui/Pages/JavaPage.xaml.h"
#include "ui/Pages/SteamPage.xaml.h"
#include "ui/Pages/ConsoleCenterPage.xaml.h"
#include "ui/Pages/TaskCenterPage.xaml.h"
#include "ui/Pages/SettingsPage.xaml.h"

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

namespace winrt::CCGSL::implementation
{
using json = nlohmann::json;

    void MainWindow::ShowCrashDialog(const std::string& name, const std::string& detail)
    {
        // 同一服务器重复弹窗抑制(弹窗未处理前不再叠加)。
        if (!m_crashPendingName.empty()) {
            return;
        }
        m_crashPendingName = name;
        try {
            ContentDialog dlg;
            dlg.Title(box_value(ccgsl::tr(L"服务器异常")));
            StackPanel panel;
            panel.Spacing(10);
            panel.MinWidth(420);
            TextBlock msg;
            msg.TextWrapping(TextWrapping::Wrap);
            msg.Text(hstring(ccgsl::trs(L"「") + ccgsl::utf8ToWide(name)
                            + ccgsl::trs(L"」服务器貌似异常崩溃(")
                            + ccgsl::utf8ToWide(detail)
                            + ccgsl::trs(L"),是否需要 AI 协助排查?")));
            panel.Children().Append(msg);
            TextBlock hint;
            hint.Text(ccgsl::tr(L"点「是」将跳转到 AI 服务器助手,自动读取该服务器日志并定位问题。"));
            hint.FontSize(12);
            hint.Opacity(0.7);
            hint.TextWrapping(TextWrapping::Wrap);
            panel.Children().Append(hint);
            dlg.Content(panel);
            dlg.PrimaryButtonText(ccgsl::tr(L"是,让 AI 排查"));
            dlg.CloseButtonText(ccgsl::tr(L"否"));
            dlg.DefaultButton(ContentDialogButton::Primary);
            dlg.XamlRoot(RootGrid().XamlRoot());
            ccgsl::ui::applyDialogTheme(dlg);
            const auto weak = get_weak();
            dlg.PrimaryButtonClick([weak, name](ContentDialog const&,
                                                ContentDialogButtonClickEventArgs const&) {
                if (const auto strong = weak.get()) {
                    strong->m_crashPendingName.clear();
                    // 官方 AI 服务条款门(未配置自有服务商时先接受条款)。
                    ccgsl::ui::ensureAiTermsThen(
                        strong->RootGrid().XamlRoot(),
                        [weak, name]() {
                            if (const auto strong2 = weak.get()) {
                                ccgsl::AppBus::instance().setCurrentServerName(name);
                                ccgsl::CCGSLAiSession::instance().send(
                                    "服务器「" + name + "」刚才异常崩溃退出了,请读取该服务器的最新日志,"
                                    "定位崩溃原因并给出修复方案。");
                                ccgsl::AppBus::instance().requestNav("aiserver");
                                ccgsl::AppBus::instance().showMainWindow();
                            }
                        },
                        [weak]() {
                            ccgsl::AppBus::instance().showGlobalDialog(
                                L"未接受服务条款",
                                L"您未接受《CCGSL AI服务条款》,无法使用官方 AI 服务。"
                                L"可在「AI 开服」页重新发起并接受条款,或在设置页填写自己的 AI 服务商。");
                        });
                }
            });
            dlg.CloseButtonClick([weak](ContentDialog const&, ContentDialogButtonClickEventArgs const&) {
                if (const auto strong = weak.get()) {
                    strong->m_crashPendingName.clear();
                }
            });
            ccgsl::ui::showDialogTotal(dlg);
        } catch (...) {
            m_crashPendingName.clear();
        }
    }

    void MainWindow::PromptCloseChoice()
    {
        try {
            if (m_closePromptOpen) {
                return; // 选择框已弹出,忽略重复的关闭请求
            }
            m_closePromptOpen = true;
            // 「记住我的选择」:CloseAction = close → 直接退出;
            // tray → 直接最小化到托盘;ask(默认)→ 弹选择框。
            const std::string saved =
                ccgsl::CCGSLConfigManager::instance().value("App", "CloseAction", "ask");
            const auto running = ccgsl::CCGSLServerProcess::instance().runningServers();
            CCGSL_LOG_INFO("close: action=" + saved + " running=" + std::to_string(running.size())
                           + " ack=" + std::to_string(m_serversAck ? 1 : 0));
            if (saved == "tray") {
                m_closePromptOpen = false;
                MinimizeToTray();
                return;
            }
            // 优先级最高:服务器未关闭提示(先于退出/最小化选择框)。
            if (!running.empty() && !m_serversAck) {
                showServersRunningPrompt(running);
                return;
            }
            if (saved == "close") {
                m_closePromptOpen = false;
                ApproveAndClose();
                return;
            }
            showCloseChoiceDialog();
        } catch (...) {
            // 任何异常都不能卡死关闭流程。
            m_closeApproved = true;
            Close();
        }
    }

    // 服务器仍在运行的退出提示(优先级高于退出/最小化选择框)。
    void MainWindow::showServersRunningPrompt(const std::vector<std::string>& running)
    {
        CCGSL_LOG_INFO("close: showServersRunningPrompt enter");
        std::wstring names;
        for (const auto& n : running) {
            names += L"\n• " + ccgsl::utf8ToWide(n);
        }
        ContentDialog dlg;
        dlg.Title(box_value(ccgsl::tr(L"服务器仍在运行")));
        dlg.Content(box_value(hstring(
            ccgsl::trs(L"以下服务器仍在运行:") + names
            + ccgsl::trs(L"\n\n退出 CCGSL 将终止这些服务器进程(不保存进度)。建议先到各服务器页面正常关闭后再退出。"))));
        dlg.PrimaryButtonText(ccgsl::tr(L"仍然退出"));
        dlg.CloseButtonText(ccgsl::tr(L"取消"));
        dlg.DefaultButton(ContentDialogButton::Close);
        dlg.XamlRoot(RootGrid().XamlRoot());
        ccgsl::ui::applyDialogTheme(dlg);
        const auto weak = get_weak();
        auto primaryChosen = std::make_shared<bool>(false);
        dlg.PrimaryButtonClick([primaryChosen](ContentDialog const&,
                                               ContentDialogButtonClickEventArgs const&) {
            *primaryChosen = true;
        });
        dlg.Closed([weak, primaryChosen](ContentDialog const&, ContentDialogClosedEventArgs const&) {
            if (const auto strong = weak.get()) {
                strong->m_closePromptOpen = false;
                if (*primaryChosen) {
                    // 已确认服务器运行中仍要退出:等本弹窗完全关闭后再继续
                    // 退出/最小化选择流程(同一时刻只能有一个 ContentDialog)。
                    strong->m_serversAck = true;
                    ccgsl::AppBus::instance().dispatch([weak]() {
                        if (const auto strong2 = weak.get()) {
                            strong2->PromptCloseChoice();
                        }
                    });
                }
            }
        });
        ccgsl::ui::showDialogTotal(dlg);
    }

    // 弹出「退出 / 最小化到托盘」选择框(默认 ask 分支);记住选择 + 按钮
    // 行为在此集中处理。
    void MainWindow::showCloseChoiceDialog()
    {
        ContentDialog dlg;
        dlg.Title(box_value(ccgsl::tr(L"退出 CCGSL")));
        CheckBox remember;
        remember.Content(box_value(ccgsl::tr(L"记住我的选择")));
        StackPanel panel;
        panel.Spacing(10);
        TextBlock msg;
        msg.Text(ccgsl::tr(L"确定要退出 CCGSL 吗?\n\n选择「最小化到系统托盘」可让软件在后台继续运行服务器,"
                          L"随时点击托盘图标恢复窗口。"));
        msg.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(msg);
        panel.Children().Append(remember);
        dlg.Content(panel);
        dlg.PrimaryButtonText(ccgsl::tr(L"退出程序"));
        dlg.SecondaryButtonText(ccgsl::tr(L"最小化到系统托盘"));
        dlg.CloseButtonText(ccgsl::tr(L"取消"));
        dlg.DefaultButton(ContentDialogButton::Close);
        dlg.XamlRoot(RootGrid().XamlRoot());
        ccgsl::ui::applyDialogTheme(dlg);
        const auto weak = get_weak();
        dlg.PrimaryButtonClick([weak, remember](ContentDialog const&,
                                                ContentDialogButtonClickEventArgs const&) {
            if (const auto strong = weak.get()) {
                strong->rememberCloseAction(remember, "close");
                strong->ApproveAndClose();
            }
        });
        dlg.SecondaryButtonClick([weak, remember](ContentDialog const&,
                                                  ContentDialogButtonClickEventArgs const&) {
            if (const auto strong = weak.get()) {
                strong->rememberCloseAction(remember, "tray");
                strong->MinimizeToTray();
            }
        });
        dlg.Closed([weak](ContentDialog const&, ContentDialogClosedEventArgs const&) {
            if (const auto strong = weak.get()) {
                strong->m_closePromptOpen = false;
            }
        });
        ccgsl::ui::showDialogTotal(dlg);
    }

    // 「记住我的选择」读取:勾选则把选择写入配置(容错)。
    void MainWindow::rememberCloseAction(const CheckBox& remember, const std::string& action)
    {
        try {
            const bool checked = remember.IsChecked() != nullptr
                                     ? remember.IsChecked().GetBoolean() : false;
            if (checked) {
                ccgsl::CCGSLConfigManager::instance().setString("App", "CloseAction", action);
            }
        } catch (...) {
        }
    }

    void MainWindow::ApproveAndClose()
    {
        try {
            const auto running = ccgsl::CCGSLServerProcess::instance().runningServers();
            if (running.empty()) {
                m_closeApproved = true;
                Close();
                return;
            }
            // 已在「服务器仍在运行」提示中确认过:直接终止并退出。
            if (m_serversAck) {
                for (const auto& n : running) {
                    try {
                        ccgsl::CCGSLServerProcess::instance().killServer(n);
                    } catch (...) {
                    }
                }
                m_closeApproved = true;
                Close();
                return;
            }
            // 有服务器正在运行:显示安全关闭提示 + 强制关闭选项。
            std::wstring names;
            for (const auto& n : running) {
                names += L"\n• " + ccgsl::utf8ToWide(n);
            }
            ContentDialog dlg;
            dlg.Title(box_value(ccgsl::tr(L"服务器仍在运行")));
            dlg.Content(box_value(hstring(
                ccgsl::trs(L"以下服务器正在运行:") + names
                + ccgsl::trs(L"\n\n「强制关闭」将先终止所有运行中的服务器进程,再退出软件。"))));
            dlg.PrimaryButtonText(ccgsl::tr(L"强制关闭"));
            dlg.CloseButtonText(ccgsl::tr(L"取消"));
            dlg.DefaultButton(ContentDialogButton::Close);
            dlg.XamlRoot(RootGrid().XamlRoot());
            ccgsl::ui::applyDialogTheme(dlg);
            const auto weak = get_weak();
            dlg.PrimaryButtonClick([weak, running](ContentDialog const&,
                                                   ContentDialogButtonClickEventArgs const&) {
                for (const auto& n : running) {
                    try {
                        ccgsl::CCGSLServerProcess::instance().killServer(n);
                    } catch (...) {
                    }
                }
                ccgsl::AppBus::instance().dispatch([weak]() {
                    if (const auto strong = weak.get()) {
                        strong->m_closeApproved = true;
                        strong->Close();
                    }
                });
            });
            ccgsl::ui::showDialogTotal(dlg);
        } catch (...) {
            // 任何异常都不能卡死关闭流程。
            m_closeApproved = true;
            Close();
        }
    }
}
