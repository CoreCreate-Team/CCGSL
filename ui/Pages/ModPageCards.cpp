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


    void ModPage::BuildCards(const json& data)
    {
        ModCardGrid().Items().Clear();
        m_projects.clear();
        m_descBoxes.clear();
        long long totalCount = -1;
        size_t resultCount = 0;
        // Card icon requests for this list generation.
        auto batch = std::make_shared<ModIconBatch>();

        const int srcIdx = SourceBox().SelectedIndex();

        if (srcIdx == 0) {
            totalCount = ccgsl::jget(data, "total_hits", -1LL);
            const auto type = currentType(TypeBox());
            const auto kindFilter = type == 1 ? "mod" : type == 2 ? "plugin" : "";
            if (data.contains("hits") && data["hits"].is_array()) {
                resultCount = data["hits"].size();
                for (const auto& h : data["hits"]) {
                    const ProjectInfo p = parseProject(ccgsl::kModSourceModrinth, h, kindFilter);
                    if (!p.id.empty()) {
                        m_projects.push_back(p);
                    }
                }
            }
        } else if (srcIdx == 1) {
            if (data.contains("pagination") && data["pagination"].is_object()) {
                totalCount = ccgsl::jget(data["pagination"], "totalCount", -1LL);
            }
            if (data.contains("data") && data["data"].is_array()) {
                resultCount = data["data"].size();
                for (const auto& m : data["data"]) {
                    const ProjectInfo p = parseProject(ccgsl::kModSourceCurseforge, m);
                    if (!p.id.empty()) {
                        m_projects.push_back(p);
                    }
                }
            }
        } else {
            if (data.contains("pagination") && data["pagination"].is_object()) {
                totalCount = ccgsl::jget(data["pagination"], "count", -1LL);
            }
            if (data.contains("result") && data["result"].is_array()) {
                resultCount = data["result"].size();
                for (const auto& h : data["result"]) {
                    const ProjectInfo p = parseProject(ccgsl::kModSourceHangar, h);
                    if (!p.id.empty()) {
                        m_projects.push_back(p);
                    }
                }
            }
        }

        UpdatePager(totalCount, resultCount);
        if (m_projects.empty()) {
            StatusText().Text(ccgsl::tr(L"没有找到匹配的资源。"));
            return;
        }

        for (const auto& p : m_projects) {
            appendModCard(p, batch);
        }

        StatusText().Text(hstring(ccgsl::trs(L"共 ") + std::to_wstring(m_projects.size()) + ccgsl::trs(L" 个结果（本页）")));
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

        FetchTranslations();
    }

    void ModPage::appendModCard(const ProjectInfo& project,
                                const std::shared_ptr<ModIconBatch>& batch)
    {
        Border card;
        card.HorizontalAlignment(HorizontalAlignment::Stretch);
        card.MinHeight(110);
        card.CornerRadius(CornerRadiusHelper::FromUniformRadius(10));
        card.Padding(ThicknessHelper::FromLengths(12, 10, 12, 10));
        card.Background(ccgsl::ui::themeBrush(
            L"CardBackgroundFillColorDefaultBrush", ccgsl::ui::kFallbackCardBg));
        SolidColorBrush transparentStroke;
        transparentStroke.Color(Windows::UI::Color{ 0x00, 0, 0, 0 });
        card.BorderBrush(transparentStroke);
        card.BorderThickness(ThicknessHelper::FromUniformLength(1));

        Grid g;
        RowDefinition bodyRow;
        bodyRow.Height(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
        g.RowDefinitions().Append(bodyRow);
        RowDefinition actionsRow;
        actionsRow.Height(GridLengthHelper::Auto());
        g.RowDefinitions().Append(actionsRow);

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

        const auto openPage = [weak = get_weak()](const std::string& url) {
            ccgsl::AppBus::instance().runWorker([weak, url]() {
                if (ccgsl::openWebUrlChecked(url)) return;
                ccgsl::AppBus::instance().dispatch([weak]() {
                    if (const auto self = weak.get(); self && self->uiAlive())
                        self->StatusText().Text(ccgsl::tr(L"无法打开默认浏览器。"));
                });
            });
        };

        SplitButton details;
        const auto label = ccgsl::tr(project.kind == "plugin" ? L"插件详情" : L"模组详情");
        details.Content(box_value(label));
        details.HorizontalAlignment(HorizontalAlignment::Right);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
            details, hstring(std::wstring(label.c_str()) + L" · " + ccgsl::utf8ToWide(project.title)));
        const bool hasWikiPage = !project.mcmodUrl.empty();
        const auto wiki = hasWikiPage ? project.mcmodUrl
            : "https://search.mcmod.cn/s?key=" + urlEncode(project.title) + "&filter=0";
        const auto primary = project.publisherUrl.empty() ? project.mcmodUrl : project.publisherUrl;
        details.IsEnabled(!primary.empty());
        ToolTipService::SetToolTip(details, box_value(H(primary)));
        details.Click([openPage, primary](auto&&, auto&&) { openPage(primary); });
        MenuFlyout platforms;
        MenuFlyoutItem encyclopedia;
        encyclopedia.Text(ccgsl::tr(hasWikiPage ? L"MC百科详情" : L"搜索 MC百科"));
        encyclopedia.Click([openPage, wiki](auto&&, auto&&) { openPage(wiki); });
        platforms.Items().Append(encyclopedia);
        details.Flyout(platforms);

        Button add;
        add.Content(box_value(ccgsl::tr(L"加入队列")));
        add.HorizontalAlignment(HorizontalAlignment::Right);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
            add, hstring(ccgsl::trs(L"加入队列") + L" · " + ccgsl::utf8ToWide(project.title)));
        if (Application::Current().Resources().HasKey(box_value(L"AccentButtonStyle"))) {
            if (const auto st = Application::Current().Resources().Lookup(box_value(L"AccentButtonStyle"))
                                    .try_as<winrt::Microsoft::UI::Xaml::Style>()) {
                add.Style(st);
            }
        }
        add.Click([weak = get_weak(), project](auto&&, auto&&) {
            if (const auto self = weak.get()) self->AddToQueue(project);
        });

        StackPanel actions;
        actions.Spacing(8);
        actions.Margin(ThicknessHelper::FromLengths(0, 8, 0, 0));
        actions.HorizontalAlignment(HorizontalAlignment::Right);
        actions.Orientation(Orientation::Horizontal);
        actions.Children().Append(details);
        actions.Children().Append(add);
        g.Children().Append(left);
        Grid::SetRow(actions, 1);
        g.Children().Append(actions);
        card.Child(g);
        ccgsl::ui::styleCardFlat(card);
        card.SizeChanged([actions, details, add](auto&&, const SizeChangedEventArgs& args) {
            const auto needed = details.DesiredSize().Width + add.DesiredSize().Width + 8 + 26;
            actions.Orientation(args.NewSize().Width < needed ? Orientation::Vertical : Orientation::Horizontal);
        });
        left.Tapped([descTb](auto&&, auto&&) {
            descTb.MaxLines(descTb.MaxLines() == 8 ? 0 : 8);
        });
        ModCardGrid().Items().Append(card);
    }

    void ModPage::UpdatePager(long long totalCount, size_t resultCount)
    {
        const auto totalPages = totalCount > 0 ? 1 + (totalCount - 1) / kSearchPageSize : 0;
        std::wstring label;
        if (totalCount != 0) {
            label = ccgsl::trs(L"页码 ") + std::to_wstring(m_page + 1);
            if (totalPages > 0) label += L" / " + std::to_wstring(totalPages);
        }
        if (totalCount >= 0) {
            if (!label.empty()) label += L"  ·  ";
            label += ccgsl::trs(L"结果数 ") + std::to_wstring(totalCount);
        }
        PageLabel().Text(hstring(label));
        PrevButton().IsEnabled(m_page > 0);
        NextButton().IsEnabled(totalCount < 0 ? resultCount >= kSearchPageSize
                                              : m_page + 1 < totalPages);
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

}
