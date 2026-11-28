#include "pch.h"
#include "ConsoleCenterPage.xaml.h"
#if __has_include("ConsoleCenterPage.g.cpp")
#include "ConsoleCenterPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLResourceMonitor.h"
#include "core/CCGSLServerProcess.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"

#include <winrt/Windows.UI.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <ctime>
#include <deque>
#include <vector>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;
using namespace Microsoft::UI::Xaml::Shapes;

namespace winrt::CCGSL::implementation
{
    namespace {
    Brush cardBrush()
    {
        // 主题感知画刷:主题切换时由 ccgsl::ui::refreshThemeBrushes 统一刷新。
        return ccgsl::ui::themeBrush(L"CardBackgroundFillColorDefaultBrush", ccgsl::ui::kFallbackCardBgAlt);
    }

    // 服务器折线调色板(8 色循环;与图例色块一致)。
    const std::vector<Windows::UI::Color> kPalette = {
        Windows::UI::Color{ 0xFF, 0xE3, 0x6B, 0x4F }, // 红
        Windows::UI::Color{ 0xFF, 0x4F, 0x9D, 0xE3 }, // 蓝
        Windows::UI::Color{ 0xFF, 0x4F, 0xC9, 0x66 }, // 绿
        Windows::UI::Color{ 0xFF, 0xC9, 0x8B, 0x2E }, // 橙
        Windows::UI::Color{ 0xFF, 0x9B, 0x59, 0xB6 }, // 紫
        Windows::UI::Color{ 0xFF, 0x2E, 0xC9, 0xC0 }, // 青
        Windows::UI::Color{ 0xFF, 0xC9, 0x5D, 0x5D }, // 粉红
        Windows::UI::Color{ 0xFF, 0x8B, 0xC9, 0x4F }, // 黄绿
    };

    std::wstring fmtMb(double mb)
    {
        if (mb >= 1024.0) {
            wchar_t buf[32]{};
            swprintf_s(buf, L"%.2f GB", mb / 1024.0);
            return buf;
        }
        return std::to_wstring(static_cast<int>(std::lround(mb))) + L" MB";
    }

    std::wstring fmtRate(double bps)
    {
        if (bps >= 1024.0 * 1024.0) {
            wchar_t buf[32]{};
            swprintf_s(buf, L"%.1f MB/s", bps / 1024.0 / 1024.0);
            return buf;
        }
        if (bps >= 1024.0) {
            wchar_t buf[32]{};
            swprintf_s(buf, L"%.1f KB/s", bps / 1024.0);
            return buf;
        }
        return std::to_wstring(static_cast<int>(std::lround(bps))) + L" B/s";
    }

    std::wstring tickToHms(uint64_t tickMs)
    {
        const uint64_t nowTick = GetTickCount64();
        const uint64_t ageMs = nowTick >= tickMs ? nowTick - tickMs : 0;
        const auto t = std::chrono::system_clock::now()
                       - std::chrono::milliseconds(ageMs);
        const std::time_t tt = std::chrono::system_clock::to_time_t(t);
        std::tm ltm{};
        localtime_s(&ltm, &tt);
        wchar_t buf[16]{};
        swprintf_s(buf, L"%02d:%02d:%02d", ltm.tm_hour, ltm.tm_min, ltm.tm_sec);
        return buf;
    }
    } // namespace

    ConsoleCenterPage::ConsoleCenterPage()
    {
        InitializeComponent();
        RefreshList();
        RenderLegend();
        RenderCharts();
        AttachHovers();
        const auto weak = get_weak();
        m_stateToken = ccgsl::AppBus::instance().addStateListener([weak](const std::string&, bool) {
            if (const auto strong = weak.get()) {
                strong.get()->RefreshList();
                strong.get()->RenderLegend();
                strong.get()->RenderCharts();
            }
        });
        // 1s 刷新折线图(读取中心历史,不依赖本页采样式回调)。
        m_timer = DispatcherQueue().CreateTimer();
        m_timer.Interval(std::chrono::seconds(1));
        m_timer.IsRepeating(true);
        m_timer.Tick([weak](Microsoft::UI::Dispatching::DispatcherQueueTimer const&,
                            IInspectable const&) {
            if (const auto strong = weak.get()) {
                strong.get()->RenderCharts();
            }
        });
        m_timer.Start();
    }

    ConsoleCenterPage::~ConsoleCenterPage()
    {
        if (m_timer) {
            m_timer.Stop();
        }
        ccgsl::AppBus::instance().removeStateListener(m_stateToken);
    }

    void ConsoleCenterPage::RefreshList()
    {
        RunningList().Items().Clear();
        const auto running = ccgsl::CCGSLServerProcess::instance().runningServers();
        EmptyTip().Visibility(running.empty() ? Visibility::Visible : Visibility::Collapsed);
        for (const auto& name : running) {
            Border card;
            card.Background(cardBrush());
            card.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
            card.Padding(ThicknessHelper::FromLengths(16, 12, 16, 12));
            card.Margin(ThicknessHelper::FromLengths(0, 0, 0, 8));
            ccgsl::ui::styleCardFlat(card);

            Grid grid;
            ColumnDefinition nameCol;
            nameCol.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
            grid.ColumnDefinitions().Append(nameCol);
            ColumnDefinition btnCol;
            btnCol.Width(GridLengthHelper::Auto());
            grid.ColumnDefinitions().Append(btnCol);

            TextBlock nameTb;
            nameTb.Text(winrt::to_hstring(name));
            nameTb.FontSize(16);
            nameTb.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
            nameTb.VerticalAlignment(VerticalAlignment::Center);
            grid.Children().Append(nameTb);
            Grid::SetColumn(nameTb, 0);

            StackPanel actions;
            actions.Orientation(Orientation::Horizontal);
            actions.Spacing(8);
            Button openBtn;
            openBtn.Content(box_value(ccgsl::tr(L"打开终端")));
            openBtn.Click([name](auto&&, auto&&) {
                ccgsl::AppBus::instance().setCurrentServerName(name);
                ccgsl::AppBus::instance().openServerWindow(name);
            });
            actions.Children().Append(openBtn);
            Button stopBtn;
            stopBtn.Content(box_value(ccgsl::tr(L"停止")));
            stopBtn.Click([name](auto&&, auto&&) {
                ccgsl::CCGSLServerProcess::instance().stopServer(name);
            });
            actions.Children().Append(stopBtn);
            grid.Children().Append(actions);
            Grid::SetColumn(actions, 1);

            card.Child(grid);
            RunningList().Items().Append(card);
        }
    }

    void ConsoleCenterPage::RenderLegend()
    {
        LegendPanel().Children().Clear();
        auto running = ccgsl::CCGSLServerProcess::instance().runningServers();
        std::sort(running.begin(), running.end());
        for (size_t i = 0; i < running.size(); ++i) {
            const std::string name = running[i];
            if (!m_showServer.count(name)) {
                m_showServer[name] = true; // 新服务器默认纳入统计
            }
            Grid row;
            ColumnDefinition cbCol;
            cbCol.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
            row.ColumnDefinitions().Append(cbCol);
            ColumnDefinition swCol;
            swCol.Width(GridLengthHelper::Auto());
            row.ColumnDefinitions().Append(swCol);

            CheckBox cb;
            cb.Content(box_value(winrt::to_hstring(name)));
            cb.IsChecked(m_showServer[name]);
            const size_t colorIdx = i % kPalette.size();
            cb.Checked([this, name](auto&&, auto&&) { m_showServer[name] = true; RenderCharts(); });
            cb.Unchecked([this, name](auto&&, auto&&) { m_showServer[name] = false; RenderCharts(); });
            row.Children().Append(cb);
            Grid::SetColumn(cb, 0);

            Border swatch;
            swatch.Width(14);
            swatch.Height(14);
            swatch.CornerRadius(CornerRadiusHelper::FromUniformRadius(3));
            swatch.VerticalAlignment(VerticalAlignment::Center);
            SolidColorBrush sb;
            sb.Color(kPalette[colorIdx]);
            swatch.Background(sb);
            row.Children().Append(swatch);
            Grid::SetColumn(swatch, 1);

            LegendPanel().Children().Append(row);
        }
    }

    // 按勾选服务器计算总占用序列(CPU=百分比求和截断 100,内存=MB 求和)。
    static void computeTotals(
        const std::vector<std::string>& running,
        const std::map<std::string, bool>& show,
        std::deque<double>& totalCpu, std::deque<double>& totalMem,
        std::vector<uint64_t>& ticks)
    {
        totalCpu.clear();
        totalMem.clear();
        ticks.clear();
        size_t maxN = 0;
        std::vector<std::deque<double>> cpus, mems;
        for (const auto& name : running) {
            if (!show.count(name) || !show.at(name)) {
                continue;
            }
            const auto hist = ccgsl::CCGSLResourceMonitor::instance().historyFor(name);
            std::deque<double> c, m;
            for (const auto& s : hist) {
                c.push_back(s.cpuPercent);
                m.push_back(s.memMb);
            }
            maxN = std::max(maxN, c.size());
            cpus.push_back(std::move(c));
            mems.push_back(std::move(m));
            if (ticks.empty() && !hist.empty()) {
                for (const auto& s : hist) {
                    ticks.push_back(s.timestampMs);
                }
            }
        }
        totalCpu.assign(maxN, 0.0);
        totalMem.assign(maxN, 0.0);
        for (size_t i = 0; i < cpus.size(); ++i) {
            for (size_t j = 0; j < cpus[i].size(); ++j) {
                totalCpu[j] += cpus[i][j];
                totalMem[j] += mems[i][j];
            }
        }
        for (auto& v : totalCpu) {
            v = std::min(v, 100.0);
        }
    }

    void ConsoleCenterPage::RenderCharts()
    {
        auto running = ccgsl::CCGSLServerProcess::instance().runningServers();
        std::sort(running.begin(), running.end());
        const bool any = !running.empty();
        EmptyTip().Visibility(any ? Visibility::Collapsed : Visibility::Visible);

        const auto render = [](const Canvas& canvas,
                               const std::vector<std::pair<std::deque<double>, Windows::UI::Color>>& series,
                               const std::deque<double>* bold, double maxVal, double boldWidth) {
            if (!canvas) {
                return;
            }
            canvas.Children().Clear();
            const double w = canvas.ActualWidth() > 60.0 ? canvas.ActualWidth() : 200.0;
            const double h = canvas.ActualHeight() > 20.0 ? canvas.ActualHeight() : 44.0;
            if (maxVal <= 0.0) {
                maxVal = 1.0;
            }
            const auto draw = [&canvas, w, h, maxVal](const std::deque<double>& data, double thick,
                                                       const Windows::UI::Color& color) {
                winrt::Microsoft::UI::Xaml::Shapes::Polyline line;
                line.StrokeThickness(thick);
                line.StrokeLineJoin(PenLineJoin::Round);
                SolidColorBrush stroke;
                stroke.Color(color);
                line.Stroke(stroke);
                const size_t n = data.size();
                if (n > 0) {
                    PointCollection points{};
                    const double denom = n > 1 ? static_cast<double>(n - 1) : 1.0;
                    for (size_t i = 0; i < n; ++i) {
                        const double x = 1.0 + (w - 2.0) * static_cast<double>(i) / denom;
                        const double v = std::clamp(data[i], 0.0, maxVal);
                        const double y = h - 2.0 - (h - 4.0) * v / maxVal;
                        Windows::Foundation::Point pt{};
                        pt.X = static_cast<float>(x);
                        pt.Y = static_cast<float>(y);
                        points.Append(pt);
                    }
                    line.Points(points);
                }
                canvas.Children().Append(line);
            };
            // 总占用粗线在最底层,各服务器细线压在其上(总占用可读、分色清晰)。
            if (bold && !bold->empty()) {
                draw(*bold, boldWidth,
                     Windows::UI::Color{ 0xFF, 0xE8, 0xE8, 0xE8 });
            }
            for (const auto& [data, color] : series) {
                if (data.empty()) {
                    continue;
                }
                draw(data, 1.6, color);
            }
        };

        std::deque<double> totalCpu, totalMem;
        std::vector<uint64_t> ticks;
        computeTotals(running, m_showServer, totalCpu, totalMem, ticks);

        // CPU:每服务器一条 + 总占用。
        {
            std::vector<std::pair<std::deque<double>, Windows::UI::Color>> series;
            for (size_t i = 0; i < running.size(); ++i) {
                if (!m_showServer.count(running[i]) || !m_showServer.at(running[i])) {
                    continue;
                }
                std::deque<double> c;
                for (const auto& s :
                     ccgsl::CCGSLResourceMonitor::instance().historyFor(running[i])) {
                    c.push_back(s.cpuPercent);
                }
                series.emplace_back(std::move(c), kPalette[i % kPalette.size()]);
            }
            render(CpuTotalChart(), series, totalCpu.empty() ? nullptr : &totalCpu, 100.0, 2.4);
            const double latest = totalCpu.empty() ? 0.0 : totalCpu.back();
            CpuTotalText().Text(hstring(
                ccgsl::trs(L"总占用 ") + std::to_wstring(static_cast<int>(std::lround(latest))) + L"%"));
        }
        // 内存。
        {
            std::vector<std::pair<std::deque<double>, Windows::UI::Color>> series;
            for (size_t i = 0; i < running.size(); ++i) {
                if (!m_showServer.count(running[i]) || !m_showServer.at(running[i])) {
                    continue;
                }
                std::deque<double> m;
                for (const auto& s :
                     ccgsl::CCGSLResourceMonitor::instance().historyFor(running[i])) {
                    m.push_back(s.memMb);
                }
                series.emplace_back(std::move(m), kPalette[i % kPalette.size()]);
            }
            double memMax = 128.0;
            for (const double v : totalMem) {
                memMax = std::max(memMax, v);
            }
            render(MemTotalChart(), series, totalMem.empty() ? nullptr : &totalMem, memMax, 2.4);
            const double latest = totalMem.empty() ? 0.0 : totalMem.back();
            MemTotalText().Text(hstring(ccgsl::trs(L"总占用 ") + fmtMb(latest)));
        }
        // 网络:系统级单线。
        {
            const auto net = ccgsl::CCGSLResourceMonitor::instance().globalNetDownHistory();
            std::vector<std::pair<std::deque<double>, Windows::UI::Color>> series;
            render(NetTotalChart(), series, net.empty() ? nullptr : &net,
                   std::max(1024.0, net.empty() ? 0.0 : *std::max_element(net.begin(), net.end())),
                   2.4);
            NetTotalText().Text(hstring(ccgsl::trs(L"下载 ") + fmtRate(net.empty() ? 0.0 : net.back())));
        }
    }

    void ConsoleCenterPage::AttachHovers()
    {
        const auto tickOf = [](size_t idx, size_t n, const std::vector<uint64_t>& ticks) {
            if (idx < ticks.size()) {
                return tickToHms(ticks[idx]);
            }
            // 无时间戳(网络历史)时按 1 样本/秒近似。
            const auto t = std::chrono::system_clock::now()
                           - std::chrono::seconds(n - 1 - idx);
            const std::time_t tt = std::chrono::system_clock::to_time_t(t);
            std::tm ltm{};
            localtime_s(&ltm, &tt);
            wchar_t buf[16]{};
            swprintf_s(buf, L"%02d:%02d:%02d", ltm.tm_hour, ltm.tm_min, ltm.tm_sec);
            return std::wstring(buf);
        };
        // 悬停:指针上方显示该时间点的总占用数据与时间。
        ccgsl::ui::attachChartHover(CpuTotalChart(), [this, tickOf](double frac) {
            auto running = ccgsl::CCGSLServerProcess::instance().runningServers();
            std::sort(running.begin(), running.end());
            std::deque<double> tc, tm;
            std::vector<uint64_t> ticks;
            computeTotals(running, m_showServer, tc, tm, ticks);
            if (tc.empty()) {
                return std::wstring();
            }
            const size_t n = tc.size();
            const size_t idx = static_cast<size_t>(frac * static_cast<double>(n - 1) + 0.5);
            return ccgsl::trs(L"CPU 总占用 ") + std::to_wstring(static_cast<int>(std::lround(tc[idx])))
                   + L"% @ " + tickOf(idx, n, ticks);
        });
        ccgsl::ui::attachChartHover(MemTotalChart(), [this, tickOf](double frac) {
            auto running = ccgsl::CCGSLServerProcess::instance().runningServers();
            std::sort(running.begin(), running.end());
            std::deque<double> tc, tm;
            std::vector<uint64_t> ticks;
            computeTotals(running, m_showServer, tc, tm, ticks);
            if (tm.empty()) {
                return std::wstring();
            }
            const size_t n = tm.size();
            const size_t idx = static_cast<size_t>(frac * static_cast<double>(n - 1) + 0.5);
            return ccgsl::trs(L"内存 总占用 ") + fmtMb(tm[idx]) + L" @ " + tickOf(idx, n, ticks);
        });
        ccgsl::ui::attachChartHover(NetTotalChart(), [tickOf](double frac) {
            const auto net = ccgsl::CCGSLResourceMonitor::instance().globalNetDownHistory();
            if (net.empty()) {
                return std::wstring();
            }
            const size_t n = net.size();
            const size_t idx = static_cast<size_t>(frac * static_cast<double>(n - 1) + 0.5);
            std::vector<uint64_t> none;
            return ccgsl::trs(L"下载 ") + fmtRate(net[idx]) + L" @ " + tickOf(idx, n, none);
        });
    }

    void ConsoleCenterPage::RefreshButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshList();
        RenderLegend();
        RenderCharts();
    }
}
