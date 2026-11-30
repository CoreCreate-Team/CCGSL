#include "pch.h"
#include "JavaPage.xaml.h"
#if __has_include("JavaPage.g.cpp")
#include "JavaPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLDownloadApi.h"
#include "core/CCGSLDownloadTask.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLJavaDetector.h"
#include "core/CCGSLJavaInstallPolicy.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLZipUtils.h"
#include "ui/AppBus.h"
#include "ui/AppTasks.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
// 自适应卡片挤压重排单一来源(B4b/F-500):文件作用域包含。
#include "ui/Pages/AdaptiveCardLayout.h"

#include "nlohmann/json.hpp"

#include "ui/ActionGuard.h" // 取证埋点:JavaPageDetail.h 内的同步 HTTP 埋点需要它

#include <winrt/Microsoft.UI.Xaml.Automation.h>

#include <atomic>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <mutex>
#include <vector>
#include <shellapi.h>
#include <stdexcept>
#include <winreg.h>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "JavaPageDetail.h"

    // Task ownership follows the installation, not the Java page or dialog.
    enum class JdkTaskResult { Ready, Failed, Canceled, Manual, InstallerStarted };

    std::string beginJdkInstallTask(
        const std::shared_ptr<ccgsl::java_install::Operation>& operation,
        const std::shared_ptr<JdkDownloadState>& state, const std::string& version)
    {
        auto& tasks = ccgsl::AppTasks::instance();
        const auto id = tasks.beginTask("java", ccgsl::wideToUtf8(ccgsl::trs(L"安装 Java ")) + version);
        tasks.updateTask(id, -1, ccgsl::trs(L"正在下载…"));
        tasks.setTaskCancel(id,
            [weakOperation = std::weak_ptr<ccgsl::java_install::Operation>(operation),
             weakState = std::weak_ptr<JdkDownloadState>(state), id] {
                const auto current = weakOperation.lock();
                if (!current) return;
                auto& registry = ccgsl::AppTasks::instance();
                if (current->requestCancel()) {
                    if (const auto download = weakState.lock()) download->cancel = true;
                    registry.updateTask(id, -1, ccgsl::trs(L"正在取消…"));
                } else if (current->committing()) {
                    registry.setTaskCancel(id, {});
                    registry.updateTask(id, -1, ccgsl::trs(L"正在完成配置…"));
                }
            });
        return id;
    }

    void finishJdkInstallTask(const std::string& id, JdkTaskResult result)
    {
        auto& tasks = ccgsl::AppTasks::instance();
        tasks.setTaskCancel(id, {});
        const wchar_t* status = L"安装失败";
        switch (result) {
        case JdkTaskResult::Ready: status = L"安装完成"; break;
        case JdkTaskResult::Canceled: status = L"已取消"; break;
        case JdkTaskResult::Manual: status = L"需要手动安装"; break;
        case JdkTaskResult::InstallerStarted: status = L"安装程序已打开"; break;
        case JdkTaskResult::Failed: break;
        }
        tasks.updateTask(id, -1, ccgsl::trs(status));
        tasks.endTask(id);
    }

    JavaPage::JavaPage()
    {
        InitializeComponent();
        m_arch = detectArch();
        ArchText().Text(hstring(ccgsl::trs(L"当前系统：Windows ") + ccgsl::utf8ToWide(m_arch)));
        // 默认来源:芯创云(版本卡片一键下载)。
        m_source = "openlist";
        SourceBox().SelectedIndex(2);
        // 构造期不建卡片(懒加载):BuildCards 在芯创云来源下会发一次网络请求。
        // 选源事件照常更新 m_source,但 m_ready 之前不重建列表。
        m_ready = true;
        Loaded([weak = get_weak()](IInspectable const&, RoutedEventArgs const&) {
            const auto strong = weak.get();
            if (!strong || !strong->uiAlive()) {
                return;
            }
            strong->StartInitialLoad();
        });
    }

    // 首次进入可视树的初始化(懒加载落点)。幂等。
    void JavaPage::StartInitialLoad()
    {
        if (m_initialLoadStarted) {
            return;
        }
        m_initialLoadStarted = true;
        BuildCards();
    }

    JavaPage::~JavaPage()
    {
        // 先置"已销毁":异步图标解码回来时不得再碰本页(见 uiAlive)。
        m_disposed.store(true);
    }

    bool JavaPage::BeginInstall()
    {
        if (m_installing || !(m_installOperation = ccgsl::java_install::Operation::begin())) {
            StatusText().Text(ccgsl::tr(L"Java 安装任务正在进行，请稍后再试。"));
            return false;
        }
        m_installing = true;
        return true;
    }

    void JavaPage::EndInstall(const std::shared_ptr<ccgsl::java_install::Operation>& operation)
    {
        operation->finish();
        if (m_installOperation == operation) {
            m_installing = false;
            m_installOperation.reset();
            StatusText().Text(ccgsl::tr(L""));
        }
    }

    void JavaPage::SourceBox_SelectionChanged(IInspectable const&,
                                              SelectionChangedEventArgs const&)
    {
        // SelectedItem 是 ComboBoxItem,读其 Content 文本。
        std::string s;
        if (const auto item = SourceBox().SelectedItem().try_as<ComboBoxItem>()) {
            s = winrt::to_string(winrt::unbox_value_or<hstring>(item.Content(), L""));
        }
        if (s.find("Microsoft") != std::string::npos) {
            m_source = "microsoft";
        } else if (s.find("OpenList") != std::string::npos || s.find("芯创云") != std::string::npos) {
            m_source = "openlist";
        } else {
            m_source = "adoptium";
        }
        StatusText().Text(ccgsl::tr(L""));
        if (!m_ready) {
            return; // 构造期:选源事件只更新 m_source,卡片等进可视树后再建
        }
        BuildCards();
    }

    void JavaPage::BuildCards()
    {
        const auto grid = JavaCardGrid();
        if (!grid) {
            return;
        }
        grid.Items().Clear();
        if (m_source == "openlist") {
            if (const auto panel = OpenlistPanel()) {
                panel.Visibility(Visibility::Visible);
            }
            if (const auto cardGrid = OpenlistCardGrid()) {
                if (cardGrid.Items().Size() == 0) {
                    LoadOpenlistCards();
                }
            }
            StatusText().Text(ccgsl::tr(L"选择 Java 版本即可安装。"));
            return;
        }
        if (const auto panel = OpenlistPanel()) {
            panel.Visibility(Visibility::Collapsed);
        }
        // 版本卡片:Adoptium 提供 8/11/17/21/25;Microsoft 不提供 8。
        const std::vector<int> versions = m_source == "adoptium"
            ? std::vector<int>{ 8, 11, 17, 21, 25 }
            : std::vector<int>{ 11, 17, 21, 25 };
        const auto weak = get_weak();
        for (const int v : versions) {
            const std::string sourceTag = m_source;
            const std::string ver = std::to_string(v);
            const auto onInstall = [weak, ver, sourceTag]() {
                if (const auto strong = weak.get()) {
                    if (strong->m_source == sourceTag) {
                        strong->StartInstall(ver);
                    }
                }
            };
            AppendJavaCard({ grid, hstring(L"Java " + std::to_wstring(v) + L" (LTS)"),
                           hstring((m_source == "adoptium" ? L"Temurin" : L"Microsoft")
                                   + (ccgsl::trs(L" · Windows ") + ccgsl::utf8ToWide(m_arch))
                                   + ccgsl::trs(L" · 自动配置 PATH")),
                           hstring(ccgsl::trs(L"下载安装 Java ") + std::to_wstring(v)), onInstall });
        }
        StatusText().Text(hstring(ccgsl::trs(L"共 ") + std::to_wstring(versions.size()) + ccgsl::trs(L" 个可安装版本")));
    }

    void JavaPage::AppendJavaCard(const JavaCardSpec& spec)
    {
        const auto& grid = spec.grid;
        const auto& title = spec.title;
        const auto& desc = spec.desc;
        const auto& buttonName = spec.buttonName;
        const auto& onInstall = spec.onInstall;
        if (!grid) {
            return;
        }
        Border card;
        // 自适应宽度:GridView 单元格在窄窗口收缩到视口宽度,卡片随之
        // 变窄(MaxWidth 330 封顶),内部两行布局保证内容不互相裁切。
        card.HorizontalAlignment(HorizontalAlignment::Stretch);
        card.MaxWidth(330);
        card.MinHeight(120);
        card.Margin(ThicknessHelper::FromLengths(8, 8, 8, 8));
        card.CornerRadius(CornerRadiusHelper::FromUniformRadius(10));
        card.Padding(ThicknessHelper::FromLengths(12, 10, 12, 10));
        card.Background(ccgsl::ui::themeBrush(
            L"CardBackgroundFillColorDefaultBrush", ccgsl::ui::kFallbackCardBg));
        SolidColorBrush transparentStroke;
        transparentStroke.Color(Windows::UI::Color{ 0x00, 0, 0, 0 });
        card.BorderBrush(transparentStroke);
        card.BorderThickness(ThicknessHelper::FromUniformLength(1));

        Grid g;
        // 默认并排:左侧(图标+文本,固定 200px)+ 右侧按钮(Auto);
        // 200+10+88+24+2 = 324 < 330,列和小于内容区,按钮右缘始终
        // 留在卡片圆角裁剪区之外(不再 2px 溢出进右内边距);
        // 卡片被窗口挤压到 < 320 时,经 SizeChanged 切为上下布局
        // (文本占满整行,按钮移到下行右对齐),两种形态都不挤压按钮。
        RowDefinition r0;
        r0.Height(GridLengthHelper::Auto());
        g.RowDefinitions().Append(r0);
        RowDefinition r1;
        r1.Height(GridLengthHelper::Auto());
        g.RowDefinitions().Append(r1);
        ColumnDefinition c0;
        c0.Width(GridLengthHelper::FromValueAndType(200, GridUnitType::Pixel));
        g.ColumnDefinitions().Append(c0);
        ColumnDefinition c1;
        c1.Width(GridLengthHelper::Auto());
        g.ColumnDefinitions().Append(c1);

        // 左侧:Grid(图标列 Auto + 文本列 *),文本列有限宽度才能分行。
        Grid left;
        ColumnDefinition iconCol;
        iconCol.Width(GridLengthHelper::Auto());
        left.ColumnDefinitions().Append(iconCol);
        ColumnDefinition textCol;
        textCol.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
        left.ColumnDefinitions().Append(textCol);

        // 图标:Java 官方标志(VectorLogoZone),加载失败回退咖啡杯图标。
        Border iconBox;
        iconBox.Width(52);
        iconBox.Height(52);
        iconBox.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
        iconBox.VerticalAlignment(VerticalAlignment::Top);
        iconBox.Margin(ThicknessHelper::FromLengths(0, 0, 10, 0));
        SolidColorBrush iconBg;
        iconBg.Color(Windows::UI::Color{ 0xFF, 0x53, 0x82, 0xBB });
        iconBox.Background(iconBg);
        FontIcon coffee;
        coffee.Glyph(L"\xE756");
        coffee.FontSize(26);
        SolidColorBrush white;
        white.Color(Windows::UI::Color{ 0xFF, 0xFF, 0xFF, 0xFF });
        coffee.Foreground(white);
        coffee.HorizontalAlignment(HorizontalAlignment::Center);
        coffee.VerticalAlignment(VerticalAlignment::Center);
        iconBox.Child(coffee);
        // Java 标志图覆盖在咖啡图标上;文件缺失/加载失败时透明,露出咖啡杯。
        {
            try {
                Media::Imaging::BitmapImage logoBmp;
                (void)ccgsl::ui::bitmapFromLocalFile(
                    ccgsl::assetPath("CCGSL/CoreLogos/JavaLogo.png"), 0, logoBmp, {},
                    ccgsl::ui::pageAliveGate(get_weak()),
                    ccgsl::ui::DecodeSource{ "JavaPage.xaml.cpp JavaLogo",
                                             "JavaLogo.png" });
                Image logoImg;
                logoImg.Width(52);
                logoImg.Height(52);
                logoImg.Stretch(Stretch::Uniform);
                logoImg.Source(logoBmp);
                iconBox.Child(logoImg);
            } catch (...) {
            }
        }
        left.Children().Append(iconBox);
        Grid::SetColumn(iconBox, 0);

        StackPanel texts;
        texts.Spacing(4);
        texts.VerticalAlignment(VerticalAlignment::Top);
        TextBlock titleTb;
        titleTb.Text(title);
        titleTb.FontSize(16);
        titleTb.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        texts.Children().Append(titleTb);
        TextBlock descTb;
        descTb.Text(desc);
        descTb.FontSize(11);
        descTb.Opacity(0.7);
        descTb.TextWrapping(TextWrapping::Wrap);
        descTb.MaxLines(3);
        descTb.TextTrimming(TextTrimming::CharacterEllipsis);
        texts.Children().Append(descTb);
        left.Children().Append(texts);
        Grid::SetColumn(texts, 1);
        g.Children().Append(left);
        Grid::SetRow(left, 0);
        Grid::SetColumn(left, 0);
        Grid::SetColumnSpan(left, 1);

        Button dl;
        dl.Content(box_value(ccgsl::tr(L"下载安装")));
        dl.MinWidth(88);
        dl.HorizontalAlignment(HorizontalAlignment::Right);
        dl.VerticalAlignment(VerticalAlignment::Center);
        dl.Margin(ThicknessHelper::FromLengths(10, 0, 0, 0));
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(dl, buttonName);
        if (Application::Current().Resources().HasKey(box_value(ccgsl::tr(L"AccentButtonStyle")))) {
            if (const auto st = Application::Current()
                                    .Resources()
                                    .Lookup(box_value(ccgsl::tr(L"AccentButtonStyle")))
                                    .try_as<winrt::Microsoft::UI::Xaml::Style>()) {
                dl.Style(st);
            }
        }
        dl.Click([onInstall](auto&&, auto&&) { onInstall(); });
        g.Children().Append(dl);
        Grid::SetRow(dl, 0);
        Grid::SetColumn(dl, 1);
        Grid::SetColumnSpan(dl, 1);

        card.Child(g);
        // 与下载核心卡片一致:悬停上浮 + 底部强调色横条淡入。
        ccgsl::ui::styleCardFlat(card);
        // 挤压自适应(单一来源,见 ui/Pages/AdaptiveCardLayout.h):
        // 卡片宽 < 320 时按钮移到下行(上下布局),否则并排(左列固定 200px)。
        ccgsl::ui::wireAdaptiveCardLayout(card, left, dl, c0,
                                          ccgsl::ui::AdaptiveCardMetrics{ 320, 200 });
        // 点击卡片本体同样触发安装。
        card.Tapped([onInstall](auto&&, auto&&) { onInstall(); });
        grid.Items().Append(card);
    }

    void JavaPage::OracleButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::openWebUrl("https://www.oracle.com/java/technologies/downloads/");
    }

    void JavaPage::OpenlistButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::openWebUrl("https://openlist.coreyun.net/openlist/JAVA-JDK");
    }

    void JavaPage::StartDownload(const std::string& url, const std::string& fileName,
                                 const std::string& version, long long knownSize)
    {
        const auto operation = m_installOperation;
        if (!operation) return;
        const int major = ccgsl::CCGSLJavaDetector::majorOfVersion(version);
        const auto lowerName = ccgsl::toLower(fileName);
        const bool zip = lowerName.size() >= 4 && lowerName.substr(lowerName.size() - 4) == ".zip";
        const auto parent = std::filesystem::absolute(std::filesystem::path(L"CCGSL/JDK"));
        std::error_code ec;
        if (major < 8 || major > 30 || !safeJavaInstallPath(parent)) {
            EndInstall(operation); ShowResult(L"Java 安装目录或版本无效"); return;
        }
        std::filesystem::create_directories(parent, ec);
        if (ec) { EndInstall(operation); ShowResult(L"无法创建 Java 安装目录"); return; }
        static std::atomic<unsigned long long> nextJob{0};
        const auto nonce = std::to_string(GetCurrentProcessId()) + "-"
            + std::to_string(GetTickCount64()) + "-" + std::to_string(++nextJob);
        // The detector skips __ directories. Uncommitted/failed staging must
        // not be picked up by a concurrent drive scan; successful registration
        // explicitly adds this exact validated runtime to its persisted list.
        const auto job = parent / ccgsl::utf8ToWide("__gui-" + ccgsl::cloud::cloudJavaRuntimeLeaf(major, nonce));
        if (!std::filesystem::create_directory(job, ec) || ec) {
            EndInstall(operation); ShowResult(L"无法创建独立 Java 安装目录"); return;
        }
        const bool executable = lowerName.size() >= 4 && lowerName.substr(lowerName.size() - 4) == ".exe";
        const bool msi = lowerName.size() >= 4 && lowerName.substr(lowerName.size() - 4) == ".msi";
        const std::wstring zipW = (job / (zip ? L"download.zip" : executable ? L"download.exe" : msi ? L"download.msi" : L"download.bin")).wstring();
        const std::wstring jdkDirW = (job / L"staging").wstring();

        // 纯流式下载(不带 Range,规避部分镜像对分段请求的拦截)。
        auto st = std::make_shared<JdkDownloadState>();

        ContentDialog dialog;

        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(hstring(ccgsl::trs(L"下载中 - ") + ccgsl::utf8ToWide(fileName))));
        dialog.CloseButtonText(ccgsl::tr(L"后台运行"));
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        StackPanel panel;
        panel.Spacing(8);
        panel.MinWidth(440);

        ProgressBar bar;
        bar.Minimum(0);
        bar.Maximum(100);
        bar.IsIndeterminate(true);
        panel.Children().Append(bar);

        TextBlock status;
        status.Text(ccgsl::tr(L"正在下载…"));
        status.Opacity(0.7);
        status.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(status);

        // 取消下载:置取消标记,下载循环随即退出并清理半成品。
        Button cancelBtn;
        cancelBtn.Content(box_value(ccgsl::tr(L"取消下载")));
        cancelBtn.HorizontalAlignment(HorizontalAlignment::Left);
        cancelBtn.Click([st, operation, cancelBtn, status](auto&&, auto&&) {
            if (operation->requestCancel()) {
                st->cancel = true;
                status.Text(ccgsl::tr(L"正在取消…"));
                cancelBtn.IsEnabled(false);
            } else if (operation->committing()) {
                status.Text(ccgsl::tr(L"正在完成配置…"));
                cancelBtn.IsEnabled(false);
            }
        });
        panel.Children().Append(cancelBtn);

        dialog.Content(panel);

        auto timer = dialog.DispatcherQueue().CreateTimer();
        timer.Interval(std::chrono::milliseconds(200));
        timer.IsRepeating(true);
        auto lastSample = std::make_shared<std::pair<int64_t, ULONGLONG>>(0, 0);
        timer.Tick([timer, bar, status, st, dialog, lastSample, operation, cancelBtn](auto&&, auto&&) {
            try {
                if (!st->done.load()) {
                    const int64_t recv = st->received.load();
                    const int64_t total = st->total.load();
                    const ULONGLONG now = GetTickCount64();
                    double speed = 0.0;
                    if (lastSample->first > 0 && now > lastSample->second) {
                        speed = static_cast<double>(recv - lastSample->first) * 1000.0
                                / static_cast<double>(now - lastSample->second)
                                / (1024.0 * 1024.0);
                    }
                    lastSample->first = recv;
                    lastSample->second = now;
                    std::wstring speedText;
                    if (speed >= 0.05) {
                        speedText = L" · " + std::to_wstring(speed).substr(0, 4) + L" MB/s";
                    }
                    if (total > 0) {
                        bar.IsIndeterminate(false);
                        bar.Value(static_cast<double>(recv) / static_cast<double>(total) * 100.0);
                        status.Text(hstring(
                            L"已下载 " + std::to_wstring(recv / 1024 / 1024) + L" / "
                            + std::to_wstring(total / 1024 / 1024) + L" MB" + speedText));
                    } else {
                        status.Text(hstring(
                            L"已下载 " + std::to_wstring(recv / 1024 / 1024) + L" MB" + speedText));
                    }
                } else {
                    bar.IsIndeterminate(true);
                    status.Text(ccgsl::tr(operation->canceled() ? L"正在取消…"
                        : operation->committing() ? L"正在完成配置…" : L"正在准备 Java…"));
                    if (operation->committing()) cancelBtn.IsEnabled(false);
                }
            } catch (...) {
            }
        });
        timer.Start();
        dialog.Closed([timer](ContentDialog const&, ContentDialogClosedEventArgs const&) {
            try { timer.Stop(); } catch (...) {}
        });

        const auto taskId = beginJdkInstallTask(operation, st, version);
        const auto weak = get_weak();
        try {
        ccgsl::AppBus::instance().runWorker([weak, url, zipW, jdkDirW, version, fileName, st, dialog, knownSize, operation, taskId]() {
            const bool ok = runJdkDownload(url, zipW, knownSize, st);
            const std::string err = st->error;

            ccgsl::AppBus::instance().dispatch(
                [weak, zipW, jdkDirW, version, fileName, dialog, ok, err, operation, taskId]() {
                    finishJdkInstall(weak, zipW, jdkDirW, version, fileName, dialog, operation, taskId, ok, err);
                });
        });
        } catch (...) {
            finishJdkInstallTask(taskId, JdkTaskResult::Failed);
            EndInstall(operation);
            throw;
        }

        ccgsl::ui::showDialogTotal(dialog);
    }

    void JavaPage::finishJdkInstall(const winrt::weak_ref<JavaPage>& weak,
                                    const std::wstring& zipW,
                                    const std::wstring& jdkDirW,
                                    const std::string& version,
                                    const std::string& fileName,
                                    const ContentDialog& dialog,
                                    const std::shared_ptr<ccgsl::java_install::Operation>& operation,
                                    const std::string& taskId,
                                    bool ok,
                                    const std::string& err)
    {
        // Keep the cancellation control available during extraction. Close
        // only after the worker has finished and release busy at that boundary.
        const auto finish = [weak, operation, dialog, taskId](
            const std::wstring& msg, JdkTaskResult result = JdkTaskResult::Failed) {
            finishJdkInstallTask(taskId, result);
            operation->finish();
            ccgsl::AppBus::instance().dispatch([weak, msg, operation, dialog]() {
                try { dialog.Hide(); } catch (...) {}
                if (const auto strong = weak.get()) {
                    strong->EndInstall(operation);
                }
                ccgsl::AppBus::instance().dispatch([weak, msg] {
                    if (const auto strong = weak.get()) strong->ShowResult(msg);
                    else ccgsl::AppBus::instance().showGlobalDialog(L"提示", msg);
                });
            });
        };
        if (!ok || operation->canceled()) {
            // F-452:取消文案比较走单一来源常量(不要写裸 "cancelled")。
            if (operation->canceled() || err == ccgsl::kDownloadCancelledError) {
                finish(L"已取消下载:" + ccgsl::utf8ToWide(fileName), JdkTaskResult::Canceled);
            } else {
                finish(L"下载失败:" + ccgsl::utf8ToWide(err));
            }
            return;
        }
        try {
            ccgsl::AppBus::instance().runWorker(
            [weak, zipW, jdkDirW, version, fileName, finish, operation, taskId]() {
                std::wstring msg;
                JdkTaskResult taskResult = JdkTaskResult::Failed;
                try {
                    const std::string lower = ccgsl::toLower(fileName);
                    const bool isZip = lower.size() >= 4
                                       && lower.substr(lower.size() - 4) == ".zip";
                    if (!isZip) {
                        if (operation->canceled()) { finish(L"已取消安装", JdkTaskResult::Canceled); return; }
                        const bool knownInstaller = lower.size() >= 4
                            && (lower.substr(lower.size() - 4) == ".msi" || lower.substr(lower.size() - 4) == ".exe");
                        if (!knownInstaller) { finish(L"请手动安装。文件已保存在 CCGSL/JDK 下本次安装的文件夹中。", JdkTaskResult::Manual); return; }
                        if (!operation->beginCommit()) { finish(L"已取消安装", JdkTaskResult::Canceled); return; }
                        ccgsl::AppTasks::instance().updateTask(taskId, -1, ccgsl::trs(L"正在打开安装程序…"));
                        HINSTANCE h = ShellExecuteW(
                            nullptr, L"open",
                            reinterpret_cast<LPCWSTR>(zipW.c_str()), nullptr, nullptr,
                            SW_SHOWNORMAL);
                        taskResult = reinterpret_cast<intptr_t>(h) > 32 ? JdkTaskResult::InstallerStarted : JdkTaskResult::Failed;
                        msg = (reinterpret_cast<intptr_t>(h) > 32)
                            ? L"已下载 " + ccgsl::utf8ToWide(fileName)
                                  + L" 并打开安装程序。请按向导完成安装。"
                            : L"无法打开安装程序。请从 CCGSL/JDK 下本次安装的文件夹中手动运行安装包。";
                    } else {
                        ccgsl::AppTasks::instance().updateTask(taskId, -1, ccgsl::trs(L"正在解压 Java…"));
                        const auto canceled = [operation] { return operation->canceled(); };
                        long long unpackedBytes = 0;
                        const auto entries = ccgsl::listZipEntriesEx(ccgsl::wideToUtf8(zipW.c_str()));
                        if (entries.empty() || entries.size() > 100000) {
                            finish(L"Java 安装包无效，原 Java 未更改"); return;
                        }
                        for (const auto& entry : entries) {
                            if (entry.sizeBytes < 0 || entry.sizeBytes > 4LL * 1024 * 1024 * 1024 - unpackedBytes) {
                                finish(L"Java 安装包过大，原 Java 未更改"); return;
                            }
                            unpackedBytes += entry.sizeBytes;
                        }
                        const ccgsl::ZipExtractResult r = ccgsl::extractZip(
                            ccgsl::wideToUtf8(zipW.c_str()),
                            ccgsl::wideToUtf8(jdkDirW.c_str()), false, canceled);
                        if (!r.ok) {
                            if (operation->canceled()) taskResult = JdkTaskResult::Canceled;
                            msg = operation->canceled() ? L"已取消安装，现有 Java 版本保持不变。"
                                : L"解压失败，原 Java 未更改:" + ccgsl::utf8ToWide(r.error);
                        } else {
                            // Never search the shared JDK root or a previous job.
                            std::string javaExe = findJavaExeInDir(jdkDirW);
                            if (!javaExe.empty()) {
                                // 转绝对路径(下载/解压目录基于工作目录)。
                                // 中文 JDK 目录:必须走 fsPath/fsPathUtf8,
                                // 窄串 .string() 会按 CP_ACP 乱码使注册的
                                // java.exe 路径失效(服务器启动报找不到 Java)。
                                std::error_code ecAbs;
                                javaExe = ccgsl::fsPathUtf8(std::filesystem::absolute(
                                    ccgsl::fsPath(javaExe), ecAbs));
                            }
                            if (javaExe.empty()) {
                                msg = L"无法从安装包中识别唯一的 Java 环境。请重新选择安装包。";
                            } else {
                                if (operation->canceled()) { finish(L"已取消安装，现有 Java 版本保持不变。", JdkTaskResult::Canceled); return; }
                                ccgsl::AppTasks::instance().updateTask(taskId, -1, ccgsl::trs(L"正在校验 Java…"));
                                const auto actualVersion = ccgsl::CCGSLJavaDetector::probeVersion(javaExe);
                                const int wanted = ccgsl::CCGSLJavaDetector::majorOfVersion(version);
                                const int actual = ccgsl::CCGSLJavaDetector::majorOfVersion(actualVersion);
                                if (!ccgsl::cloud::provisionJavaMajorMatches(wanted, actual)) {
                                    finish(L"Java 版本校验失败，原 Java 未更改"); return;
                                }
                                const std::filesystem::path stage(jdkDirW);
                                const auto target = stage.parent_path() / L"runtime";
                                const auto relative = ccgsl::fsPath(javaExe).lexically_relative(stage);
                                std::error_code publishError;
                                if (relative.empty() || relative.native().find(L"..") != std::wstring::npos
                                    || operation->canceled()) { finish(L"已取消安装，现有 Java 版本保持不变。",
                                        operation->canceled() ? JdkTaskResult::Canceled : JdkTaskResult::Failed); return; }
                                std::filesystem::rename(stage, target, publishError);
                                if (publishError) { finish(L"无法保存 Java 环境，原 Java 未更改"); return; }
                                javaExe = ccgsl::fsPathUtf8(target / relative);
                                std::string registrationError;
                                JavaPathConfiguration environment;
                                ccgsl::AppTasks::instance().updateTask(taskId, -1, ccgsl::trs(L"正在完成配置…"));
                                const auto finalized = ccgsl::java_install::finalize(*operation, wanted, actual,
                                    [&] { return ccgsl::CCGSLJavaDetector::registerJavaChecked(javaExe, actualVersion, registrationError); },
                                    [&] { environment = configureJavaPath(ccgsl::utf8ToWide(javaExe)); return environment.ok; });
                                using Result = ccgsl::java_install::FinalizeResult;
                                if (finalized == Result::Canceled) { taskResult = JdkTaskResult::Canceled; msg = L"已取消安装，现有 Java 版本保持不变。"; }
                                else if (finalized == Result::RegistrationFailed) msg = L"无法登记 Java 安装。现有环境变量保持不变。";
                                else if (finalized == Result::EnvironmentFailed) { taskResult = JdkTaskResult::Manual; msg = L"Java 已安装，但环境变量配置未完成。" + environment.note; }
                                else if (finalized == Result::WrongMajor) msg = L"Java 版本校验失败，原 Java 未更改";
                                else { taskResult = JdkTaskResult::Ready; msg = L"Java " + ccgsl::utf8ToWide(actualVersion) + L" 已安装。请打开新的终端窗口使用。"; }
                            }
                        }
                    }
                } catch (const std::exception& e) {
                    msg = L"安装异常:" + ccgsl::utf8ToWide(e.what());
                } catch (...) {
                    msg = L"Java 安装失败，请重试。";
                }
                finish(msg, taskResult);
            });
        } catch (...) {
            finish(L"无法开始 Java 安装，请重试。", JdkTaskResult::Failed);
        }
    }

    void JavaPage::ShowResult(const std::wstring& message)
    {
        try {
            ContentDialog dlg;
            ccgsl::ui::applyDialogTheme(dlg);
            dlg.Title(box_value(ccgsl::tr(L"提示")));
            dlg.Content(box_value(hstring(message)));
            dlg.CloseButtonText(ccgsl::tr(L"确定"));
            dlg.XamlRoot(XamlRoot());
            ccgsl::ui::applyDialogTheme(dlg);
            ccgsl::ui::showDialogTotal(dlg);
        } catch (...) {
        }
    }
}
