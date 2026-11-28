// ServerOverviewPageRuntime.cpp - 运行态与启停。
//
// 从 ServerOverviewPage.xaml.cpp 按变更轴拆出(B10-11 / F-575):运行状态回显
// (UpdateRunningState / UpdateSteamVisibility)、统计占位、启动/停止与强制停止
// 只落在本文件。类声明 ServerOverviewPage.xaml.h 未改动。

#include "pch.h"
#include "ServerOverviewPage.xaml.h"
#if __has_include("ServerOverviewPage.g.cpp")
#include "ServerOverviewPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLFolderImport.h" // serverConfigHasMcFeatures:概览页归属判定
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLRconClient.h"
#include "core/CCGSLResourceMonitor.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerProcess.h"
#include "core/CCGSLSteamEgg.h"
#include "core/CCGSLZipUtils.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"

#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Windows.UI.h>
#include <winrt/Microsoft.UI.Input.h>

#include <filesystem>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <functional>
#include <iomanip>
#include <map>
#include <sstream>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;
using namespace Microsoft::UI::Xaml::Shapes;

namespace winrt::CCGSL::implementation
{
#include "ServerOverviewPageDetail.h"

    void ServerOverviewPage::UpdateSteamVisibility()
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const json cfg = ccgsl::ui::serverDetailConfig(snapshot);
        if (!cfg.is_object()) return;
        const bool steam = ccgsl::jget(cfg, "server_type", std::string()) == "steam";
        // 只有"确认不是 MC 服务端"的自定义/脚本服务器才收成简版(与 ServerWindow
        // 的标签页归属同一判定):脚本方式并不等于"不是 MC" —— 整合包与服主自带的
        // start.sh 后面往往就是 MC 服务端,信息面板/备份存档/备份服务器/生成启动脚本
        // 对它同样有意义,不该一起藏掉。
        const bool simple = steam || !ccgsl::serverConfigHasMcFeatures(cfg);
        // (Qualified: the bare name `Visibility` is shadowed by the
        // UIElement::Visibility() property getter in class scope.)
        const winrt::Microsoft::UI::Xaml::Visibility vis =
            simple ? Visibility::Collapsed : Visibility::Visible;
        // Steam 服务器无在线玩家/模组插件,也无 server.properties:
        // 整个信息面板(玩家/模组/配置概览)收起;非 MC 的自定义脚本服务器同理。
        if (const auto info = InfoPanel()) {
            info.Visibility(simple ? Visibility::Collapsed : Visibility::Visible);
        }
        if (const auto players = PlayersColumn()) {
            players.Visibility(vis);
        }
        if (const auto mods = ModsColumn()) {
            mods.Visibility(vis);
        }
        if (const auto cfg = ConfigColumn()) {
            cfg.Visibility(simple ? Visibility::Collapsed : Visibility::Visible);
        }
        BackupSavesButton().Visibility(vis);
        BackupServerButton().Visibility(vis);
        GenRunScriptButton().Visibility(vis);
        // 端口信息卡仅 Steam 服务器显示(右侧边栏,启动按钮下方)。
        if (const auto portsCard = SteamPortsCard()) {
            portsCard.Visibility(steam ? Visibility::Visible : Visibility::Collapsed);
        }
    }

    void ServerOverviewPage::UpdateRunningState()
    {
        CCGSL_LOG_INFO("ov: UpdateRunningState enter");
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        const bool running = ccgsl::CCGSLServerProcess::instance().isRunning(name);
        // 关闭 / 强制终止 拆分(生产反馈 #10)。
        StartStopButton().Content(box_value(running ? L"关闭服务器" : L"启动服务器"));
        ForceStopButton().Visibility(running ? Visibility::Visible : Visibility::Collapsed);
        if (running) {
            // 资源采样由进程生命周期自动挂载(启动 attach / 退出 detach),
            // 详情页只消费中心历史(切换页面后回来历史依然完整)。
            // 首次启动会生成 server.properties,刷新配置概览。
            LoadConfigOverview();
        } else {
            resetStatsPlaceholder();
        }
    }

    // 无采样时的统一占位:三行数值 "-"、三行副标题(CPU/内存 = 进程占用、
    // 网络 = 系统收发),并把历史曲线重画一遍。监控分离与进程退出必须给出一致的
    // 画面 —— 两份手抄时改一处漏一处,表现就是"停服后网络行还留着旧速率"。
    void ServerOverviewPage::resetStatsPlaceholder()
    {
        CpuValueText().Text(L"-");
        CpuSubText().Text(ccgsl::tr(L"进程占用"));
        MemValueText().Text(L"-");
        MemSubText().Text(ccgsl::tr(L"进程占用"));
        NetValueText().Text(L"-");
        NetSubText().Text(ccgsl::tr(L"系统收发"));
        RefreshChartsFromHistory();
    }

    void ServerOverviewPage::StartStopButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        if (ccgsl::CCGSLServerProcess::instance().isRunning(name)) {
            // 常规关闭:按 stop_commands/stdin 发 stop 优雅退出(兜底宽限期强杀)。
            auto lease = snapshot.acquireLease();
            if (!lease) return;
            ccgsl::CCGSLServerProcess::instance().stopServer(name);
        } else {
            ccgsl::AppBus::instance().runWorker([snapshot, name]() {
                auto lease = snapshot.acquireLease();
                if (!lease) return;
                try {
                    const std::string err = ccgsl::CCGSLServerProcess::instance().startServer(name);
                    if (!err.empty()) {
                        CCGSL_LOG_WARNING("启动服务器失败: " + err);
                    }
                } catch (const std::exception& e) {
                    CCGSL_LOG_ERROR("startServer 异常: " + std::string(e.what()));
                } catch (...) {
                    CCGSL_LOG_ERROR("startServer 未知异常");
                }
            });
        }
    }

    void ServerOverviewPage::ForceStopButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        // 强制终止:立即结束进程,不做优雅停止;二次确认防误触。
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        ContentDialog dialog;
        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(ccgsl::tr(L"强制关闭服务器")));
        dialog.Content(box_value(hstring(
            ccgsl::trs(L"确定要强制关闭「") + ccgsl::utf8ToWide(name)
            + ccgsl::trs(L"」吗?\n\n强制关闭会立即终止服务器进程,不等待保存,未保存的数据可能丢失。建议优先使用「关闭服务器」正常关闭。"))));
        dialog.PrimaryButtonText(ccgsl::tr(L"强制关闭"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Close);
        dialog.XamlRoot(XamlRoot());
        ccgsl::ui::applyDialogTheme(dialog);
        const auto weak = get_weak();
        dialog.Closed([weak, name, snapshot](ContentDialog const&, ContentDialogClosedEventArgs const& args) {
            if (args.Result() != ContentDialogResult::Primary) {
                return;
            }
            if (const auto strong = weak.get()) {
                auto lease = snapshot.acquireLease();
                if (!lease) return;
                ccgsl::CCGSLServerProcess::instance().killServer(name);
                strong->StatusText().Text(ccgsl::tr(L"已强制关闭服务器"));
            }
        });
        ccgsl::ui::showDialogTotal(dialog);
    }
}
