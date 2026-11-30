#include "pch.h"
#include "ServerCommandPage.xaml.h"
#include <utility>
#include <stdexcept>
#if __has_include("ServerCommandPage.g.cpp")
#include "ServerCommandPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerProcess.h"
#include "ui/AppBus.h"
#include "ui/DialogUtils.h"

#include <winrt/Microsoft.UI.Xaml.Documents.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>

#include <sstream>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Documents;
using namespace Microsoft::UI::Xaml::Input;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "ServerCommandPageDetail.h"

    ServerCommandPage::ServerCommandPage()
        : ServerCommandPage(ccgsl::ui::makeServerDetailContext(
              ccgsl::AppBus::instance().currentServerName()))
    {
    }

    ServerCommandPage::ServerCommandPage(ccgsl::ui::ServerDetailContextPtr owner)
        : m_owner(std::move(owner))
    {
        InitializeComponent();
        if (!m_owner || !m_owner->snapshot().current()) {
            IsEnabled(false);
            return;
        }
        // 占位符不走遍历替换,按语言设置。
        CommandInput().PlaceholderText(ccgsl::tr(L"输入指令并按 Enter 发送，按 ↑ 或 ↓ 查看历史指令。"));
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        // Fail before registering callbacks rather than caching an enabled,
        // half-initialized console while a lifecycle write owns the instance.
        const auto cfg = ccgsl::ui::serverDetailConfig(snapshot);
        if (!cfg.is_object()) {
            throw std::runtime_error(ccgsl::wideToUtf8(
                ccgsl::trs(L"服务器正忙，请稍后重新打开终端页。")));
        }
        // Steam 游戏服务器:隐藏右侧快捷菜单(Minecraft 专用命令)。
        try {
            if (ccgsl::jget(cfg, "server_type", std::string()) == "steam") {
                QuickMenuCard().Visibility(Visibility::Collapsed);
            }
        } catch (...) {
        }
        // Weak refs: a queued dispatch may fire after this page is destroyed.
        const auto weak = get_weak();
        m_outputToken = ccgsl::AppBus::instance().addOutputListener(
            [weak](const std::string& server, const std::wstring& text) {
                if (const auto strong = weak.get()) {
                    auto* page = strong.get();
                    const auto snapshot = page->ownerSnapshot();
                    if (snapshot.current() && server == snapshot.name) {
                        page->QueueAppend(text);
                    }
                }
            });
        m_errorToken = ccgsl::AppBus::instance().addErrorListener(
            [weak](const std::string& server, const std::wstring& text) {
                if (const auto strong = weak.get()) {
                    auto* page = strong.get();
                    const auto snapshot = page->ownerSnapshot();
                    if (snapshot.current() && server == snapshot.name) {
                        page->QueueAppend(L"\n[错误分析] " + text + L"\n");
                    }
                }
            });
        // Coalesced console updates: the RichTextBlock is only touched from a
        // UI-thread timer tick (never during page load / output floods).
        m_flushTimer = DispatcherQueue().CreateTimer();
        m_flushTimer.Interval(std::chrono::milliseconds(200));
        m_flushTimer.IsRepeating(true);
        m_flushTimer.Tick([weak](auto&&, auto&&) {
            if (const auto strong = weak.get()) {
                if (strong.get()->ownerSnapshot().current()) {
                    strong.get()->FlushPending();
                }
            }
        });
        m_flushTimer.Start();
        // Backfill with the rolling buffer if the server is already running.
        const auto buffer = ccgsl::CCGSLServerProcess::instance().serverLogBuffer(name);
        if (!buffer.empty()) {
            QueueAppend(buffer);
        }
        // Deferred init: the ctor runs inside a synchronous input dispatch
        // (nav click); touching controls synchronously raises 0x8001010D
        // (cannot make an outgoing call during an input-synchronous call).
        const std::string serverDir = ccgsl::ui::serverDetailDirectory(snapshot);
        if (serverDir.empty()) return; // Keep console listeners, skip unowned file IO.
        ccgsl::AppBus::instance().dispatch([weak, serverDir, snapshot]() {
            if (const auto strong = weak.get()) {
                auto lease = snapshot.acquireLease();
                if (!lease) return;
                auto* page = strong.get();
                const auto difficulty = readDifficultyIndex(serverDir);
                lease = {};
                if (!snapshot.current()) return;
                page->m_suppressDifficulty = true;
                page->DifficultyBox().SelectedIndex(difficulty);
                page->m_suppressDifficulty = false;
                page->CommandInput().Focus(FocusState::Programmatic);
            }
        });
    }

    ServerCommandPage::~ServerCommandPage()
    {
        try {
            if (m_flushTimer) m_flushTimer.Stop();
        } catch (...) {
        }
        ccgsl::AppBus::instance().removeOutputListener(m_outputToken);
        ccgsl::AppBus::instance().removeErrorListener(m_errorToken);
    }

    void ServerCommandPage::Send()
    {
        const std::wstring cmd = CommandInput().Text().c_str();
        if (cmd.empty()) {
            return;
        }
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        auto lease = snapshot.acquireLease();
        if (!lease) return;
        if (!ccgsl::CCGSLServerProcess::instance().isRunning(name)) {
            AppendText(L"\n" + ccgsl::trs(L"[CCGSL | 提示]: 服务器未在运行。") + L"\n");
            return;
        }
        const int mode = SendModeBox().SelectedIndex();
        ccgsl::CCGSLServerProcess::instance().sendCommand(name, ccgsl::wideToUtf8(cmd), mode);
        m_history.push_back(cmd);
        m_historyPos = -1;
        CommandInput().Text(L"");
    }

    void ServerCommandPage::SendCommand(const std::wstring& cmd)
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        auto lease = snapshot.acquireLease();
        if (!lease) return;
        if (!ccgsl::CCGSLServerProcess::instance().isRunning(name)) {
            AppendText(L"\n" + ccgsl::trs(L"[CCGSL | 提示]: 服务器未在运行。") + L"\n");
            return;
        }
        const int mode = SendModeBox().SelectedIndex();
        ccgsl::CCGSLServerProcess::instance().sendCommand(name, ccgsl::wideToUtf8(cmd), mode);
    }

    bool ServerCommandPage::EnsureRunning()
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return false;
        const std::string name = snapshot.name;
        if (ccgsl::CCGSLServerProcess::instance().isRunning(name)) {
            return true;
        }
        ShowNotRunningDialog();
        return false;
    }

    void ServerCommandPage::ShowNotRunningDialog()
    {
        ContentDialog dialog;
        dialog.Title(box_value(ccgsl::tr(L"提示")));
        dialog.Content(box_value(ccgsl::tr(L"服务器尚未启动。")));
        dialog.CloseButtonText(ccgsl::tr(L"确定"));
        dialog.XamlRoot(XamlRoot());
        ccgsl::ui::applyDialogTheme(dialog);
        ccgsl::ui::showDialogTotal(dialog);
    }

    void ServerCommandPage::SendButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        Send();
    }

    void ServerCommandPage::CommandInput_KeyDown(IInspectable const&, KeyRoutedEventArgs const& e)
    {
        if (e.Key() == Windows::System::VirtualKey::Enter) {
            Send();
            e.Handled(true);
            return;
        }
        if (e.Key() == Windows::System::VirtualKey::Up) {
            if (!m_history.empty()) {
                if (m_historyPos == -1) {
                    m_historyPos = static_cast<int>(m_history.size()) - 1;
                } else if (m_historyPos > 0) {
                    --m_historyPos;
                }
                CommandInput().Text(hstring(m_history[m_historyPos]));
            }
            e.Handled(true);
            return;
        }
        if (e.Key() == Windows::System::VirtualKey::Down) {
            if (m_historyPos != -1 && m_historyPos < static_cast<int>(m_history.size()) - 1) {
                ++m_historyPos;
                CommandInput().Text(hstring(m_history[m_historyPos]));
            } else if (m_historyPos != -1) {
                m_historyPos = -1;
                CommandInput().Text(L"");
            }
            e.Handled(true);
        }
    }

    void ServerCommandPage::DifficultyBox_SelectionChanged(IInspectable const&,
                                                           SelectionChangedEventArgs const&)
    {
        if (m_suppressDifficulty) {
            return;
        }
        const int idx = DifficultyBox().SelectedIndex();
        if (idx < 0) {
            return;
        }
        const std::wstring difficulty = (idx == 0) ? L"peaceful"
                                      : (idx == 1) ? L"easy"
                                      : (idx == 2) ? L"normal"
                                      : L"hard";
        SendCommand(L"difficulty " + difficulty);
    }

    void ServerCommandPage::GamemodeButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!EnsureRunning()) {
            return;
        }
        ContentDialog dialog;
        dialog.Title(box_value(ccgsl::tr(L"游戏模式")));
        dialog.PrimaryButtonText(ccgsl::tr(L"确定"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Primary);
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        StackPanel panel;
        panel.Spacing(8);
        TextBox playerBox;
        playerBox.PlaceholderText(ccgsl::tr(L"玩家名"));
        panel.Children().Append(playerBox);
        ComboBox modeBox;
        modeBox.PlaceholderText(ccgsl::tr(L"选择模式"));
        modeBox.SelectedIndex(0);
        for (const wchar_t* label : { L"生存", L"创造", L"冒险", L"旁观" }) {
            ComboBoxItem item;
            item.Content(box_value(label));
            modeBox.Items().Append(item);
        }
        panel.Children().Append(modeBox);
        dialog.Content(panel);

        dialog.PrimaryButtonClick(
            [weak = get_weak(), snapshot = ownerSnapshot(), playerBox, modeBox](ContentDialog const&, ContentDialogButtonClickEventArgs const&) {
                const auto strong = weak.get();
                if (!strong || !snapshot.current()) return;
                auto* page = strong.get();
                const std::wstring player = playerBox.Text().c_str();
                if (player.empty()) {
                    return;
                }
                const int idx = modeBox.SelectedIndex();
                const std::wstring en = (idx == 0) ? L"survival"
                                      : (idx == 1) ? L"creative"
                                      : (idx == 2) ? L"adventure"
                                      : L"spectator";
                page->SendCommand(L"gamemode " + en + L" " + player);
            });
        ccgsl::ui::showDialogTotal(dialog);
    }

    void ServerCommandPage::WhitelistButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!EnsureRunning()) {
            return;
        }
        ContentDialog dialog;
        dialog.Title(box_value(ccgsl::tr(L"白名单")));
        dialog.PrimaryButtonText(ccgsl::tr(L"确定"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Primary);
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        StackPanel panel;
        panel.Spacing(8);
        ComboBox actionBox;
        actionBox.SelectedIndex(0);
        for (const wchar_t* label : { L"添加", L"删除" }) {
            ComboBoxItem item;
            item.Content(box_value(label));
            actionBox.Items().Append(item);
        }
        panel.Children().Append(actionBox);
        TextBox playerBox;
        playerBox.PlaceholderText(ccgsl::tr(L"玩家名"));
        panel.Children().Append(playerBox);
        dialog.Content(panel);

        dialog.PrimaryButtonClick(
            [weak = get_weak(), snapshot = ownerSnapshot(), actionBox, playerBox](ContentDialog const&, ContentDialogButtonClickEventArgs const&) {
                const auto strong = weak.get();
                if (!strong || !snapshot.current()) return;
                auto* page = strong.get();
                const std::wstring player = playerBox.Text().c_str();
                if (player.empty()) {
                    return;
                }
                const std::wstring action = actionBox.SelectedIndex() == 0 ? L"add" : L"remove";
                page->SendCommand(L"whitelist " + action + L" " + player);
            });
        ccgsl::ui::showDialogTotal(dialog);
    }

    void ServerCommandPage::OpButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!EnsureRunning()) {
            return;
        }
        ContentDialog dialog;
        dialog.Title(box_value(ccgsl::tr(L"管理员")));
        dialog.PrimaryButtonText(ccgsl::tr(L"确定"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Primary);
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        StackPanel panel;
        panel.Spacing(8);
        ComboBox actionBox;
        actionBox.SelectedIndex(0);
        for (const wchar_t* label : { L"添加", L"删除" }) {
            ComboBoxItem item;
            item.Content(box_value(label));
            actionBox.Items().Append(item);
        }
        panel.Children().Append(actionBox);
        TextBox playerBox;
        playerBox.PlaceholderText(ccgsl::tr(L"玩家名"));
        panel.Children().Append(playerBox);
        dialog.Content(panel);

        dialog.PrimaryButtonClick(
            [weak = get_weak(), snapshot = ownerSnapshot(), actionBox, playerBox](ContentDialog const&, ContentDialogButtonClickEventArgs const&) {
                const auto strong = weak.get();
                if (!strong || !snapshot.current()) return;
                auto* page = strong.get();
                const std::wstring player = playerBox.Text().c_str();
                if (player.empty()) {
                    return;
                }
                const std::wstring action = actionBox.SelectedIndex() == 0 ? L"op" : L"deop";
                page->SendCommand(action + L" " + player);
            });
        ccgsl::ui::showDialogTotal(dialog);
    }

    void ServerCommandPage::KickButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!EnsureRunning()) {
            return;
        }
        ContentDialog dialog;
        dialog.Title(box_value(ccgsl::tr(L"移出玩家")));
        dialog.PrimaryButtonText(ccgsl::tr(L"确定"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Primary);
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        TextBox playerBox;
        playerBox.PlaceholderText(ccgsl::tr(L"玩家名"));
        dialog.Content(playerBox);

        dialog.PrimaryButtonClick(
            [weak = get_weak(), snapshot = ownerSnapshot(), playerBox](ContentDialog const&, ContentDialogButtonClickEventArgs const&) {
                const auto strong = weak.get();
                if (!strong || !snapshot.current()) return;
                auto* page = strong.get();
                const std::wstring player = playerBox.Text().c_str();
                if (player.empty()) {
                    return;
                }
                page->SendCommand(L"kick " + player);
            });
        ccgsl::ui::showDialogTotal(dialog);
    }

    void ServerCommandPage::BanButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!EnsureRunning()) {
            return;
        }
        ContentDialog dialog;
        dialog.Title(box_value(ccgsl::tr(L"封禁")));
        dialog.PrimaryButtonText(ccgsl::tr(L"确定"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Primary);
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        StackPanel panel;
        panel.Spacing(8);
        ComboBox actionBox;
        actionBox.SelectedIndex(0);
        for (const wchar_t* label : { L"封禁", L"解禁" }) {
            ComboBoxItem item;
            item.Content(box_value(label));
            actionBox.Items().Append(item);
        }
        panel.Children().Append(actionBox);
        TextBox playerBox;
        playerBox.PlaceholderText(ccgsl::tr(L"玩家名"));
        panel.Children().Append(playerBox);
        dialog.Content(panel);

        dialog.PrimaryButtonClick(
            [weak = get_weak(), snapshot = ownerSnapshot(), actionBox, playerBox](ContentDialog const&, ContentDialogButtonClickEventArgs const&) {
                const auto strong = weak.get();
                if (!strong || !snapshot.current()) return;
                auto* page = strong.get();
                const std::wstring player = playerBox.Text().c_str();
                if (player.empty()) {
                    return;
                }
                const std::wstring action = actionBox.SelectedIndex() == 0 ? L"ban" : L"pardon";
                page->SendCommand(action + L" " + player);
            });
        ccgsl::ui::showDialogTotal(dialog);
    }

    void ServerCommandPage::SaveButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!EnsureRunning()) {
            return;
        }
        SendCommand(L"save-all");
    }

    void ServerCommandPage::StopButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!EnsureRunning()) {
            return;
        }
        ContentDialog dialog;
        dialog.Title(box_value(ccgsl::tr(L"关闭服务器")));
        dialog.Content(box_value(ccgsl::tr(L"确定要关闭服务器吗？")));
        dialog.PrimaryButtonText(ccgsl::tr(L"确定"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Primary);
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        const auto snapshot = ownerSnapshot();
        const auto weak = get_weak();
        dialog.PrimaryButtonClick(
            [weak, snapshot](ContentDialog const&, ContentDialogButtonClickEventArgs const&) {
                const auto strong = weak.get();
                if (!strong) return;
                auto lease = snapshot.acquireLease();
                if (!lease) return;
                ccgsl::CCGSLServerProcess::instance().stopServer(snapshot.name);
            });
        ccgsl::ui::showDialogTotal(dialog);
    }

    void ServerCommandPage::KillButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!EnsureRunning()) {
            return;
        }
        ContentDialog dialog;
        dialog.Title(box_value(ccgsl::tr(L"强制关闭")));
        dialog.Content(box_value(ccgsl::tr(L"立即强制关闭服务器？存档不会保存。")));
        dialog.PrimaryButtonText(ccgsl::tr(L"确定"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Primary);
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        const auto snapshot = ownerSnapshot();
        const auto weak = get_weak();
        dialog.PrimaryButtonClick(
            [weak, snapshot](ContentDialog const&, ContentDialogButtonClickEventArgs const&) {
                const auto strong = weak.get();
                if (!strong) return;
                auto lease = snapshot.acquireLease();
                if (!lease) return;
                ccgsl::CCGSLServerProcess::instance().killServer(snapshot.name);
            });
        ccgsl::ui::showDialogTotal(dialog);
    }

    void ServerCommandPage::ErrorAnalyzeButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!EnsureRunning()) {
            return;
        }
        Windows::ApplicationModel::DataTransfer::DataPackage pkg;
        pkg.SetText(hstring(m_buffer));
        Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(pkg);

        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        ccgsl::AppBus::instance().openServerWindowPage(name, "ai");

        ContentDialog dialog;

        dialog.Title(box_value(ccgsl::tr(L"提示")));
        dialog.Content(box_value(ccgsl::tr(L"已复制终端日志，请粘贴到左侧日志框")));
        dialog.CloseButtonText(ccgsl::tr(L"确定"));
        dialog.XamlRoot(XamlRoot());
        ccgsl::ui::applyDialogTheme(dialog);
        ccgsl::ui::showDialogTotal(dialog);
    }
}
