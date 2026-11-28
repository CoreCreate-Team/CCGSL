#include "pch.h"
#include "SettingsPage.xaml.h"
#if __has_include("SettingsPage.g.cpp")
#include "SettingsPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLCrashReporter.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLLocalAgent.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLStartupController.h"
#include "core/CCGSLSystemInfo.h"
#include "core/CCGSLAiClient.h"
#include "core/CCGSLMcpServer.h"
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

    void SettingsPage::buildServerSettingsCard(CardHost& host)
    {
        {
            StackPanel rows = host.begin(L"服务器设置");
            rows.Children().Append(makeRow(L"自动运行上次服务器", makeToggle("Server", "autoRunLastServer", false)));

            Button autoStartBtn;
            autoStartBtn.Content(box_value(W(ccgsl::trs(L"配置自启动服务器…"))));
            autoStartBtn.HorizontalAlignment(HorizontalAlignment::Left);
            autoStartBtn.Click([this](auto&&, auto&&) { ConfigureAutoStartServers(); });
            rows.Children().Append(makeRow(L"自动启动服务器", autoStartBtn));

            rows.Children().Append(makeRow(L"自动同意 Mojang EULA", makeToggle("Server", "acceptAllMojangEula", false)));
            rows.Children().Append(makeRow(L"停止时发送 \"stop\" 而非强杀", makeToggle("Server", "sendStopInsteadOfKill", true)));
            rows.Children().Append(makeRow(L"崩溃后自动重启", makeToggle("Server", "restartServerWhenCrashed", false)));

            // 开服目录:可更改服务器根目录文件夹(默认 Servers)。
            TextBox dirBox;
            dirBox.Text(H(ccgsl::serverRootDir()));
            dirBox.MinWidth(320);
            Button browse;
            browse.Content(box_value(W(ccgsl::trs(L"浏览…"))));
            browse.Margin(ThicknessHelper::FromLengths(8, 0, 0, 0));
            browse.Click([dirBox](auto&&, auto&&) {
                std::string path;
                if (ccgsl::pickFolder(
                        ccgsl::AppBus::instance().mainWindowHandle(), path)) {
                    dirBox.Text(H(path));
                }
            });
            dirBox.TextChanged([dirBox](auto&&, auto&&) {
                const std::string v = ccgsl::trim(winrt::to_string(dirBox.Text()));
                if (v.empty()) {
                    ccgsl::CCGSLConfigManager::instance().setValue("Server", "serverDirectory", "");
                    return;
                }
                ccgsl::CCGSLConfigManager::instance().setValue("Server", "serverDirectory", v);
            });
            Grid dirRow;
            ColumnDefinition dc0;
            dc0.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
            dirRow.ColumnDefinitions().Append(dc0);
            ColumnDefinition dc1;
            dc1.Width(GridLengthHelper::Auto());
            dirRow.ColumnDefinitions().Append(dc1);
            dirRow.Children().Append(dirBox);
            Grid::SetColumn(dirBox, 0);
            dirRow.Children().Append(browse);
            Grid::SetColumn(browse, 1);
            rows.Children().Append(makeRow(L"开服目录", dirRow));

            host.commit();
        }
    }

    void SettingsPage::buildModpackConverterCard(CardHost& host)
    {
        {
            StackPanel rows = host.begin(L"整合包转换");

            TextBox cfKey;
            cfKey.HorizontalAlignment(HorizontalAlignment::Stretch);
            cfKey.Text(H(ccgsl::CCGSLConfigManager::instance().value("ModpackConverter", "CurseForgeApiKey")));
            cfKey.PlaceholderText(ccgsl::tr(L"留空则无法转换 CurseForge 整合包"));
            rows.Children().Append(makeRow(L"CurseForge API Key", cfKey));

            rows.Children().Append(makeRow(L"镜像开关 BMCLAPI", makeToggle("ModpackConverter", "MirrorBmclapi", true)));

            rows.Children().Append(makeRow(L"过滤策略: 哈希+Modrinth", makeToggle("ModpackConverter", "FilterHashModrinth", true)));
            rows.Children().Append(makeRow(L"过滤策略: Mixin 分析", makeToggle("ModpackConverter", "FilterMixin", true)));
            rows.Children().Append(makeRow(L"过滤策略: MCmod", makeToggle("ModpackConverter", "FilterMcmod", false)));
            rows.Children().Append(makeRow(L"过滤策略: 社区数据库", makeToggle("ModpackConverter", "FilterCommunityDb", false)));

            TextBox dbUrl;
            dbUrl.HorizontalAlignment(HorizontalAlignment::Stretch);
            dbUrl.Text(H(ccgsl::CCGSLConfigManager::instance().value("ModpackConverter", "CommunityDbUrl")));
            dbUrl.PlaceholderText(ccgsl::tr(L"留空则禁用社区客户端模组数据库"));
            rows.Children().Append(makeRow(L"社区数据库 URL", dbUrl));

            Button save;
            save.Content(box_value(W(ccgsl::trs(L"保存"))));
            save.Click([cfKey, dbUrl](auto&&, auto&&) {
                ccgsl::CCGSLConfigManager::instance().setString("ModpackConverter", "CurseForgeApiKey", winrt::to_string(cfKey.Text()));
                ccgsl::CCGSLConfigManager::instance().setString("ModpackConverter", "CommunityDbUrl", winrt::to_string(dbUrl.Text()));
            });
            rows.Children().Append(makeRow(L"", save));

            host.commit();
        }
    }

    void SettingsPage::buildNewServerSettingsCard(CardHost& host)
    {
        {
StackPanel rows = host.begin(L"新建服务器设置");
rows.Children().Append(makeRow(L"默认新建服务器类型",
                makeCombo({ { L"Default", L"Noob", L"Extended", L"Import" },
                          { "Default", "Noob", "Extended", "Import" },
                          "ConfigureServer", "newServerType", "Default" })));
            rows.Children().Append(makeRow(L"仅保存全局服务器配置", makeToggle("ConfigureServer", "onlySaveGlobalServerConfig", false)));
            rows.Children().Append(makeRow(L"退出时清空新建配置", makeToggle("ConfigureServer", "clearAllNewServerConfigInProgram", false)));
            host.commit();
        }
    }

    void SettingsPage::buildDownloadSettingsCard(CardHost& host)
    {
        {
            StackPanel rows = host.begin(L"下载设置");
            // 只列真正可用的两个源(与下载页下拉一致):其余镜像从未接线,
            // 选它们会被按创云镜像处理,列在这里等于骗用户。
            rows.Children().Append(makeRow(L"下载源",
                makeCombo({ { L"创云镜像", L"FastMirror" },
                          { "CoreYun", "FastMirror" },
                          "Download", "downloadSource", "CoreYun" })));
            rows.Children().Append(makeRow(L"使用 BMCLAPI", makeToggle("Download", "useBMCLAPI", true)));
            rows.Children().Append(makeRow(L"Forge 使用 BMCLAPI", makeToggle("Download", "useBMCLAPIForForge", true)));
            rows.Children().Append(makeRow(L"NeoForge 使用 BMCLAPI", makeToggle("Download", "useBMCLAPIForNeoForge", true)));

            NumberBox threads;
            threads.Minimum(1);
            threads.Value(static_cast<double>(ccgsl::CCGSLConfigManager::instance().intValue("Download", "downloadThreads", 16)));
            threads.MinWidth(160);
            threads.HorizontalAlignment(HorizontalAlignment::Left);
            threads.ValueChanged([threads](auto&&, auto&&) {
                const double v = threads.Value();
                if (!std::isnan(v) && v >= 1.0) {
                    ccgsl::CCGSLConfigManager::instance().setInt("Download", "downloadThreads", static_cast<int>(v));
                }
            });
            rows.Children().Append(makeRow(L"下载线程数", threads));

rows.Children().Append(makeRow(L"强制并行下载", makeToggle("Download", "forceParallelDownload", false)));
            rows.Children().Append(makeRow(L"同名文件处理",
                makeCombo({ { L"询问", L"覆盖", L"停止" }, { "ask", "overwrite", "stop" },
                          "Download", "saveSameFileException", "ask" })));
            host.commit();
        }
    }

    void SettingsPage::buildConsoleSettingsCard(CardHost& host)
    {
        {
StackPanel rows = host.begin(L"终端设置");
            rows.Children().Append(makeRow(L"输出解码",
                makeCombo({ { L"utf-8", L"GB18030", L"ansi" }, { "utf-8", "GB18030", "ansi" },
                          "Console", "outputDeEncoding", "ansi" })));
            rows.Children().Append(makeRow(L"输入编码",
                makeCombo({ { L"follow", L"utf-8", L"GB18030", L"ansi" },
                          { "follow", "utf-8", "GB18030", "ansi" },
                          "Console", "inputDeEncoding", "follow" })));
rows.Children().Append(makeRow(L"快捷菜单", makeToggle("Console", "quickMenu", true)));
rows.Children().Append(makeRow(L"停止", makeToggle("Console", "clearConsoleWhenStopServer", false)));
            host.commit();
        }
    }

    void SettingsPage::buildSteamSettingsCard(CardHost& host)
    {
        {
            StackPanel rows = host.begin(L"Steam 设置");

            PasswordBox apiKey;
            apiKey.HorizontalAlignment(HorizontalAlignment::Stretch);
            apiKey.Password(H(ccgsl::CCGSLConfigManager::instance().value("Steam", "steamGridDbApiKey")));
            apiKey.PlaceholderText(ccgsl::tr(L"留空则跳过图标下载"));
            rows.Children().Append(makeRow(L"SteamGridDB API Key", apiKey));

            Button save;
            save.Content(box_value(W(ccgsl::trs(L"保存"))));
            save.Click([apiKey](auto&&, auto&&) {
                ccgsl::CCGSLConfigManager::instance().setString(
                    "Steam", "steamGridDbApiKey", winrt::to_string(apiKey.Password()));
            });
            rows.Children().Append(makeRow(L"", save));
            host.commit();
        }
    }

    void SettingsPage::buildMcpCard(CardHost& host)
    {
        {
            StackPanel rows = host.begin(L"MCP 服务");

            rows.Children().Append(makeRow(L"启用本地 MCP 服务", makeToggle("MCP", "enabled", true)));

            TextBox port;
            port.HorizontalAlignment(HorizontalAlignment::Stretch);
            port.Text(H(std::to_string(ccgsl::CCGSLConfigManager::instance().intValue("MCP", "port", 8700))));
            port.TextChanged([port](auto&&, auto&&) {
                const std::string v = ccgsl::trim(winrt::to_string(port.Text()));
                const int p = v.empty() ? 0 : std::atoi(v.c_str());
                if (p > 0 && p <= 65535) {
                    ccgsl::CCGSLConfigManager::instance().setInt("MCP", "port", p);
                }
            });
            rows.Children().Append(makeRow(L"HTTP 端口", port));

            TextBlock status;
            status.Opacity(0.7);
            status.TextWrapping(TextWrapping::Wrap);
            if (ccgsl::CCGSLMcpServer::instance().running()) {
                status.Text(W(ccgsl::trs(L"当前状态:运行中 ") + L"http://127.0.0.1:"
                              + std::to_wstring(ccgsl::CCGSLMcpServer::instance().port())
                              + L"/mcp"));
            } else {
                status.Text(W(ccgsl::trs(L"当前状态:未运行(开关或端口修改后需重启软件生效)")));
            }
            rows.Children().Append(status);

            TextBlock hint;
            hint.Text(ccgsl::tr(L"开启后,你的 AI 助手(Claude、Cursor 等)就能直接帮你查核心、装 Java、建服开服、装插件模组;也可以在命令行里接入:CCGSL.exe --mcp-stdio。"));
            hint.Opacity(0.6);
            hint.TextWrapping(TextWrapping::Wrap);
            rows.Children().Append(hint);

            host.commit();
        }
    }

    void SettingsPage::buildAiDirectCard(CardHost& host)
    {
        {
            StackPanel rows = host.begin(L"AI 服务器助手");

            m_aiBaseUrl = TextBox();
            m_aiBaseUrl.HorizontalAlignment(HorizontalAlignment::Stretch);
            m_aiBaseUrl.Text(H(ccgsl::CCGSLConfigManager::instance().value("AiDirect", "baseUrl")));
            m_aiBaseUrl.PlaceholderText(ccgsl::tr(L"https://api.deepseek.com"));
            m_aiBaseUrl.TextChanged([this](auto&&, auto&&) {
                ccgsl::CCGSLConfigManager::instance().setString(
                    "AiDirect", "baseUrl", ccgsl::trim(winrt::to_string(m_aiBaseUrl.Text())));
            });
            rows.Children().Append(makeRow(L"API 地址", m_aiBaseUrl));

            m_aiModel = TextBox();
            m_aiModel.HorizontalAlignment(HorizontalAlignment::Stretch);
            m_aiModel.Text(H(ccgsl::CCGSLConfigManager::instance().value("AiDirect", "model")));
            m_aiModel.PlaceholderText(ccgsl::tr(L"deepseek-chat"));
            m_aiModel.TextChanged([this](auto&&, auto&&) {
                ccgsl::CCGSLConfigManager::instance().setString(
                    "AiDirect", "model", ccgsl::trim(winrt::to_string(m_aiModel.Text())));
            });
            rows.Children().Append(makeRow(L"模型名", m_aiModel));

            m_aiApiKey = PasswordBox();
            m_aiApiKey.HorizontalAlignment(HorizontalAlignment::Stretch);
            m_aiApiKey.Password(H(ccgsl::CCGSLConfigManager::instance().value("AiDirect", "apiKey")));
            m_aiApiKey.PlaceholderText(ccgsl::tr(L"sk-…(必填)"));
            m_aiApiKey.PasswordChanged([this](auto&&, auto&&) {
                ccgsl::CCGSLConfigManager::instance().setString(
                    "AiDirect", "apiKey", winrt::to_string(m_aiApiKey.Password()));
            });
            rows.Children().Append(makeRow(L"API Key", m_aiApiKey));

            m_aiStatus = TextBlock();
            m_aiStatus.Opacity(0.7);
            m_aiStatus.TextWrapping(TextWrapping::Wrap);
            rows.Children().Append(m_aiStatus);

            StackPanel aiButtons;
            aiButtons.Orientation(Orientation::Horizontal);
            aiButtons.Spacing(8);

            Button test;
            test.Content(box_value(W(ccgsl::trs(L"测试连接"))));
            test.Click([this](auto&&, auto&&) {
                std::string baseUrl = ccgsl::trim(winrt::to_string(m_aiBaseUrl.Text()));
                const std::string model = winrt::to_string(m_aiModel.Text());
                const std::string apiKey = winrt::to_string(m_aiApiKey.Password());
                // "测试连接"测的是**自有服务商**这一条通道(官方通道由通行证登录
                // 自动配好、地址由服务端下发,不需要也不该在这里填)。
                // 地址框留空时兜到与 resolveAiEndpoint() **同一个**默认地址:
                // AiDirect.baseUrl 的配置默认值已改成空串,不兜的话"填了 Key 忘填
                // 地址"会从"能用"退化成"URL 非法",而测试按钮正是用户唯一能自查的地方。
                if (baseUrl.empty()) {
                    baseUrl = ccgsl::selfHostedDefaultBaseUrl();
                }
                // 已下线的自家地址(存量旧官方域或手输):**不发请求**。
                // 判据与 core 的 migrateLegacyAiSettings/自备通道守卫**同一份**纯函数
                // (自家域名 + 不是当前官方地址 ⇒ 过期);用户自己的服务商不受影响。
                if (ccgsl::aiAddressIsObsoleteOwnDeployment(
                        baseUrl, std::string(ccgsl::kOfficialAiBaseUrl))) {
                    m_aiStatus.Text(W(ccgsl::trs(
                        ccgsl::utf8ToWide(std::string(ccgsl::kAiObsoleteAddressText)).c_str())));
                    return;
                }
                if (apiKey.empty()) {
                    // 没有 Key 的"测试连接"必然失败;直接说清楚,省一次网络往返,
                    // 也避免把失败原因误判成"地址错了"。
                    m_aiStatus.Text(W(ccgsl::trs(
                        L"请先填写自己的 API Key;官方 AI 服务无需在这里配置,登录通行证即可使用。")));
                    return;
                }
                m_aiStatus.Text(W(ccgsl::trs(L"正在测试连接…")));
                ccgsl::CCGSLAiClient::instance().test(baseUrl, apiKey, model);
            });
            aiButtons.Children().Append(test);

            rows.Children().Append(aiButtons);

            // 官方 AI 服务:未填写自己的 API Key 时自动回退(须先登录通行证 + 接受条款)。
            // ⚠ 本段**不许**再出现任何写死的官方域名:地址是通行证登录后由服务端
            // 下发的(用户拍板:用户界面不再暴露、也不需要服务器地址)。
            {
                const bool official = ccgsl::aiUsingOfficialServer();
                const bool ready = ccgsl::aiServiceReady();
                StackPanel officialRow;
                officialRow.Orientation(Orientation::Horizontal);
                officialRow.Spacing(8);
                TextBlock officialStatus;
                officialStatus.VerticalAlignment(VerticalAlignment::Center);
                officialStatus.FontSize(12);
                officialStatus.Opacity(0.8);
                officialStatus.TextWrapping(TextWrapping::Wrap);
                if (!official) {
                    officialStatus.Text(ccgsl::tr(L"已配置自有 AI 服务商,官方 AI 服务不生效"));
                } else if (!ready) {
                    // 未就绪(还没拿到凭据:免登录凭据正在获取 / 账号层暂时不可达)。
                    // ⚠ 需求「用户可以不登陆ccgsl通行证即可享受ai」之后,这里**不能再**
                    //   说"请先用通行证登录" —— 那是把登录当成唯一出路,而它现在是**升级**:
                    //   未登录会自动拿公共体验额度(多人共享),登录额外给账号自己的额度
                    //   且不受并发限制。
                    officialStatus.Text(ccgsl::tr(
                        L"官方 AI 服务未就绪:未登录时会自动获取免登录体验额度(多人共享);"
                        L"也可以登录 CCGSL 通行证获得你账号自己的额度,且不受并发限制。"));
                } else {
                    const std::wstring model = ccgsl::utf8ToWide(ccgsl::officialAiModel());
                    officialStatus.Text(hstring(
                        ccgsl::aiTermsAccepted()
                            ? (ccgsl::trs(L"你正在使用官方 AI 服务(") + model
                               + ccgsl::trs(L")· 条款已接受"))
                            : (ccgsl::trs(L"你正在使用官方 AI 服务(") + model
                               + ccgsl::trs(L")· 条款未接受(使用前需接受)"))));
                }
                officialRow.Children().Append(officialStatus);
                Button viewTerms;
                viewTerms.Content(box_value(ccgsl::tr(L"查看服务条款")));
                viewTerms.Click([this](auto&&, auto&&) {
                    ccgsl::ui::ensureAiTermsThen(XamlRoot(), nullptr, nullptr);
                });
                officialRow.Children().Append(viewTerms);
                rows.Children().Append(officialRow);
            }

            TextBlock hint;
            hint.Text(ccgsl::tr(L"AI 开服与日志分析共用这一份配置:填好 API 地址、模型名和 API Key,你的 AI 助手就能帮你开服、装模组、查日志、改配置;服务器「错误分析」页还能一键让它读日志分析,不用手动复制粘贴。Key 只保存在你这台电脑的配置文件里。"));
            hint.Opacity(0.6);
            hint.TextWrapping(TextWrapping::Wrap);
            rows.Children().Append(hint);

            host.commit();
        }
    }

    void SettingsPage::buildProgramSettingsCard(CardHost& host)
    {
        {
            StackPanel rows = host.begin(L"程序设置");

            ComboBox theme;
            theme.MinWidth(220);
            Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(
                theme, L"ThemeModeBox");
            Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(theme, L"主题模式");
            theme.Items().Append(box_value(W(ccgsl::trs(L"浅色"))));
            theme.Items().Append(box_value(W(ccgsl::trs(L"深色"))));
            theme.Items().Append(box_value(W(ccgsl::trs(L"跟随系统"))));
            const int themeMode = ccgsl::CCGSLConfigManager::instance().intValue("QFluentWidgets", "ThemeMode", 2);
            theme.SelectedIndex(themeMode >= 0 && themeMode <= 2 ? themeMode : 2);
            theme.SelectionChanged([theme](auto&&, auto&&) {
                const int idx = theme.SelectedIndex();
                if (idx < 0 || idx > 2) {
                    return;
                }
                ccgsl::CCGSLConfigManager::instance().setInt("QFluentWidgets", "ThemeMode", idx);
                // 只保存配置、不即时应用:新主题在重启 CCGSL 后由启动流程统一应用,
                // 避免运行中改 RootGrid.RequestedTheme 触发控件重测/重绘导致的闪烁与不稳定。
                ccgsl::AppBus::instance().showGlobalDialog(
                    ccgsl::trs(L"主题模式"),
                    ccgsl::trs(L"主题模式已保存,将在重启 CCGSL 后生效。"));
            });
rows.Children().Append(makeRow(L"主题模式", theme));

            ToggleSwitch startup;
            startup.IsOn(ccgsl::CCGSLStartupController::isStartOnStartupEnabled());
            startup.HorizontalAlignment(HorizontalAlignment::Left);
            startup.Toggled([startup](auto&&, auto&&) {
                const bool on = startup.IsOn();
                ccgsl::AppBus::instance().runWorker([on]() {
                    const std::string err = ccgsl::CCGSLStartupController::setStartOnStartup(on);
                    if (!err.empty()) {
CCGSL_LOG_WARNING("设置开机自启失败: " + err);
                    }
                });
            });
            rows.Children().Append(makeRow(L"开机自启", startup));

            // 卡片阴影:默认关闭。开启后卡片带投影(ThemeShadow),但部分
            // 显卡驱动上批量建卡会触发 XAML 内部异常直接闪退(见 CardUtils.cpp)。
            rows.Children().Append(makeRow(ccgsl::tr(L"卡片阴影(部分显卡可能导致闪退)").c_str(),
                                           makeToggle("Software", "cardShadow", false)));

            // 开发模式:仅开启时输出软件日志(主日志 + 崩溃诊断日志)。
            ToggleSwitch devMode;
            devMode.IsOn(ccgsl::CCGSLConfigManager::instance().boolValue("Software", "devMode", false));
            devMode.HorizontalAlignment(HorizontalAlignment::Left);
            Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(devMode, ccgsl::tr(L"开发模式"));
            devMode.Toggled([devMode](auto&&, auto&&) {
                const bool on = devMode.IsOn();
                ccgsl::CCGSLConfigManager::instance().setBool("Software", "devMode", on);
                ccgsl::CCGSLLogger::instance().setEnabled(on);
                if (on) {
                    ccgsl::CCGSLLogger::instance().info("开发模式已开启(日志输出启用)");
                }
            });
            rows.Children().Append(makeRow(ccgsl::tr(L"开发模式(开启后输出日志)").c_str(), devMode));

            // 问题反馈(崩溃 / 卡死 / 闪退):探针只在本机留报告并弹窗,
            // 不自动上传 —— 由用户点弹窗或这里的按钮,带着已生成的报告自行
            // 到仓库提交。
            {
                StackPanel feedbackRow;
                feedbackRow.Orientation(Orientation::Horizontal);
                feedbackRow.Spacing(12);
                Button issueBtn;
                issueBtn.Content(box_value(ccgsl::trs(L"打开反馈页面")));
                Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                    issueBtn, ccgsl::tr(L"打开反馈页面"));
                issueBtn.Click([](auto&&, auto&&) { ccgsl::crashreport::openIssuePage(); });
                TextBlock feedbackHint;
                feedbackHint.VerticalAlignment(VerticalAlignment::Center);
                feedbackHint.Opacity(0.8);
                feedbackHint.Text(hstring(
                    ccgsl::trs(L"崩溃/卡死/闪退时会弹窗,可一键复制报告并打开新建 issue 页面;本机已保存 ")
                    + std::to_wstring(ccgsl::crashreport::pendingCount())
                    + ccgsl::trs(L" 份报告(CCGSL\\crash\\)")));
                feedbackRow.Children().Append(issueBtn);
                feedbackRow.Children().Append(feedbackHint);
                rows.Children().Append(makeRow(ccgsl::tr(L"问题反馈").c_str(), feedbackRow));
            }

            // 语言:切换写入配置,下次启动生效;切换时给出提示。
            {
                ComboBox langCombo = makeCombo({ { L"简体中文", L"English" },
                                                 { "zh_CN", "en_US" },
                                                 "Software", "language", "zh_CN" });
                langCombo.SelectionChanged([langCombo](auto&&, auto&&) {
                    ccgsl::AppBus::instance().showGlobalDialog(
                        ccgsl::trs(L"语言"),
                        ccgsl::trs(L"语言将在下次启动 CCGSL 后生效。"));
                });
                rows.Children().Append(makeRow(L"语言", langCombo));
            }
            host.commit();
        }
    }

}

