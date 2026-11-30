#include "pch.h"
#include "ServerManagerPage.xaml.h"
#if __has_include("ServerManagerPage.g.cpp")
#include "ServerManagerPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLI18n.h"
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
// ★ 卡片外壳规格**单一来源**(P4 收尾:合并两处同值定义)。
//   以前本文件的三份(下面匿名命名空间里的 makeCardShell/appendCardRows/
//   appendHeaderColumns)与 ui/Pages/BackupCardChrome.h 是**两份同值定义**,
//   靠一条静态一致性判据兜着;现在只留共享头这一份,判据改成"这里没有本地定义"。
//   必须**在文件作用域**包含(放进 namespace winrt::CCGSL::implementation 里会在
//   该命名空间内声明嵌套的 ccgsl,之后同 TU 所有 ccgsl::xxx 都会先命中它)。
#include "ui/Pages/BackupCardChrome.h"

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

namespace {
    // 卡片外壳/行骨架/标题列三件已**合并**到 ui/Pages/BackupCardChrome.h
    //   (ccgsl::ui::makeBackupCardShell / appendBackupCardRows / appendBackupCardHeaderColumns)。
    //   本文件不再持有第二份视觉规格。
} // namespace

    FrameworkElement ServerManagerPage::BuildCard(const json& server)
    {
        const std::string name = ccgsl::jget(server, "name", std::string());
        const std::string core = ccgsl::jget(server, "core_file_name", std::string());
        const std::string icon = ccgsl::jget(server, "icon", std::string("Grass.png"));
        // (min, max, unit) 三件套走同一份读取(F-561):改前每一处都手写 "M"/0 缺省。
        const ccgsl::MemorySpec mem = ccgsl::memorySpecFromJson(server);
        const int minMem = mem.minMb;
        const int maxMem = mem.maxMb;
        const std::string unit = mem.unit;
        std::string type = ccgsl::jget(server, "server_type", std::string());
        // 历史服务器 server_type 为空:按核心文件名兜底识别类型徽标。
        if (type.empty() && !core.empty()) {
            type = ccgsl::detectCoreTypeByName(core);
        }
        const bool running = std::find(m_running.begin(), m_running.end(), name) != m_running.end();

        const auto fgBrush = lookupBrush(L"TextFillColorPrimaryBrush", ccgsl::ui::kFallbackTextPrimary);
        const auto fgSecondary = lookupBrush(L"TextFillColorSecondaryBrush", ccgsl::ui::kFallbackTextSecondary);

        Border card = ccgsl::ui::makeBackupCardShell();
        // 商店风悬浮(上浮+阴影+底部强调色底线)在 card.Child(grid) 之后
        // 调用,否则底线动画目标会被内容替换丢弃导致闪退。

        Grid grid;
        ccgsl::ui::appendBackupCardRows(grid);

        Grid header;
        ccgsl::ui::appendBackupCardHeaderColumns(header);

        buildCardIcon(header, server, name, core, type);

        buildCardHeaderText(header, name, type, running, fgBrush);

        grid.Children().Append(header);
        Grid::SetRow(header, 0);

        // 基岩版:核心行显示 BDS 版本,内存行显示「由服务端自动管理」。
        std::string coreLine = core;
        int memMin = minMem;
        int memMax = maxMem;
        if (type == "bedrock") {
            const json extra = ccgsl::jget(server, "extra_data", json::object());
            const std::string ver = ccgsl::jget(extra, "bedrock_version", std::string());
            coreLine = ver.empty() ? std::string("Bedrock Dedicated Server")
                                   : "Bedrock " + ver;
            memMin = 0;
            memMax = 0;
        }
        buildCardInfoRows(grid, coreLine, memMin, memMax, unit, fgSecondary);

        buildCardActions(grid, name, type, running);

        card.Child(grid);
        ccgsl::ui::styleCardFlat(card);

        // Double-tap the card to edit;部署中点击卡片弹实时部署状态弹窗。
        card.Tapped([this, name](auto&&, auto&&) {
            for (const auto& t : ccgsl::AppBus::instance().taskSnapshot()) {
                if (t.active && t.kind == "steam" && t.serverName == name) {
                    ccgsl::ui::showDeployStatusDialog(XamlRoot(), name);
                    return;
                }
            }
            EditServer(name);
        });

        return card;
    }

    void ServerManagerPage::buildCardIcon(Grid const& header, const json& server,
                                          const std::string& name, const std::string& core,
                                          const std::string& type)
    {
        // Server icon: steam -> the game icon (Steam CDN / SteamIcons);
        // java -> the core's logo from CCGSL/CoreLogos (mcjars.app icons).
        std::string iconPath;
        if (type == "steam") {
            const json extra = ccgsl::jget(server, "extra_data", json::object());
            const std::string appid = ccgsl::jget(extra, "appid", std::string());
            const std::string srvIcon = ccgsl::serverRootDir() + "/" + name + "/steam_" + appid + ".jpg";
            if (ccgsl::fileExists(srvIcon)) {
                iconPath = srvIcon;
            } else {
                // extra_data.game_key 是 egg 文件名 stem(如 egg-102),
                // 用它去仓库 SteamIcons 匹配 egg-<key>.jpg。
                const std::string gameKey = ccgsl::jget(extra, "game_key", std::string());
                iconPath = ccgsl::CCGSLSteamService::instance().localIconPath(appid, gameKey);
            }
        } else {
            // 服务器配置 icon 字段优先(基岩版 Bedrock_Edition_icon_2.png 等)。
            const std::string iconField = ccgsl::jget(server, "icon", std::string());
            if (!iconField.empty()) {
                const std::string candidate = ccgsl::assetPath("CCGSL/CoreLogos/" + iconField);
                if (ccgsl::fileExists(candidate)) {
                    iconPath = candidate;
                }
            }
            if (iconPath.empty()) {
                // Logo 键匹配(与 IconUtils 共用单一实现)。
                const std::string key = ccgsl::matchCoreLogoKey(core, type);
                if (!key.empty()) {
                    const std::string candidate =
                        ccgsl::assetPath("CCGSL/CoreLogos/" + key + ".png");
                    if (ccgsl::fileExists(candidate)) {
                        iconPath = candidate;
                    }
                }
            }
        }

        Border iconBox;
        iconBox.Width(30);
        iconBox.Height(30);
        iconBox.CornerRadius(CornerRadiusHelper::FromUniformRadius(6));
        if (!iconPath.empty()) {
            Image iconImg;
            iconImg.Stretch(Stretch::Uniform);
            try {
                Microsoft::UI::Xaml::Media::Imaging::BitmapImage bmp;
                // 资源仓库图标为 http URL;本地服务器图标走宽路径读字节解码。
                if (iconPath.rfind("http", 0) == 0) {
                    bmp.UriSource(Windows::Foundation::Uri(ccgsl::utf8ToWide(iconPath)));
                    iconImg.Source(bmp);
                } else if (ccgsl::ui::bitmapFromLocalFile(
                           iconPath, 0, bmp, {}, ccgsl::ui::pageAliveGate(get_weak()),
                           ccgsl::ui::DecodeSource{ "ServerManagerPageCards.cpp 服务器图标",
                                                    ccgsl::ui::decodeFileBaseName(iconPath) })) {
                    iconImg.Source(bmp);
                }
            } catch (...) {
            }
            iconBox.Child(iconImg);
        } else {
            SolidColorBrush iconBg;
            iconBg.Color(Windows::UI::Color{ 0xFF, 0x19, 0xE8, 0xA2 });
            iconBox.Background(iconBg);
            TextBlock letter;
            letter.Text(hstring{ static_cast<wchar_t>(name.empty() ? L'?' : name[0]) });
            letter.Foreground(SolidColorBrush(Windows::UI::Color{ 0xFF, 0xFF, 0xFF, 0xFF }));
            letter.HorizontalAlignment(HorizontalAlignment::Center);
            letter.VerticalAlignment(VerticalAlignment::Center);
            letter.FontWeight(Microsoft::UI::Text::FontWeights::Bold());
            iconBox.Child(letter);
        }
        header.Children().Append(iconBox);
        Grid::SetColumn(iconBox, 0);
    }

    void ServerManagerPage::buildCardHeaderText(Grid const& header, const std::string& name,
                                                const std::string& type, bool running,
                                                Brush const& fgBrush)
    {
        TextBlock nameTb;
        nameTb.Text(H(name));
        nameTb.FontSize(16);
        nameTb.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        nameTb.Foreground(fgBrush);
        nameTb.VerticalAlignment(VerticalAlignment::Center);
        nameTb.Margin(ThicknessHelper::FromLengths(10, 0, 6, 0));
        nameTb.TextTrimming(TextTrimming::CharacterEllipsis);
        header.Children().Append(nameTb);
        Grid::SetColumn(nameTb, 1);

        StackPanel badges;
        badges.Orientation(Orientation::Horizontal);
        badges.Spacing(6);
        badges.VerticalAlignment(VerticalAlignment::Center);

        const auto addBadge = [&badges](const std::wstring& text, uint8_t r, uint8_t g, uint8_t b) {
            ccgsl::ui::appendBadge(badges, text, r, g, b);
        };

        if (!type.empty()) {
            if (type == "steam") {
                addBadge(L"Steam", 0x4D, 0x9F, 0xE3);
            } else if (type == "bedrock") {
                addBadge(ccgsl::trs(L"基岩版"), 0xE3, 0x7A, 0x4D);
            } else {
                addBadge(ccgsl::utf8ToWide(type), 0x4D, 0x9F, 0xE3);
            }
        }
        addBadge(running ? ccgsl::trs(L"运行中") : ccgsl::trs(L"已停止"),
                 running ? 0x2E : 0x9E, running ? 0xCC : 0x9E, running ? 0x71 : 0x9E);
        // 后台任务状态指示:该服务器正在后台安装/部署/转换时显示对应徽标。
        for (const auto& t : ccgsl::AppBus::instance().taskSnapshot()) {
            if (t.active && t.serverName == name) {
                addBadge(t.kind == "steam" ? ccgsl::trs(L"部署中")
                         : t.kind == "convert" ? ccgsl::trs(L"转换中") : ccgsl::trs(L"安装中"),
                         0xE6, 0x8A, 0x00);
                break;
            }
        }
        header.Children().Append(badges);
        Grid::SetColumn(badges, 2);
    }

    void ServerManagerPage::buildCardInfoRows(Grid const& grid, const std::string& core,
                                              int minMem, int maxMem, const std::string& unit,
                                              Brush const& fgSecondary)
    {
        TextBlock coreTb;
        // 这条以前是**裸字面量**(既不查表、也不在词条表里)⇒ en_US 下渲染汉字。
        // 走 tr() 之后 en_US 查 `未选择核心`,zh_CN 仍然回退原文(语义不变)。
        coreTb.Text(core.empty() ? ccgsl::tr(L"未选择核心") : H(core));
        coreTb.FontSize(12);
        coreTb.Foreground(fgSecondary);
        coreTb.VerticalAlignment(VerticalAlignment::Center);
        coreTb.TextTrimming(TextTrimming::CharacterEllipsis);
        grid.Children().Append(coreTb);
        Grid::SetRow(coreTb, 1);

        TextBlock memTb;
        if (minMem <= 0 && maxMem <= 0) {
            memTb.Text(ccgsl::tr(L"内存: 由服务端自动管理"));
        } else {
            memTb.Text(hstring(ccgsl::trs(L"内存: ") + std::to_wstring(minMem) + ccgsl::utf8ToWide(unit)
                               + L" - " + std::to_wstring(maxMem) + ccgsl::utf8ToWide(unit)));
        }
        memTb.FontSize(12);
        memTb.Foreground(fgSecondary);
        memTb.VerticalAlignment(VerticalAlignment::Center);
        grid.Children().Append(memTb);
        Grid::SetRow(memTb, 2);
    }

    void ServerManagerPage::buildCardActions(Grid const& grid, const std::string& name,
                                             const std::string& type, bool running)
    {
        // 图标按钮(Segoe MDL2),悬浮显示文字标签;
        // 自动化名保留原文(辅助功能 + UIA 测试定位)。
        StackPanel actions;
        actions.Orientation(Orientation::Horizontal);
        actions.Spacing(4);

        const auto addAction = [&actions](const std::wstring& text, const std::wstring& glyph,
                                          std::function<void()> handler) {
            HyperlinkButton btn;
            FontIcon icon;
            icon.Glyph(hstring(glyph));
            icon.FontSize(15);
            btn.Content(icon);
            btn.Padding(ThicknessHelper::FromLengths(6, 2, 6, 2));
            Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(btn, hstring(text));
            ToolTipService::SetToolTip(btn, box_value(hstring(text)));
            btn.Click([handler](auto&&, auto&&) { handler(); });
            // 直接执行:点击功能按钮不得冒泡触发卡片 Tapped(否则会打开
            // 服务器详情子页面)。
            btn.Tapped([](IInspectable const&,
                          Microsoft::UI::Xaml::Input::TappedRoutedEventArgs const& e) {
                e.Handled(true);
            });
            actions.Children().Append(btn);
        };

        addAction(running ? ccgsl::trs(L"停止") : ccgsl::trs(L"启动"),
                  running ? L"\xE71A" : L"\xE768",
                  [this, name]() {
                      if (std::find(m_running.begin(), m_running.end(), name) != m_running.end()) {
                          StopServer(name);
                      } else {
                          StartServer(name);
                      }
                  });
        // 强制终止:跳过优雅停止直接结束进程(生产反馈 #10)。
        if (running) {
            addAction(ccgsl::trs(L"强制终止"), L"\xE711", [this, name]() { ForceKillServer(name); });
        }
        addAction(ccgsl::trs(L"编辑"), L"\xE70F", [this, name]() { EditServer(name); });
        addAction(ccgsl::trs(L"编辑配置"), L"\xE713", [this, name]() { EditConfig(name); });
        addAction(ccgsl::trs(L"备份"), L"\xE8C8", [this, name]() { BackupServer(name); });
        // Steam 游戏服务器没有"存档"概念,不显示备份存档按钮。
        if (type != "steam") {
            addAction(ccgsl::trs(L"备份存档"), L"\xE74E", [this, name]() { BackupSaves(name); });
        }
        addAction(ccgsl::trs(L"文件夹"), L"\xE8B7", [this, name]() { OpenFolder(name); });
        addAction(ccgsl::trs(L"删除"), L"\xE74D", [this, name]() { ConfirmDelete(name); });

        grid.Children().Append(actions);
        Grid::SetRow(actions, 3);
    }

    FrameworkElement ServerManagerPage::BuildConvertTaskCard(const ccgsl::AppBus::BackgroundTask& task)
    {
        const auto fgBrush = lookupBrush(L"TextFillColorPrimaryBrush", ccgsl::ui::kFallbackTextPrimary);
        const auto fgSecondary = lookupBrush(L"TextFillColorSecondaryBrush", ccgsl::ui::kFallbackTextSecondary);

        Border card = ccgsl::ui::makeBackupCardShell();

        Grid grid;
        ccgsl::ui::appendBackupCardRows(grid);

        Grid header;
        ccgsl::ui::appendBackupCardHeaderColumns(header);

        Border iconBox;
        iconBox.Width(30);
        iconBox.Height(30);
        iconBox.CornerRadius(CornerRadiusHelper::FromUniformRadius(6));
        SolidColorBrush iconBg;
        iconBg.Color(Windows::UI::Color{ 0xFF, 0x19, 0xE8, 0xA2 });
        iconBox.Background(iconBg);
        FontIcon icon;
        icon.Glyph(L"\xE895");
        icon.FontSize(15);
        icon.Foreground(SolidColorBrush(Windows::UI::Color{ 0xFF, 0xFF, 0xFF, 0xFF }));
        icon.HorizontalAlignment(HorizontalAlignment::Center);
        icon.VerticalAlignment(VerticalAlignment::Center);
        iconBox.Child(icon);
        header.Children().Append(iconBox);
        Grid::SetColumn(iconBox, 0);

        std::wstring titleText = L"整合包转服务端";
        if (!task.serverName.empty()) {
            titleText += L" → " + ccgsl::utf8ToWide(task.serverName);
        }
        TextBlock nameTb;
        nameTb.Text(hstring(titleText));
        nameTb.FontSize(16);
        nameTb.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        nameTb.Foreground(fgBrush);
        nameTb.VerticalAlignment(VerticalAlignment::Center);
        nameTb.Margin(ThicknessHelper::FromLengths(10, 0, 6, 0));
        nameTb.TextTrimming(TextTrimming::CharacterEllipsis);
        header.Children().Append(nameTb);
        Grid::SetColumn(nameTb, 1);

        Border badge;
        badge.CornerRadius(CornerRadiusHelper::FromUniformRadius(4));
        badge.Padding(ThicknessHelper::FromLengths(6, 2, 6, 2));
        SolidColorBrush badgeBg;
        badgeBg.Color(Windows::UI::Color{ 0x22, 0xE6, 0x8A, 0x00 });
        badge.Background(badgeBg);
        TextBlock badgeTb;
        badgeTb.Text(ccgsl::tr(L"转换中"));
        badgeTb.FontSize(11);
        SolidColorBrush badgeFg;
        badgeFg.Color(Windows::UI::Color{ 0xFF, 0xE6, 0x8A, 0x00 });
        badgeTb.Foreground(badgeFg);
        badge.Child(badgeTb);
        header.Children().Append(badge);
        Grid::SetColumn(badge, 2);

        grid.Children().Append(header);
        Grid::SetRow(header, 0);

        TextBlock statusTb;
        statusTb.Text(hstring(ccgsl::utf8ToWide(ccgsl::CCGSLModpackConverter::instance().statusText())));
        statusTb.FontSize(12);
        statusTb.Foreground(fgSecondary);
        statusTb.VerticalAlignment(VerticalAlignment::Center);
        statusTb.TextTrimming(TextTrimming::CharacterEllipsis);
        grid.Children().Append(statusTb);
        Grid::SetRow(statusTb, 1);
        m_convertStatus = statusTb;

        // -1 表示不确定进度。
        ProgressBar bar;
        bar.Minimum(0);
        bar.Maximum(100);
        bar.Height(4);
        bar.VerticalAlignment(VerticalAlignment::Center);
        const double p0 = ccgsl::CCGSLModpackConverter::instance().percent();
        if (p0 >= 0.0) {
            bar.IsIndeterminate(false);
            bar.Value(p0);
        } else {
            bar.IsIndeterminate(true);
        }
        grid.Children().Append(bar);
        Grid::SetRow(bar, 2);
        m_convertBar = bar;

        TextBlock hint;
        hint.Text(ccgsl::tr(L"整合包正在后台转换。选择卡片可查看进度，完成后服务器将显示在管理列表中。"));
        hint.FontSize(11);
        hint.Opacity(0.6);
        hint.VerticalAlignment(VerticalAlignment::Center);
        hint.TextTrimming(TextTrimming::CharacterEllipsis);
        grid.Children().Append(hint);
        Grid::SetRow(hint, 3);

        card.Child(grid);
        ccgsl::ui::styleCardFlat(card);

        // 点击卡片重开实时进度弹窗(只读查看,不打断转换)。
        card.Tapped([this](auto&&, auto&&) {
            ccgsl::ui::showConvertStatusDialog(XamlRoot());
        });

        return card;
    }

}

