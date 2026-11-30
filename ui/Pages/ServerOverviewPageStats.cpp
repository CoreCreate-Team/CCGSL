#include "pch.h"
#include "ServerOverviewPage.xaml.h"
#if __has_include("ServerOverviewPage.g.cpp")
#include "ServerOverviewPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLJsonSafe.h"
#include <winrt/Microsoft.UI.Xaml.Automation.h>

#include "core/CCGSLModInfo.h"
#include "core/CCGSLRconClient.h"
#include "core/CCGSLResourceMonitor.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerProcess.h"
#include "core/CCGSLSteamEgg.h"
#include "ui/AppBus.h"

#include <winrt/Windows.UI.h>

#include <algorithm>
#include <chrono>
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

    void ServerOverviewPage::RefreshPlayers()
    {
        // Called on every output batch: keep it cheap. The list is only
        // rebuilt when the player set actually changes.
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        const auto players = ccgsl::CCGSLServerProcess::instance().onlinePlayers(name);
        if (players == m_lastPlayers) {
            return;
        }
        m_lastPlayers = players;
        const auto panel = PlayersPanel();
        if (!panel) {
            return;
        }
        panel.Children().Clear();
        for (const auto& p : players) {
            Grid row{};
            ColumnDefinition iconCol{};
            iconCol.Width(GridLength{ 40.0 });
            ColumnDefinition textCol{};
            textCol.Width(GridLength{ 1.0, GridUnitType::Star });
            row.ColumnDefinitions().Append(iconCol);
            row.ColumnDefinitions().Append(textCol);

            PersonPicture avatar{};
            avatar.Width(30.0);
            avatar.Height(30.0);
            avatar.DisplayName(hstring(p));
            avatar.Margin(Thickness{ 0, 0, 8, 0 });
            row.Children().Append(avatar);

            TextBlock nameText{};
            nameText.Text(hstring(p));
            nameText.VerticalAlignment(VerticalAlignment::Center);
            nameText.TextTrimming(TextTrimming::CharacterEllipsis);
            Grid::SetColumn(nameText, 1);
            row.Children().Append(nameText);

            panel.Children().Append(row);
            LoadAvatar(avatar, p);
        }
        if (const auto empty = PlayersEmptyText()) {
            empty.Visibility(players.empty() ? Visibility::Visible : Visibility::Collapsed);
        }
    }

    void ServerOverviewPage::LoadConfigOverview()
    {
        // 配置概览:读取 server.properties,两列显示(键名 + 控件),
        // true/false → ToggleSwitch,其余 → TextBox;行数不限可滚动。
        const auto grid = ConfigPropsGrid();
        if (!grid) {
            return;
        }
        const auto emptyText = ConfigEmptyText();
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        const std::string dir = ccgsl::ui::serverDetailDirectory(snapshot);
        if (dir.empty()) return;
        const std::string path = dir + "/server.properties";
        // 这一读必须重试,并且**不能把"读成空"当成"文件不存在"**:
        // 服务端处理会改配置的指令时会重写 server.properties(先截断、再写入),
        // 被那个窗口命中时 readFile 返回空串。旧代码把两者混为一谈,于是用户看到
        // 「服务器开着、发了条指令回概览页 ⇒ 配置概览显示未找到 server.properties」
        // —— 文件明明在。见 readFileStable 的注释与自测里的并发写用例。
        std::string content;
        int attempts = 0;
        bool readOk = false;
        bool exists = false;
        long long size = 0;
        {
            auto lease = snapshot.acquireLease();
            if (!lease) return;
            readOk = ccgsl::readFileStable(path, content, 4, 40, &attempts);
            size = ccgsl::fileSize(path);
            exists = ccgsl::fileExists(path);
        }
        if (!snapshot.current()) return;
        grid.RowDefinitions().Clear();
        grid.Children().Clear();
        m_configProps.clear();
        if (readOk && attempts > 1) {
            CCGSL_LOG_INFO("ov: server.properties 前 " + std::to_string(attempts - 1)
                           + " 轮读到空/只读到半截,第 " + std::to_string(attempts)
                           + " 轮拿到稳定内容 " + std::to_string(content.size())
                           + " 字节(服务端重写竞态) path=" + path);
        }
        if (!readOk) {
            if (exists) {
                // A writer may have truncated the existing file to zero bytes.
                // Existence, rather than size, distinguishes busy from missing.
                CCGSL_LOG_WARNING("ov: server.properties 尚未读到稳定内容 size="
                                  + std::to_string(size) + " path=" + path);
                if (emptyText) {
                    emptyText.Text(hstring{ ccgsl::tr(L"服务器正在更新 server.properties。请稍候，或稍后刷新页面。") });
                    emptyText.Visibility(Visibility::Visible);
                }
                if (m_configRetryCount < kMaxConfigRetry) {
                    ++m_configRetryCount;
                    scheduleConfigReload(150);
                } else {
                    CCGSL_LOG_WARNING("ov: 自动重读 " + std::to_string(kMaxConfigRetry)
                                      + " 次仍读不到,停止重试 path=" + path);
                }
                return;
            }
            // 真的没有这个文件(首次启动前就是这样):如实说明**查的是哪个路径**,
            // 免得"未找到"三个字让人无从下手。
            CCGSL_LOG_INFO("ov: 未找到 server.properties name=" + name + " path=" + path);
            if (emptyText) {
                emptyText.Text(hstring{ ccgsl::trs(L"未找到 server.properties。服务器启动后会自动生成此文件。")
                                        + L"\n" + ccgsl::trs(L"查找位置:") + H(path) });
                emptyText.Visibility(Visibility::Visible);
            }
            return;
        }
        m_configRetryCount = 0;
        if (emptyText) {
            emptyText.Text(hstring{ ccgsl::tr(L"未找到 server.properties。服务器启动后会自动生成此文件。") });
            emptyText.Visibility(Visibility::Collapsed);
        }
        // F-570:改调 core 的单一解析实现。这里用**保序**视图
        // (parseKeyValueLinesOrdered):这个网格是按文件顺序建行的,
        // 换成 map 会变成按 key 排序 —— 那是没被要求的可见变化。
        // 重复键:两条都成行(与收敛前逐字相同,收敛前也没去重)。
        for (const auto& kv : ccgsl::parseKeyValueLinesOrdered(content)) {
            const std::string& key = kv.first;
            const std::string& value = kv.second;
            RowDefinition rd;
            rd.Height(GridLengthHelper::Auto());
            grid.RowDefinitions().Append(rd);
            const int rowIdx = static_cast<int>(grid.RowDefinitions().Size()) - 1;

            TextBlock label;
            const wchar_t* zh = configLabelZh(key);
            label.Text(zh ? ccgsl::tr(zh) : H(key));
            label.VerticalAlignment(VerticalAlignment::Center);
            label.Margin(ThicknessHelper::FromLengths(0, 0, 10, 0));
            label.Opacity(0.75);
            label.TextTrimming(TextTrimming::CharacterEllipsis);
            // 悬停显示原始键名,方便对照 server.properties 修改。
            if (zh) {
                ToolTipService::SetToolTip(label, box_value(H(key)));
            }
            grid.Children().Append(label);
            Grid::SetRow(label, rowIdx);
            Grid::SetColumn(label, 0);

            ConfigProp prop;
            prop.key = key;
            prop.isBool = (value == "true" || value == "false");
            if (prop.isBool) {
                ToggleSwitch toggle;
                toggle.IsOn(value == "true");
                toggle.OnContent(nullptr);
                toggle.OffContent(nullptr);
                toggle.Margin(ThicknessHelper::FromLengths(0, 2, 0, 2));
                grid.Children().Append(toggle);
                Grid::SetRow(toggle, rowIdx);
                Grid::SetColumn(toggle, 1);
                prop.toggle = toggle;
            } else {
                TextBox box;
                box.Text(H(value));
                box.Margin(ThicknessHelper::FromLengths(0, 1, 0, 1));
                grid.Children().Append(box);
                Grid::SetRow(box, rowIdx);
                Grid::SetColumn(box, 1);
                prop.box = box;
            }
            m_configProps.push_back(std::move(prop));
        }
    }

    // 稍后重读配置概览(单次定时器):给"文件正被重写"的窗口留出时间,
    // 而不是在 UI 线程里 sleep 或在同一个 tick 里忙等。
    void ServerOverviewPage::scheduleConfigReload(int delayMs)
    {
        if (m_configRetryTimer) {
            return; // 已排了一次
        }
        m_configRetryTimer = DispatcherQueue().CreateTimer();
        m_configRetryTimer.Interval(std::chrono::milliseconds(delayMs));
        m_configRetryTimer.IsRepeating(false);
        const auto weak = get_weak();
        m_configRetryTimer.Tick([weak](auto&&, auto&&) {
            if (const auto strong = weak.get()) {
                auto* page = strong.get();
                page->m_configRetryTimer.Stop();
                page->m_configRetryTimer = nullptr;
                page->LoadConfigOverview();
            }
        });
        m_configRetryTimer.Start();
    }

    void ServerOverviewPage::SaveConfigOverview()
    {
        // 逐行重写 server.properties:匹配到的键替换为新值,
        // 注释/空行/未知行原样保留;完成后提示结果。
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string dir = ccgsl::ui::serverDetailDirectory(snapshot);
        if (dir.empty()) return;
        const std::string path = dir + "/server.properties";
        auto lease = snapshot.acquireLease();
        if (!lease) return;
        const std::string content = ccgsl::readFile(path);
        if (content.empty() || m_configProps.empty()) {
            return;
        }
        std::istringstream iss(content);
        std::string line;
        std::ostringstream out;
        while (std::getline(iss, line)) {
            const std::string t = ccgsl::trim(line);
            bool replaced = false;
            if (!t.empty() && t[0] != '#') {
                const size_t eq = t.find('=');
                if (eq != std::string::npos) {
                    const std::string key = ccgsl::trim(t.substr(0, eq));
                    for (const auto& p : m_configProps) {
                        if (p.key != key) {
                            continue;
                        }
                        std::string newValue;
                        if (p.isBool) {
                            newValue = (p.toggle && p.toggle.IsOn()) ? "true" : "false";
                        } else if (p.box) {
                            newValue = ccgsl::wideToUtf8(p.box.Text().c_str());
                        }
                        out << key << "=" << newValue << "\n";
                        replaced = true;
                        break;
                    }
                }
            }
            if (!replaced) {
                out << line << "\n";
            }
        }
        const bool ok = ccgsl::writeFile(path, out.str());
        lease = {};
        if (!snapshot.current()) return;
        StatusText().Text(ok ? ccgsl::tr(L"配置概览已保存") : ccgsl::tr(L"配置保存失败"));
    }

    void ServerOverviewPage::RefreshMods()
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string dir = ccgsl::ui::serverDetailDirectory(snapshot);
        if (dir.empty()) return;
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, dir, snapshot]() {
            auto lease = snapshot.acquireLease();
            if (!lease) return;
            const std::vector<ccgsl::ModInfoEntry> mods = ccgsl::enumerateServerResources(dir);
            lease = {};
            ccgsl::AppBus::instance().dispatch([weak, mods, snapshot]() {
                if (const auto strong = weak.get(); strong && snapshot.current()) {
                    strong.get()->ApplyModInfo(mods);
                }
            });
        });
    }

    void ServerOverviewPage::ToggleResourceDisabled(const std::wstring& fileName, bool disabled)
    {
        // 文件改名放到工作线程:目标是网络盘/机械盘时重命名也可能卡住,
        // 不能占着 UI 线程。改完再回 UI 刷新列表。
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        const std::string dir = ccgsl::ui::serverDetailDirectory(snapshot);
        if (dir.empty()) return;
        const bool running = ccgsl::CCGSLServerProcess::instance().isRunning(name);
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, dir, fileName, disabled, running, snapshot]() {
            auto lease = snapshot.acquireLease();
            if (!lease) return;
            std::string error;
            const bool ok = ccgsl::setResourceDisabled(dir, fileName, disabled, error);
            lease = {};
            ccgsl::AppBus::instance().dispatch([weak, ok, error, disabled, running, snapshot]() {
                const auto strong = weak.get();
                if (!strong || !snapshot.current()) {
                    return;
                }
                strong.get()->RefreshMods();
                if (const auto status = strong.get()->StatusText()) {
                    if (!ok) {
                        status.Text(hstring(std::wstring(ccgsl::tr(L"操作失败: "))
                                             + ccgsl::utf8ToWide(error)));
                    } else if (running) {
                        // 服务器运行中改名不会影响已经加载的类,得说清楚。
                        status.Text(ccgsl::tr(disabled ? L"已禁用(服务器正在运行,重启后生效)"
                                                       : L"已启用(服务器正在运行,重启后生效)"));
                    } else {
                        status.Text(ccgsl::tr(disabled ? L"已禁用该模组/插件" : L"已启用该模组/插件"));
                    }
                }
            });
        });
    }

    void ServerOverviewPage::ApplyModInfo(const std::vector<ccgsl::ModInfoEntry>& mods)
    {
        const auto weakThis = get_weak();
        const auto panel = ModsPanel();
        if (!panel) {
            return;
        }
        panel.Children().Clear();
        for (const auto& m : mods) {
            Grid row{};
            ColumnDefinition iconCol{};
            iconCol.Width(GridLength{ 24.0 });
            ColumnDefinition nameCol{};
            nameCol.Width(GridLength{ 1.0, GridUnitType::Star });
            ColumnDefinition verCol{};
            verCol.Width(GridLength{ 0, GridUnitType::Auto });
            row.ColumnDefinitions().Append(iconCol);
            row.ColumnDefinitions().Append(nameCol);
            row.ColumnDefinitions().Append(verCol);

            FontIcon icon{};
            icon.Glyph(hstring(m.isMod ? L"\xE7B8" : L"\xE915"));
            icon.FontSize(14.0);
            icon.VerticalAlignment(VerticalAlignment::Center);
            row.Children().Append(icon);

            TextBlock nameText{};
            nameText.Text(hstring(m.name));
            nameText.VerticalAlignment(VerticalAlignment::Center);
            nameText.TextTrimming(TextTrimming::CharacterEllipsis);
            nameText.Margin(Thickness{ 8, 0, 8, 0 });
            Grid::SetColumn(nameText, 1);
            row.Children().Append(nameText);

            TextBlock verText{};
            verText.Text(hstring(m.version.empty() ? L"—" : m.version));
            verText.FontSize(12.0);
            verText.VerticalAlignment(VerticalAlignment::Center);
            verText.Opacity(0.75);
            Grid::SetColumn(verText, 2);
            row.Children().Append(verText);

            // 管理:禁用 / 启用。禁用 = 把 x.jar 改名为 x.jar.lock(加载器只认
            // .jar,改名即不加载),启用 = 去掉 .lock。已禁用的行整体降透明度并
            // 标注「已禁用」,避免误以为资源丢了。
            ColumnDefinition btnCol{};
            btnCol.Width(GridLength{ 0, GridUnitType::Auto });
            row.ColumnDefinitions().Append(btnCol);

            StackPanel actions{};
            actions.Orientation(Orientation::Horizontal);
            actions.Spacing(6);
            actions.VerticalAlignment(VerticalAlignment::Center);
            if (m.disabled) {
                TextBlock badge{};
                badge.Text(ccgsl::tr(L"已禁用"));
                badge.FontSize(11.0);
                badge.Opacity(0.7);
                badge.VerticalAlignment(VerticalAlignment::Center);
                actions.Children().Append(badge);
            }
            Button toggle{};
            toggle.Content(box_value(ccgsl::tr(m.disabled ? L"启用" : L"禁用")));
            toggle.FontSize(12.0);
            toggle.Padding(Thickness{ 8, 2, 8, 2 });
            Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                toggle, hstring(m.name + L" "
                                    + std::wstring(ccgsl::tr(m.disabled ? L"启用" : L"禁用"))));
            const std::wstring fileName = m.fileName;
            const bool toDisable = !m.disabled;
            toggle.Click([weakThis, fileName, toDisable](auto&&, auto&&) {
                if (const auto strong = weakThis.get()) {
                    strong.get()->ToggleResourceDisabled(fileName, toDisable);
                }
            });
            actions.Children().Append(toggle);
            Grid::SetColumn(actions, 3);
            row.Children().Append(actions);

            if (m.disabled) {
                row.Opacity(0.6);
            }
            panel.Children().Append(row);
        }
        if (const auto empty = ModsEmptyText()) {
            empty.Visibility(mods.empty() ? Visibility::Visible : Visibility::Collapsed);
        }
    }

    void ServerOverviewPage::LoadAvatar(const PersonPicture& target, const std::wstring& player)
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const auto weakTarget = winrt::make_weak(target);
        const auto load = [weakTarget, player, snapshot]() -> winrt::fire_and_forget {
            // 闭包随函数返回销毁:首次挂起前拷贝到协程帧局部变量。
            auto weakCopy = weakTarget;
            std::wstring playerCopy = player;
            auto ownerCopy = snapshot;
            try {
                winrt::Windows::Web::Http::HttpClient client{};
                const hstring url = L"https://mc-heads.net/avatar/"
                                    + winrt::Windows::Foundation::Uri::EscapeComponent(
                                        hstring(playerCopy)) + L"/40";
                const auto buf = co_await client.GetBufferAsync(winrt::Windows::Foundation::Uri{ url });
                if (!buf) {
                    co_return;
                }
                winrt::Windows::Storage::Streams::InMemoryRandomAccessStream stream{};
                co_await stream.WriteAsync(buf);
                stream.Seek(0);
                winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage image{};
                co_await image.SetSourceAsync(stream);
                if (const auto strong = weakCopy.get(); strong && ownerCopy.current()) {
                    strong.ProfilePicture(image);
                }
            } catch (...) {
            }
        };
        load();
    }

    void ServerOverviewPage::UpdateCharts()
    {
        // 中心历史(CCGSLResourceMonitor 持久保存,页面销毁重建后依然完整;
        // 切换子页面再回来不丢曲线)。
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        const auto hist = ccgsl::CCGSLResourceMonitor::instance().historyFor(name);
        m_cpuCache.clear();
        m_memCache.clear();
        m_ticks.clear();
        for (const auto& s : hist) {
            m_cpuCache.push_back(s.cpuPercent);
            m_memCache.push_back(s.memMb);
            m_ticks.push_back(s.timestampMs);
        }
        m_netCache = ccgsl::CCGSLResourceMonitor::instance().globalNetDownHistory();

        const auto updateOne = [](const winrt::Microsoft::UI::Xaml::Controls::Canvas& canvas,
                                  const winrt::Microsoft::UI::Xaml::Shapes::Polyline& line,
                                  const winrt::Microsoft::UI::Xaml::Shapes::Polygon& fill,
                                  const std::deque<double>& data, double maxVal) {
            if (!line) {
                return;
            }
            const double w = canvas.ActualWidth() > 60.0 ? canvas.ActualWidth() : 132.0;
            const double h = canvas.ActualHeight() > 20.0 ? canvas.ActualHeight() : 44.0;
            if (maxVal <= 0.0) {
                maxVal = 1.0;
            }
            winrt::Microsoft::UI::Xaml::Media::PointCollection points{};
            const size_t n = data.size();
            if (n > 0) {
                const double denom = n > 1 ? static_cast<double>(n - 1) : 1.0;
                for (size_t i = 0; i < n; ++i) {
                    const double x = 1.0 + (w - 2.0) * static_cast<double>(i) / denom;
                    const double v = std::clamp(data[i], 0.0, maxVal);
                    const double y = h - 2.0 - (h - 4.0) * v / maxVal;
                    winrt::Windows::Foundation::Point pt{};
                    pt.X = static_cast<float>(x);
                    pt.Y = static_cast<float>(y);
                    points.Append(pt);
                }
            }
            line.Points(points);
            if (fill) {
                winrt::Microsoft::UI::Xaml::Media::PointCollection area{};
                if (n > 0) {
                    winrt::Windows::Foundation::Point bottomLeft{};
                    bottomLeft.X = 1.0f;
                    bottomLeft.Y = static_cast<float>(h - 2.0);
                    area.Append(bottomLeft);
                    for (const auto& p : points) {
                        area.Append(p);
                    }
                    winrt::Windows::Foundation::Point bottomRight{};
                    bottomRight.X = static_cast<float>(w - 1.0);
                    bottomRight.Y = static_cast<float>(h - 2.0);
                    area.Append(bottomRight);
                }
                fill.Points(area);
            }
        };
        // CPU 固定 0-100 刻度;内存/网络按窗口内最大值自适应(保底避免除零)。
        updateOne(CpuChart(), CpuChartLine(), CpuChartFill(), m_cpuCache, 100.0);
        double memMax = 128.0;
        for (const double v : m_memCache) {
            memMax = std::max(memMax, v);
        }
        updateOne(MemChart(), MemChartLine(), MemChartFill(), m_memCache, memMax);
        double netMax = 1024.0;
        for (const double v : m_netCache) {
            netMax = std::max(netMax, v);
        }
        updateOne(NetChart(), NetChartLine(), NetChartFill(), m_netCache, netMax);
    }

    void ServerOverviewPage::RefreshChartsFromHistory()
    {
        m_cpuCache.clear();
        m_memCache.clear();
        m_netCache.clear();
        m_ticks.clear();
        UpdateCharts();
    }
}
