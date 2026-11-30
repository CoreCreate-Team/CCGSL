#include "pch.h"
#include "ServerManagerPage.xaml.h"
#if __has_include("ServerManagerPage.g.cpp")
#include "ServerManagerPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLModpackConverter.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerProcess.h"
#include "core/CCGSLSteamService.h"
#include "core/CCGSLZipUtils.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"

#include <winrt/Microsoft.UI.Xaml.Automation.h>

#include "nlohmann/json.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <thread>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;
using namespace Microsoft::UI::Xaml::Shapes;

namespace winrt::CCGSL::implementation
{
#include "ServerManagerPageDetail.h"

    ServerManagerPage::ServerManagerPage()
    {
        InitializeComponent();
        RefreshList();
        // Refresh on global list changes (marshaled to the UI thread).
        const auto weak = get_weak();
        m_serversToken = ccgsl::AppBus::instance().addServersChangedListener([weak]() {
            if (const auto strong = weak.get()) {
                strong.get()->RefreshList();
            }
        });
        m_stateToken = ccgsl::AppBus::instance().addStateListener([weak](const std::string&, bool) {
            if (const auto strong = weak.get()) {
                strong.get()->RefreshList();
            }
        });
        // 后台任务变化(部署状态)也刷新卡片。
        m_tasksToken = ccgsl::AppBus::instance().addTasksChangedListener([weak]() {
            if (const auto strong = weak.get()) {
                strong.get()->RefreshList();
            }
        });
        // 转换任务卡片的实时进度刷新(500ms;卡片不存在时为空转)。
        const auto weakTimer = get_weak();
        m_convertTimer = DispatcherQueue().CreateTimer();
        m_convertTimer.Interval(std::chrono::milliseconds(500));
        m_convertTimer.IsRepeating(true);
        m_convertTimer.Tick([weakTimer](auto&&, auto&&) {
            if (const auto strong = weakTimer.get()) {
                strong->UpdateConvertCard();
            }
        });
        m_convertTimer.Start();
    }

    ServerManagerPage::~ServerManagerPage()
    {
        // "已销毁"必须先置位:异步图标解码回来时不得再碰本页(见 uiAlive)。
        m_disposed.store(true);
        ccgsl::AppBus::instance().removeServersChangedListener(m_serversToken);
        ccgsl::AppBus::instance().removeStateListener(m_stateToken);
        ccgsl::AppBus::instance().removeTasksChangedListener(m_tasksToken);
        if (m_convertTimer) {
            try {
                m_convertTimer.Stop();
            } catch (...) {
            }
        }
    }

    void ServerManagerPage::RefreshList()
    {
        CardList().Items().Clear();
        // 骨架式加载:先渲染占位卡片,数据就绪后在同一 UI tick 序列替换。
        for (int i = 0; i < 4; ++i) {
            CardList().Items().Append(ccgsl::ui::skeletonCard());
        }
        const auto weak = get_weak();
        ccgsl::AppBus::instance().dispatch([weak]() {
            if (const auto strong = weak.get()) {
                auto* page = strong.get();
                page->CardList().Items().Clear();
                const json list = ccgsl::CCGSLServerManager::instance().serverList();
                page->m_running = ccgsl::CCGSLServerProcess::instance().runningServers();
                int count = 0;
                // 整合包转服务端后台转换中:列表顶部显示转换任务卡片。
                bool hasConvertTask = false;
                for (const auto& t : ccgsl::AppBus::instance().taskSnapshot()) {
                    if (t.active && t.kind == "convert") {
                        page->CardList().Items().Append(page->BuildConvertTaskCard(t));
                        ++count;
                        hasConvertTask = true;
                        break;
                    }
                }
                if (!hasConvertTask) {
                    page->m_convertBar = nullptr;
                    page->m_convertStatus = nullptr;
                }
                if (list.is_array()) {
                    for (const auto& server : list) {
                        if (server.is_object()) {
                            page->CardList().Items().Append(page->BuildCard(server));
                            ++count;
                        }
                    }
                }
                page->EmptyTip().Visibility(count == 0 ? Visibility::Visible : Visibility::Collapsed);
            }
        });
    }

    void ServerManagerPage::UpdateConvertCard()
    {
        try {
            if (!m_convertBar || !m_convertStatus) {
                return;
            }
            auto& svc = ccgsl::CCGSLModpackConverter::instance();
            const double pc = svc.percent();
            if (pc >= 0.0) {
                m_convertBar.IsIndeterminate(false);
                m_convertBar.Value(pc);
            } else {
                m_convertBar.IsIndeterminate(true);
            }
            m_convertStatus.Text(hstring(ccgsl::utf8ToWide(svc.statusText())));
        } catch (...) {
        }
    }

    void ServerManagerPage::StartServer(const std::string& name)
    {
        ccgsl::ui::startServerWorker(name, "启动服务器", get_weak(), nullptr);
    }

    void ServerManagerPage::StopServer(const std::string& name)
    {
        ccgsl::CCGSLServerProcess::instance().stopServer(name);
    }

    void ServerManagerPage::ForceKillServer(const std::string& name)
    {
        // 强制终止:立即结束进程;二次确认防误触(与详情页一致)。
        ContentDialog dialog;
        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(ccgsl::tr(L"强制关闭服务器")));
        dialog.Content(box_value(hstring(
            L"确定要强制关闭「" + ccgsl::utf8ToWide(name)
            + L"」吗?\n\n强制关闭会立即终止服务器进程,不等待保存,"
            + L"未保存的数据可能丢失。建议优先使用「关闭服务器」正常关闭。")));
        dialog.PrimaryButtonText(ccgsl::tr(L"强制关闭"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Close);
        dialog.XamlRoot(XamlRoot());
        ccgsl::ui::applyDialogTheme(dialog);
        const auto weak = get_weak();
        dialog.Closed([weak, name](ContentDialog const&, ContentDialogClosedEventArgs const& args) {
            if (args.Result() != ContentDialogResult::Primary) {
                return;
            }
            if (const auto strong = weak.get()) {
                ccgsl::CCGSLServerProcess::instance().killServer(name);
            }
        });
        ccgsl::ui::showDialogTotal(dialog);
    }

    void ServerManagerPage::ConfirmDelete(const std::string& name)
    {
        // Step 1: irreversible-confirmation dialog.
        ContentDialog dialog;
        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(ccgsl::tr(L"删除服务器")));
        dialog.Content(box_value(hstring(ccgsl::trs(L"确定要删除服务器「") + ccgsl::utf8ToWide(name) + ccgsl::trs(L"」？\n删除后无法撤销。"))));
        dialog.PrimaryButtonText(ccgsl::tr(L"继续"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Close);
        dialog.XamlRoot(XamlRoot());
        ccgsl::ui::applyDialogTheme(dialog);
        // Step 2 opens once the first dialog has fully closed (the Closed
        // event fires after teardown; nesting a second ShowAsync inside the
        // primary-click handler would conflict with the closing dialog).
        dialog.Closed([this, name](ContentDialog const&, ContentDialogClosedEventArgs const& args) {
            if (args.Result() != ContentDialogResult::Primary) {
                return;
            }
            TextBox nameBox;
            nameBox.PlaceholderText(ccgsl::tr(L"请输入完整的服务器名称以确认删除。"));
            ContentDialog dialog2;
            ccgsl::ui::applyDialogTheme(dialog2);
            dialog2.Title(box_value(ccgsl::tr(L"确认删除")));
            dialog2.Content(nameBox);
            dialog2.PrimaryButtonText(ccgsl::tr(L"删除"));
            dialog2.CloseButtonText(ccgsl::tr(L"取消"));
            dialog2.DefaultButton(ContentDialogButton::Close);
            dialog2.IsPrimaryButtonEnabled(false);
            dialog2.XamlRoot(XamlRoot());

            ccgsl::ui::applyDialogTheme(dialog2);
            auto dlg2 = std::make_shared<ContentDialog>(dialog2);
            nameBox.TextChanged([dlg2, name](IInspectable const& sender, TextChangedEventArgs const&) {
                const auto tb = sender.try_as<TextBox>();
                (*dlg2).IsPrimaryButtonEnabled(tb && winrt::to_string(tb.Text()) == name);
            });
            dialog2.PrimaryButtonClick([weak = get_weak(), name](ContentDialog const&, ContentDialogButtonClickEventArgs const&) {
                ccgsl::AppBus::instance().runWorker([weak, name]() {
                    ccgsl::CCGSLServerManager::instance().deleteServer(name);
                    ccgsl::AppBus::instance().dispatch([weak]() {
                        if (const auto strong = weak.get()) {
                            strong.get()->RefreshList();
                        }
                    });
                });
            });
            ccgsl::ui::showDialogTotal(dialog2);
        });
        ccgsl::ui::showDialogTotal(dialog);
    }

    void ServerManagerPage::EditServer(const std::string& name)
    {
        ccgsl::AppBus::instance().setCurrentServerName(name);
        ccgsl::AppBus::instance().openServerWindow(name);
    }

    void ServerManagerPage::EditConfig(const std::string& name)
    {
        ccgsl::AppBus::instance().setCurrentServerName(name);
        ccgsl::AppBus::instance().openServerWindowPage(name, "files");
    }

    void ServerManagerPage::OpenFolder(const std::string& name)
    {
        ccgsl::openLocalFile(ccgsl::CCGSLServerManager::instance().serverDir(name));
    }

    void ServerManagerPage::ShowResult(const std::wstring& message)
    {
        ContentDialog dialog;
        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(ccgsl::tr(L"提示")));
        dialog.Content(box_value(hstring(message)));
        dialog.CloseButtonText(ccgsl::tr(L"确定"));
        dialog.XamlRoot(XamlRoot());
        ccgsl::ui::applyDialogTheme(dialog);
        ccgsl::ui::showDialogTotal(dialog);
    }

    void ServerManagerPage::BackupServer(const std::string& name)
    {
        std::string outPath;
        if (!ccgsl::pickSaveFile(
                ccgsl::AppBus::instance().mainWindowHandle(),
                name + "_backup.zip", outPath)) {
            return;
        }
        const std::string srcDir = ccgsl::CCGSLServerManager::instance().serverDir(name);
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, srcDir, outPath]() {
            const bool ok = ccgsl::zipDirectory(srcDir, outPath);
            ccgsl::AppBus::instance().dispatch([weak, ok]() {
                if (const auto strong = weak.get()) {
                    strong.get()->ShowResult(ok ? L"服务器备份完成" : L"服务器备份失败");
                }
            });
        });
    }

    void ServerManagerPage::BackupSaves(const std::string& name)
    {
        std::string outPath;
        if (!ccgsl::pickSaveFile(
                ccgsl::AppBus::instance().mainWindowHandle(),
                name + "_saves.zip", outPath)) {
            return;
        }
        const std::string srcDir = ccgsl::CCGSLServerManager::instance().serverDir(name);
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, name, srcDir, outPath]() {
            // F-559:改调 core 的单一实现(概览页与 MCP 工具 backup_server_saves
            // 用的是同一个),页面不再自带一份复制/压缩流程 —— 两边的路径处理
            // 早就不同(这里 fsPath、core 用 utf8ToWide),维度目录规则/文案
            // 升级时也会各自漂移。语义按已定决策**接受 core**:
            //   - 缺 level-name 时 core 兜底为 "world"(页内原来直接报
            //     "读取 level-name 失败");
            //   - 失败文案由 core 给出("复制存档目录失败"/"压缩存档失败",与原
            //     文案逐字相同),成功文案仍是页内的 "存档备份完成"。
            const ccgsl::WorldBackupResult result =
                ccgsl::backupWorldSaves(srcDir, name, outPath, nullptr);
            const std::wstring message =
                result.ok ? std::wstring(L"存档备份完成") : ccgsl::utf8ToWide(result.error);
            ccgsl::AppBus::instance().dispatch([weak, message]() {
                if (const auto strong = weak.get()) {
                    strong.get()->ShowResult(message);
                }
            });
        });
    }

    void ServerManagerPage::CreateButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::AppBus::instance().requestNav("configure");
    }

    void ServerManagerPage::RefreshButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshList();
    }
}
