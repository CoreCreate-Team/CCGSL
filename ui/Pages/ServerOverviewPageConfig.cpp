#include "pch.h"
#include "ServerOverviewPage.xaml.h"
#if __has_include("ServerOverviewPage.g.cpp")
#include "ServerOverviewPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLRconClient.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLSteamEgg.h"
#include "ui/AppBus.h"

#include <winrt/Windows.UI.h>

#include <algorithm>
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

    // 概览页:资源监控 + 信息面板(在线玩家/模组插件/配置概览)+ 右侧操作。
    // 每服务器设置(名称/Java/内存/JVM/核心/编码/Egg 变量)已独立到
    // 「服务器设置」页面(ui/Pages/ServerSettingsPage)。
    void ServerOverviewPage::LoadConfig()
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const json cfg = ccgsl::ui::serverDetailConfig(snapshot);
        if (!cfg.is_object()) return;
        UpdateSteamVisibility();
        UpdateSteamPorts(cfg);
        LoadConfigOverview();
        RefreshPlayers();
        RefreshMods();
    }

    void ServerOverviewPage::UpdateSteamPorts(const json& cfg)
    {
        // 右侧边栏端口信息:连接端口(实际启动参数/配置值)与 RCON 端口(实际
        // 配置文件值)分开显示,不回退到 egg 的默认端口误导用户。
        const auto gameTb = GamePortsText();
        const auto rconTb = RconPortText();
        if (!gameTb || !rconTb) {
            return;
        }
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        const json extra = ccgsl::jget(cfg, "extra_data", json::object());

        const std::vector<std::string> conn = collectSteamConnPorts(extra);
        std::wstring gameText;
        if (conn.empty()) {
            gameText = L"连接端口: 未设置";
        } else {
            gameText = L"连接端口: ";
            for (size_t i = 0; i < conn.size(); ++i) {
                if (i > 0) {
                    gameText += L", ";
                }
                gameText += ccgsl::utf8ToWide(conn[i]);
            }
        }
        gameTb.Text(hstring(gameText));

        auto lease = snapshot.acquireLease();
        if (!lease) return;
        applySteamRconPort(extra, name, rconTb);
    }

}
