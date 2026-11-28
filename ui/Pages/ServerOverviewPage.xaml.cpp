#include "pch.h"
#include "ServerOverviewPage.xaml.h"
#include <utility>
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


    ServerOverviewPage::ServerOverviewPage()
        : ServerOverviewPage(ccgsl::ui::makeServerDetailContext(
              ccgsl::AppBus::instance().currentServerName()))
    {
    }

    ServerOverviewPage::ServerOverviewPage(ccgsl::ui::ServerDetailContextPtr owner)
        : m_owner(std::move(owner))
    {
        InitializeComponent();
        if (!m_owner || !m_owner->snapshot().current()) {
            IsEnabled(false);
            return;
        }
        CCGSL_LOG_INFO("ov: ctor start");
        LoadConfig();
        CCGSL_LOG_INFO("ov: loadconfig done");
        UpdateRunningState();
        CCGSL_LOG_INFO("ov: running state done");
        const auto weak = get_weak();
        m_stateToken = ccgsl::AppBus::instance().addStateListener([weak](const std::string& name, bool) {
            if (const auto strong = weak.get()) {
                const auto snapshot = strong.get()->ownerSnapshot();
                if (snapshot.current() && name == snapshot.name) {
                    strong.get()->UpdateRunningState();
                }
            }
        });
        // Online player list: refresh on every output batch (UI thread already).
        m_outputToken = ccgsl::AppBus::instance().addOutputListener([weak](const std::string& name,
                                                                          const std::wstring&) {
            if (const auto strong = weak.get()) {
                const auto snapshot = strong.get()->ownerSnapshot();
                if (snapshot.current() && name == snapshot.name) {
                    strong.get()->RefreshPlayers();
                }
            }
        });
        // Resource monitor updates(多服务器共享采样,按名过滤本服务器)。
        m_statsToken = ccgsl::CCGSLResourceMonitor::instance().addStatsListener(
            [weak](const std::string& srvName, const ccgsl::ResourceStats& stats) {
                ccgsl::AppBus::instance().dispatch([weak, srvName, stats]() {
                    if (const auto strong = weak.get()) {
                        auto* page = strong.get();
                        const auto snapshot = page->ownerSnapshot();
                        if (!snapshot.current() || srvName != snapshot.name) {
                            return; // 其他服务器的样本(监控页与详情页共享同一采样源)
                        }
                        const bool alive = stats.memMb > 0.0;
                        if (!alive) {
                            // 监控已分离/进程退出: 保持 "-" 占位(0 速率无意义)。
                            page->resetStatsPlaceholder();
                            return;
                        }
                        const int cpu = std::clamp(static_cast<int>(stats.cpuPercent), 0, 100);
                        const int memPct = std::clamp(static_cast<int>(stats.memPercent * 100.0), 0, 100);
                        page->CpuValueText().Text(hstring(std::to_wstring(cpu) + L"%"));
                        page->CpuSubText().Text(ccgsl::tr(L"进程占用"));
                        page->MemValueText().Text(fmtMb(stats.memMb));
                        page->MemSubText().Text(hstring(ccgsl::trs(L"进程占用 ") + std::to_wstring(memPct) + L"%"));
                        page->NetValueText().Text(fmtRate(stats.netDownBps));
                        page->NetSubText().Text(hstring(ccgsl::trs(L"上传 ") + fmtRate(stats.netUpBps)));
                        page->UpdateCharts();
                    }
                });
            });
        // 折线图配色: 强调色描边 + 低透明度填充。
        {
            const auto accent = accentColor();
            const auto styleChart = [accent](const winrt::Microsoft::UI::Xaml::Shapes::Polyline& line,
                                             const winrt::Microsoft::UI::Xaml::Shapes::Polygon& fill) {
                if (!line || !fill) {
                    return;
                }
                winrt::Microsoft::UI::Xaml::Media::SolidColorBrush stroke;
                stroke.Color(accent);
                line.Stroke(stroke);
                winrt::Microsoft::UI::Xaml::Media::SolidColorBrush area;
                area.Color(Windows::UI::Color{ 0x30, accent.R, accent.G, accent.B });
                fill.Fill(area);
            };
            styleChart(CpuChartLine(), CpuChartFill());
            styleChart(MemChartLine(), MemChartFill());
            styleChart(NetChartLine(), NetChartFill());
        }
        // #13 折线图悬停气泡:指针上方显示精确值 + 时间戳(中心历史缓存)。
        {
            const auto timeAt = [this](size_t idx, size_t n) -> std::wstring {
                std::wstring out;
                if (idx < m_ticks.size()) {
                    const uint64_t tick = m_ticks[idx];
                    const uint64_t nowTick = GetTickCount64();
                    const uint64_t ageMs = nowTick >= tick ? nowTick - tick : 0;
                    const auto t = std::chrono::system_clock::now()
                                   - std::chrono::milliseconds(ageMs);
                    const std::time_t tt = std::chrono::system_clock::to_time_t(t);
                    std::tm ltm{};
                    localtime_s(&ltm, &tt);
                    wchar_t timeBuf[16]{};
                    swprintf_s(timeBuf, L"%02d:%02d:%02d", ltm.tm_hour, ltm.tm_min, ltm.tm_sec);
                    out = timeBuf;
                } else if (n > 0) {
                    // 网络历史无逐样本时间戳:按 1 样本/秒近似。
                    const auto t = std::chrono::system_clock::now()
                                   - std::chrono::seconds(n - 1 - idx);
                    const std::time_t tt = std::chrono::system_clock::to_time_t(t);
                    std::tm ltm{};
                    localtime_s(&ltm, &tt);
                    wchar_t timeBuf[16]{};
                    swprintf_s(timeBuf, L"%02d:%02d:%02d", ltm.tm_hour, ltm.tm_min, ltm.tm_sec);
                    out = timeBuf;
                }
                return out;
            };
            ccgsl::ui::attachChartHover(CpuChart(), [this, timeAt](double frac) {
                if (m_cpuCache.empty()) {
                    return std::wstring();
                }
                const size_t n = m_cpuCache.size();
                const size_t idx = static_cast<size_t>(
                    frac * static_cast<double>(n - 1) + 0.5);
                return L"CPU " + std::to_wstring(static_cast<int>(std::lround(m_cpuCache[idx])))
                       + L"% @ " + timeAt(idx, n);
            });
            ccgsl::ui::attachChartHover(MemChart(), [this, timeAt](double frac) {
                if (m_memCache.empty()) {
                    return std::wstring();
                }
                const size_t n = m_memCache.size();
                const size_t idx = static_cast<size_t>(
                    frac * static_cast<double>(n - 1) + 0.5);
                return ccgsl::trs(L"内存 ") + fmtMb(m_memCache[idx]) + L" @ " + timeAt(idx, n);
            });
            ccgsl::ui::attachChartHover(NetChart(), [this, timeAt](double frac) {
                if (m_netCache.empty()) {
                    return std::wstring();
                }
                const size_t n = m_netCache.size();
                const size_t idx = static_cast<size_t>(
                    frac * static_cast<double>(n - 1) + 0.5);
                return ccgsl::trs(L"下载 ") + fmtRate(m_netCache[idx]) + L" @ " + timeAt(idx, n);
            });
        }
        LoadConfigOverview();
    }

    ServerOverviewPage::~ServerOverviewPage()
    {
        ccgsl::CCGSLResourceMonitor::instance().removeStatsListener(m_statsToken);
        ccgsl::AppBus::instance().removeStateListener(m_stateToken);
        ccgsl::AppBus::instance().removeOutputListener(m_outputToken);
        // 资源采样由进程生命周期持有(启动 attach / 退出 detach),
        // 页面销毁不影响历史连续性。
    }

    void ServerOverviewPage::ConfigSaveButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        SaveConfigOverview();
    }
}
