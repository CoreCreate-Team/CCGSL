#include "pch.h"
#include "ModPage.xaml.h"
#if __has_include("ModPage.g.cpp")
#include "ModPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLCurseForgeKey.h"
#include "core/CCGSLDownloadApi.h"
#include "core/CCGSLDownloadTask.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLIconCache.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLZipUtils.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/Pages/ModPageVersionDetect.h"   // F-505:版本探测的唯一定义(文件作用域)
#include "ui/DialogUtils.h"
// 自适应卡片挤压重排单一来源(B4b/F-500):文件作用域包含。
#include "ui/Pages/AdaptiveCardLayout.h"

#include "nlohmann/json.hpp"

#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <regex>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "ModPageDetail.h"
#include "ModPageDetailDialogs.h"

    void ModPage::BuildCards(const json& data)
    {
        ModCardGrid().Items().Clear();
        m_projects.clear();
        m_descBoxes.clear();
        m_totalCount = 0;
        // Card icon requests for this list generation.
        auto batch = std::make_shared<ModIconBatch>();

        const int srcIdx = SourceBox().SelectedIndex();

        if (srcIdx == 0) {
            m_totalCount = ccgsl::jget(data, "total_hits", 0LL);
            if (data.contains("hits") && data["hits"].is_array()) {
                for (const auto& h : data["hits"]) {
                    const ProjectInfo p = parseProject(ccgsl::kModSourceModrinth, h);
                    if (!p.id.empty()) {
                        m_projects.push_back(p);
                    }
                }
            }
        } else if (srcIdx == 1) {
            if (data.contains("pagination") && data["pagination"].is_object()) {
                m_totalCount = ccgsl::jget(data["pagination"], "totalCount", 0LL);
            }
            if (data.contains("data") && data["data"].is_array()) {
                for (const auto& m : data["data"]) {
                    const ProjectInfo p = parseProject(ccgsl::kModSourceCurseforge, m);
                    if (!p.id.empty()) {
                        m_projects.push_back(p);
                    }
                }
            }
        } else {
            if (data.contains("pagination") && data["pagination"].is_object()) {
                m_totalCount = ccgsl::jget(data["pagination"], "count", 0LL);
            }
            if (data.contains("result") && data["result"].is_array()) {
                for (const auto& h : data["result"]) {
                    const ProjectInfo p = parseProject(ccgsl::kModSourceHangar, h);
                    if (!p.id.empty()) {
                        m_projects.push_back(p);
                    }
                }
            }
        }

        if (m_projects.empty()) {
            StatusText().Text(ccgsl::tr(L"没有找到匹配的资源。"));
            UpdatePager();
            return;
        }

        for (const auto& p : m_projects) {
            appendModCard(p, batch);
        }

        StatusText().Text(hstring(ccgsl::trs(L"共 ") + std::to_wstring(m_projects.size()) + ccgsl::trs(L" 个资源(本页)")));
        ++m_listGen;

        // Apply each ready icon independently; a slow CDN must not delay the page.
        if (!batch->slots.empty()) {
            batch->gen = m_listGen;
            const auto weak = get_weak();
            const auto generation = batch->gen;
            const auto alive = [weak, generation]() {
                const auto strong = weak.get();
                return strong && strong->uiAlive() && strong->m_listGen == generation;
            };
            for (const auto& slot : batch->slots) {
                ccgsl::CCGSLIconCache::instance().prefetch(slot.url,
                    [slot, alive](bool ok) {
                        if (!alive()) return;
                        const auto showFallback = [slot]() {
                            try {
                                slot.skeletonBox.Visibility(Visibility::Collapsed);
                                slot.letterBox.Visibility(Visibility::Visible);
                            } catch (...) {}
                        };
                        const auto* bytes = ccgsl::CCGSLIconCache::instance().getBytes(slot.url);
                        if (!ok || !bytes || !ccgsl::CCGSLIconCache::looksLikeImageData(*bytes)) {
                            showFallback();
                            return;
                        }
                        try {
                            slot.img.Source(ccgsl::ui::bitmapFromBytes(
                                *bytes, 96, [slot, alive](bool decoded) {
                                    if (!alive()) return;
                                    try {
                                        slot.skeletonBox.Visibility(Visibility::Collapsed);
                                        slot.letterBox.Visibility(decoded
                                            ? Visibility::Collapsed : Visibility::Visible);
                                    } catch (...) {}
                                }, alive,
                                ccgsl::ui::DecodeSource{
                                    "ModPageCards.cpp ModPage icon",
                                    ccgsl::ui::decodeFileBaseName(slot.url) }));
                        } catch (...) {
                            showFallback();
                        }
                    });
            }
        }

        UpdatePager();
        FetchTranslations();
    }

    void ModPage::appendModCard(const ProjectInfo& project,
                                const std::shared_ptr<ModIconBatch>& batch)
    {
        Border card;
        // 自适应宽度:GridView 单元格在窄窗口收缩到视口宽度,卡片随之
        // 变窄(MaxWidth 340 封顶),内部两行布局保证内容不互相裁切。
        card.HorizontalAlignment(HorizontalAlignment::Stretch);
        card.MaxWidth(340);
        card.MinHeight(110);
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
        // 默认并排:左侧(图标+文本,固定 232px)+ 右侧按钮(Auto);
        // 232+10+64+24+2 = 332 < 340,列和小于内容区,按钮右缘始终
        // 留在卡片圆角裁剪区之外(不再 2px 溢出进右内边距);
        // 卡片被窗口挤压到 < 300 时,经 SizeChanged 切为上下布局
        // (文本占满整行,按钮移到下行右对齐),两种形态都不挤压按钮。
        RowDefinition r0;
        r0.Height(GridLengthHelper::Auto());
        g.RowDefinitions().Append(r0);
        RowDefinition r1;
        r1.Height(GridLengthHelper::Auto());
        g.RowDefinitions().Append(r1);
        ColumnDefinition c0;
        c0.Width(GridLengthHelper::FromValueAndType(232, GridUnitType::Pixel));
        g.ColumnDefinitions().Append(c0);
        ColumnDefinition c1;
        c1.Width(GridLengthHelper::Auto());
        g.ColumnDefinitions().Append(c1);

        // 左侧:Grid 布局(图标列 Auto + 文本列 *),文本列获得有限宽度,
        // 简介才能按卡片宽度分行显示(横向 StackPanel 会以无限宽度测量,
        // 导致简介一行到底、被下载按钮遮罩)。
        Grid left;
        ColumnDefinition iconCol;
        iconCol.Width(GridLengthHelper::Auto());
        left.ColumnDefinitions().Append(iconCol);
        ColumnDefinition textCol;
        textCol.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
        left.ColumnDefinitions().Append(textCol);

        // 图标区(48x48)三层叠加:骨架占位 → 首字母回退 → 远程图标。
        Grid iconArea;
        iconArea.Width(48);
        iconArea.Height(48);
        iconArea.VerticalAlignment(VerticalAlignment::Top);
        iconArea.Margin(ThicknessHelper::FromLengths(0, 0, 10, 0));

        // 骨架占位:主题色圆角块,加载中微光脉冲。
        Border skeletonBox;
        skeletonBox.Width(48);
        skeletonBox.Height(48);
        skeletonBox.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
        skeletonBox.Background(ccgsl::ui::themeBrush(L"CardBackgroundFillColorDefaultBrush", ccgsl::ui::kFallbackSkeleton));
        iconArea.Children().Append(skeletonBox);

        // 首字母回退(图片缺失/加载失败时显示)。
        Border letterBox;
        letterBox.Width(48);
        letterBox.Height(48);
        letterBox.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
        letterBox.Visibility(Visibility::Collapsed);
        SolidColorBrush letterBg;
        letterBg.Color(Windows::UI::Color{ 0xFF, 0x19, 0xE8, 0xA2 });
        letterBox.Background(letterBg);
        TextBlock letter;
        letter.Text(hstring(std::wstring(1, static_cast<wchar_t>(
            project.title.empty() ? L'?' : project.title[0]))));
        letter.FontSize(20);
        letter.FontWeight(Microsoft::UI::Text::FontWeights::Bold());
        SolidColorBrush white;
        white.Color(Windows::UI::Color{ 0xFF, 0xFF, 0xFF, 0xFF });
        letter.Foreground(white);
        letter.HorizontalAlignment(HorizontalAlignment::Center);
        letter.VerticalAlignment(VerticalAlignment::Center);
        letterBox.Child(letter);
        iconArea.Children().Append(letterBox);

        // Icons replace their own placeholder as each request completes.
        Image img;
        img.Width(48);
        img.Height(48);
        img.Stretch(Stretch::Uniform);
        const bool hasIcon = !project.iconUrl.empty();
        if (hasIcon) {
            batch->slots.push_back(ModIconSlot{ img, skeletonBox, letterBox, project.iconUrl });
        } else {
            skeletonBox.Visibility(Visibility::Collapsed);
            letterBox.Visibility(Visibility::Visible);
        }
        iconArea.Children().Append(img);
        left.Children().Append(iconArea);
        Grid::SetColumn(iconArea, 0);

        StackPanel texts;
        texts.Spacing(4);
        texts.VerticalAlignment(VerticalAlignment::Top);
        TextBlock titleTb;
        titleTb.Text(H(project.title));
        titleTb.FontSize(15);
        titleTb.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        titleTb.TextTrimming(TextTrimming::CharacterEllipsis);
        texts.Children().Append(titleTb);
        TextBlock descTb;
        descTb.Text(H(project.desc));
        descTb.FontSize(11);
        descTb.Opacity(0.7);
        descTb.TextWrapping(TextWrapping::Wrap);
        descTb.MaxLines(8);
        descTb.TextTrimming(TextTrimming::CharacterEllipsis);
        texts.Children().Append(descTb);
        left.Children().Append(texts);
        Grid::SetColumn(texts, 1);
        m_descBoxes.push_back(descTb);

        Button dl;
        dl.Content(box_value(ccgsl::tr(L"下载")));
        dl.MinWidth(64);
        dl.HorizontalAlignment(HorizontalAlignment::Right);
        dl.VerticalAlignment(VerticalAlignment::Center);
        dl.Margin(ThicknessHelper::FromLengths(10, 0, 0, 0));
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
            dl, hstring(ccgsl::trs(L"下载 ") + ccgsl::utf8ToWide(project.title)));
        if (Application::Current().Resources().HasKey(box_value(L"AccentButtonStyle"))) {
            if (const auto st = Application::Current()
                                    .Resources()
                                    .Lookup(box_value(L"AccentButtonStyle"))
                                    .try_as<winrt::Microsoft::UI::Xaml::Style>()) {
                dl.Style(st);
            }
        }
        const ProjectInfo proj = project;
        dl.Click([this, proj](auto&&, auto&&) { OpenServerPicker(proj); });

        g.Children().Append(left);
        Grid::SetRow(left, 0);
        Grid::SetColumn(left, 0);
        Grid::SetColumnSpan(left, 1);
        g.Children().Append(dl);
        Grid::SetRow(dl, 0);
        Grid::SetColumn(dl, 1);
        Grid::SetColumnSpan(dl, 1);

        card.Child(g);
        // 与下载核心卡片一致:悬停上浮 + 底部强调色横条淡入。
        ccgsl::ui::styleCardFlat(card);
        // 挤压自适应(单一来源,见 ui/Pages/AdaptiveCardLayout.h):
        // 卡片宽 < 300 时按钮移到下行(上下布局),否则并排(左列固定 232px)。
        ccgsl::ui::wireAdaptiveCardLayout(card, left, dl, c0,
                                          ccgsl::ui::AdaptiveCardMetrics{ 300, 232 });
        // 点击卡片展开/收起简介(多行显示)。
        card.Tapped([descTb](auto&&, auto&&) {
            try {
                descTb.MaxLines(descTb.MaxLines() == 8 ? 0 : 8);
            } catch (...) {
            }
        });
        ModCardGrid().Items().Append(card);
    }

    void ModPage::UpdatePager()
    {
        const int totalPages = m_totalCount > 0
                                 ? (m_totalCount + kSearchPageSize - 1) / kSearchPageSize : 0;
        PageLabel().Text(hstring(ccgsl::trs(L"第 ") + std::to_wstring(m_page + 1)
                                 + (totalPages > 0 ? L" / " + std::to_wstring(totalPages) + ccgsl::trs(L" 页")
                                                   : ccgsl::trs(L" 页"))
                                 + ccgsl::trs(L",共 ") + std::to_wstring(m_totalCount) + ccgsl::trs(L" 条")));
        PrevButton().IsEnabled(m_page > 0);
        NextButton().IsEnabled(totalPages == 0 || m_page + 1 < totalPages);
    }

    void ModPage::FetchTranslations()
    {
        // MCIM 简介翻译(Modrinth/CurseForge;Hangar 不支持)。
        if (!mcimOn(McimToggle()) || SourceBox().SelectedIndex() == 2) {
            return;
        }
        const int gen = m_listGen;
        const bool modrinth = SourceBox().SelectedIndex() == 0;
        const auto weak = get_weak();
        for (size_t i = 0; i < m_projects.size(); ++i) {
            const ProjectInfo p = m_projects[i];
            const size_t idx = i;
            std::wstring url;
            if (modrinth) {
                url = ccgsl::utf8ToWide("https://mod.mcimirror.top/translate/modrinth?project_id="
                                        + urlEncode(p.id));
            } else {
                url = ccgsl::utf8ToWide("https://mod.mcimirror.top/translate/curseforge?modId="
                                        + p.id);
            }
            ccgsl::CCGSLDownloadApi::instance().fetchJson(url, [weak, gen, idx](const json& v) {
                if (hasError(v) || !v.is_object() || !v.contains("translated")) return;
                const std::string zh = ccgsl::jget(v, "translated", std::string());
                if (zh.empty()) return;
                ccgsl::AppBus::instance().dispatch([weak, gen, idx, zh]() {
                    if (const auto strong = weak.get()) {
                        if (strong->m_listGen != gen) return; // 列表已翻页/刷新,丢弃旧翻译
                        if (idx < strong->m_descBoxes.size()) {
                            strong->m_descBoxes[idx].Text(H(zh));
                        }
                    }
                });
            });
        }
    }

    void ModPage::OpenServerPicker(const ProjectInfo& project)
    {
        std::vector<json> servers;
        for (const auto& entry : ccgsl::CCGSLServerManager::instance().serverList()) {
            if (!ccgsl::jget(entry, "name", std::string()).empty()) servers.push_back(entry);
        }
        if (servers.empty()) {
            ShowResult(L"还没有服务器:请先到「新建」或「管理」页创建服务器,再回来下载模组 / 插件。");
            return;
        }

        // F-505:用户主动打开"下载到服务器"弹窗时清一次版本探测缓存 ——
        // 弹窗里的"游戏版本"提示必须反映**当前磁盘**(例如服务器刚启动过、
        // version.json 才出现),而不是本次会话里更早那次探测的结果;
        // 清空后本流程(提示 → 开始安装)仍共用一次探测结果。
        ccgsl::ui::clearMcVersionCache();

        ContentDialog dialog;

        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(H(ccgsl::wideToUtf8(ccgsl::trs(L"下载「")) + project.title + ccgsl::wideToUtf8(ccgsl::trs(L"」到服务器")))));
        dialog.PrimaryButtonText(ccgsl::tr(L"确认"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Primary);
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        StackPanel panel;
        panel.Spacing(10);
        panel.MinWidth(460);

        TextBlock tip;
        tip.Text(ccgsl::tr(L"将按该服务器的游戏版本与加载器类型自动选择文件,并下载到对应的模组 / 插件目录。"));
        tip.Opacity(0.75);
        tip.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(tip);

        ComboBox combo;
        combo.MinWidth(440);
        for (const auto& server : servers) {
            std::string typeLabel = ccgsl::jget(server, "server_type", std::string());
            if (typeLabel.empty()) {
                typeLabel = ccgsl::detectCoreTypeByName(ccgsl::jget(server, "core_file_name", std::string()));
            }
            if (typeLabel.empty()) typeLabel = "未识别类型";
            combo.Items().Append(box_value(H(ccgsl::jget(server, "name", std::string()) + "(" + typeLabel + ")")));
        }
        combo.SelectedIndex(0);
        panel.Children().Append(combo);

        TextBlock hint;
        hint.Opacity(0.75);
        hint.TextWrapping(TextWrapping::Wrap);
        auto updateHint = [servers, hint, dialog](int idx) {
            if (idx < 0 || idx >= static_cast<int>(servers.size())) {
                dialog.IsPrimaryButtonEnabled(false);
                return;
            }
            const auto target = ccgsl::ui::resolveModInstallTarget(servers[idx]);
            dialog.IsPrimaryButtonEnabled(target.error.empty());
            if (!target.error.empty()) {
                hint.Text(hstring(target.error));
                return;
            }
            const std::string mc = ccgsl::ui::mcVersionForServer(target.root, target.coreName);
            std::wstring text = L"目标目录:" + ccgsl::utf8ToWide(target.directory);
            text += mc.empty() ? L";游戏版本:未知(将下载最新版本)"
                               : (L";游戏版本:" + ccgsl::utf8ToWide(mc));
            hint.Text(hstring(text));
        };
        updateHint(0);
        auto picked = std::make_shared<int>(0);
        combo.SelectionChanged([picked, updateHint](IInspectable const& sender,
                                                     SelectionChangedEventArgs const&) {
            const auto cb = sender.try_as<ComboBox>();
            if (!cb) return;
            *picked = cb.SelectedIndex();
            updateHint(*picked);
        });
        panel.Children().Append(hint);

        dialog.Content(panel);

        const auto weak = get_weak();
        dialog.Closed([weak, project, servers, picked](ContentDialog const&,
                                                       ContentDialogClosedEventArgs const& args) {
            if (args.Result() != ContentDialogResult::Primary) return;
            const int idx = *picked;
            if (idx < 0 || idx >= static_cast<int>(servers.size())) return;
            if (const auto strong = weak.get()) {
                strong->OpenInstallOptions(project, ccgsl::jget(servers[idx], "name", std::string()));
            }
        });
        ccgsl::ui::showDialogTotal(dialog);
    }

}
