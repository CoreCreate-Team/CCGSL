// DownloadPageDownloaded.cpp - 已下载核心列表(展开/折叠动画 + 卡片点击)。
//
// 从 DownloadPage.xaml.cpp 按变化轴拆出(B10-7 / F-451):已下载记录的呈现、
// 展开折叠动画与卡片点击行为的改动只落在本文件。类声明 DownloadPage.xaml.h 未改动。

#include "pch.h"
#include "DownloadPage.xaml.h"
#if __has_include("DownloadPage.g.cpp")
#include "DownloadPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLDownloadApi.h"
#include "core/CCGSLDownloadEntries.h"
#include "core/CCGSLDownloadTask.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLIconCache.h"
#include "core/CCGSLJavaDetector.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "ui/AppBus.h"
#include "ui/ActionGuard.h"
#include "ui/I18nApply.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
// 卡片版式族单一来源(B4b):文件作用域包含(不要放进下面的 implementation 命名空间)。
#include "ui/Pages/CoreCardChrome.h"

#include <winrt/Microsoft.UI.Xaml.Automation.h>

#include "nlohmann/json.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <regex>
#include <set>
#include <thread>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "DownloadPageDetail.h"

    // 「已下载的核心」卡片区:与镜像源卡片分隔显示在其下方,卡片格式
    // 与镜像源卡片一致(Logo + 核心类型 + 游戏版本 + 构建版本 + 大小)。
    void DownloadPage::BuildDownloadedCards()
    {
        ccgsl::ui::ProbeScope probeBuildDownloadedCards("download BuildDownloadedCards");
        ccgsl::ui::runUiAction("DownloadPage", "BuildDownloadedCards", [this]() {
            BuildDownloadedCardsInner();
        }, [this](const std::wstring& msg) {
            try {
                SourceStatus().Text(hstring(ccgsl::trs(L"已下载核心显示失败: ") + msg));
            } catch (...) {
            }
        });
    }

    void DownloadPage::BuildDownloadedCardsInner()
    {
        const auto grid = DownloadedCardGrid();
        if (!grid) {
            return;
        }
        grid.Items().Clear();
        const json entries = ccgsl::CCGSLDownloadEntries::instance().entriesList();
        size_t n = 0;
        if (entries.is_array()) {
            for (const auto& e : entries) {
                if (e.is_object() && !ccgsl::jget(e, "name", std::string()).empty()) {
                    ++n;
                }
            }
        }
        if (const auto countTb = DownloadedCountText()) {
            countTb.Text(hstring(n > 0 ? L"(" + std::to_wstring(n) + L")" : L"(0)"));
        }
        // 伸缩状态:无已下载核心时默认收起;从 0 变为有时自动展开。
        {
            const auto host = DownloadedCardHost();
            const auto icon = DownloadedToggleIcon();
            if (host && icon) {
                if (n == 0) {
                    host.Visibility(Visibility::Collapsed);
                    grid.Visibility(Visibility::Collapsed);
                    host.Height(0);
                    icon.Glyph(hstring(L"\xE70E"));
                    Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                        DownloadedToggleButton(), hstring(L"展开已下载的核心"));
                } else if (m_downloadedCount == 0) {
                    animateDownloadedSection(true);
                }
            }
        }
        m_downloadedCount = static_cast<int>(n);
        if (!entries.is_array()) {
            return;
        }
        // 文件名兜底解析(下载记录里可能没有结构化字段):统一走
        // ccgsl::parseCoreMcVersion / parseCoreBuild 单一实现;
        // 卡片内容(标题/描述/图标回退)同样走单一实现(F-448/F-449/F-456)。
        for (const auto& e : entries) {
            if (!e.is_object()) {
                continue;
            }
            const ccgsl::ui::DownloadedCoreInfo info = ccgsl::ui::downloadedCoreInfo(e);
            if (info.fileName.empty()) {
                continue;
            }

            Border card;
            // 卡片外壳(单一来源):230 宽 / 最小高 120 / 圆角 10 / 内边距 12,10。
            {
                ccgsl::ui::CoreCardChrome chrome;
                chrome.width = 230;
                chrome.minHeight = 120;
                chrome.margin8 = true;
                chrome.cornerRadius = 10;
                chrome.padLeft = 12;
                chrome.padTop = 10;
                chrome.padRight = 12;
                chrome.padBottom = 10;
                chrome.bg = ccgsl::ui::CoreCardChrome::Bg::Alt;
                chrome.stroke = ccgsl::ui::CoreCardChrome::Stroke::Transparent;
                chrome.tagText = H(info.fileName);
                ccgsl::ui::applyCoreCardChrome(card, chrome);
            }

            StackPanel panel;
            panel.Spacing(6);

            // Logo:核心类型对应的内置图标;识别失败时显示首字母。
            ccgsl::ui::CoreIconRequest iconReq;
            iconReq.logoKeys = { info.type };
            iconReq.type = info.type;
            iconReq.fileName = info.fileName;
            iconReq.size = 40;
            iconReq.placeholder = ccgsl::ui::CoreIconRequest::Placeholder::Letter;
            iconReq.alignLeft = true;
            iconReq.letterSized = true;
            iconReq.placeholderFontSize = 24;
            iconReq.placeholderOpacity = 0.5;
            iconReq.alive = ccgsl::ui::pageAliveGate(get_weak());
            const ccgsl::ui::CoreIcon icon = ccgsl::ui::buildCoreIcon(iconReq);
            if (icon.imageShown) {
                panel.Children().Append(icon.img);
            } else {
                panel.Children().Append(icon.letter);
            }

            // 标题 = 核心类型(旧记录识别失败时用文件名)。
            TextBlock titleTb;
            titleTb.Text(H(ccgsl::ui::downloadedCoreTitle(info)));
            titleTb.FontSize(14);
            titleTb.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
            panel.Children().Append(titleTb);

            // 描述:游戏版本 / 构建版本 / 大小。
            TextBlock descTb;
            descTb.Text(hstring(ccgsl::ui::downloadedCoreDesc(info)));
            ccgsl::ui::applyCardDescText(descTb);
            descTb.MaxLines(2);
            descTb.TextTrimming(TextTrimming::CharacterEllipsis);
            panel.Children().Append(descTb);

            card.Child(panel);
            // 与核心列表一致:扁平卡片,悬停反馈交给框架容器。
            ccgsl::ui::styleCardFlat(card);
            grid.Items().Append(card);
        }
    }

    // 「已下载的核心」大卡片伸缩:点击标题栏箭头上下折叠/展开
    // (默认展开;折叠时仅保留标题栏)。
    void DownloadPage::DownloadedToggle_Click(IInspectable const&, RoutedEventArgs const&)
    {
        try {
            const auto host = DownloadedCardHost();
            if (!host) {
                return;
            }
            animateDownloadedSection(host.Visibility() == Visibility::Collapsed);
        } catch (...) {
        }
    }

    // 展开/收起动画:高度 + 透明度,200ms CubicEase 缓动(带加速度,
    // EnableDependentAnimation)。默认展开;折叠时仅保留标题栏。
    void DownloadPage::animateDownloadedSection(bool expand)
    {
        using Microsoft::UI::Xaml::Media::Animation::CubicEase;
        using Microsoft::UI::Xaml::Media::Animation::DoubleAnimation;
        using Microsoft::UI::Xaml::Media::Animation::Storyboard;
        const auto host = DownloadedCardHost();
        const auto grid = DownloadedCardGrid();
        const auto icon = DownloadedToggleIcon();
        if (!host || !grid || !icon) {
            return;
        }
        constexpr double kExpandedHeight = 150.0;
        if (expand) {
            host.Visibility(Visibility::Visible);
            grid.Visibility(Visibility::Visible);
        }
        // 箭头图标:展开态 = 向上(点击折叠);折叠态 = 向下(点击展开)。
        icon.Glyph(hstring(expand ? L"\xE70D" : L"\xE70E"));
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
            DownloadedToggleButton(),
            hstring(expand ? L"折叠已下载的核心" : L"展开已下载的核心"));

        CubicEase ease;
        ease.EasingMode(Microsoft::UI::Xaml::Media::Animation::EasingMode::EaseInOut);

        m_downloadedStoryboard = Storyboard{};
        DoubleAnimation height;
        height.From(expand ? 0.0 : kExpandedHeight);
        height.To(expand ? kExpandedHeight : 0.0);
        height.Duration(Microsoft::UI::Xaml::DurationHelper::FromTimeSpan(
            std::chrono::milliseconds(200)));
        height.EnableDependentAnimation(true);
        height.EasingFunction(ease);
        Storyboard::SetTarget(height, host);
        Storyboard::SetTargetProperty(height, L"Height");
        m_downloadedStoryboard.Children().Append(height);

        DoubleAnimation opacity;
        opacity.From(expand ? 0.0 : 1.0);
        opacity.To(expand ? 1.0 : 0.0);
        opacity.Duration(Microsoft::UI::Xaml::DurationHelper::FromTimeSpan(
            std::chrono::milliseconds(200)));
        opacity.EnableDependentAnimation(true);
        opacity.EasingFunction(ease);
        Storyboard::SetTarget(opacity, grid);
        Storyboard::SetTargetProperty(opacity, L"Opacity");
        m_downloadedStoryboard.Children().Append(opacity);

        if (!expand) {
            // 收起动画结束后隐藏内容(动画期间保持可见)。
            m_downloadedStoryboard.Completed([host, grid](IInspectable const&, IInspectable const&) {
                try {
                    grid.Visibility(Visibility::Collapsed);
                    host.Visibility(Visibility::Collapsed);
                } catch (...) {
                }
            });
        }
        m_downloadedStoryboard.Begin();
    }

    // 点击已下载的核心卡片:直接带入「新建服务器」流程
    // (核心预选好,跳到下一步填写服务器信息)。
    void DownloadPage::DownloadedCard_ItemClick(IInspectable const&, ItemClickEventArgs const& args)
    {
        ccgsl::ui::runUiAction("DownloadPage", "DownloadedCard_ItemClick", [this, &args]() {
            const auto el = args.ClickedItem().try_as<FrameworkElement>();
            if (!el) {
                return;
            }
            const std::string fileName = winrt::to_string(
                winrt::unbox_value_or<hstring>(el.Tag(), hstring{}));
            if (fileName.empty()) {
                return;
            }
            std::error_code ec;
            // 同 OnDownloadFinished:窄串上做 absolute 会把中文核心名按 CP_ACP 乱码,
            // 使 fileExists 恒为 false(用户看到「核心文件不存在」)。
            const std::string abs = ccgsl::fsPathUtf8(
                std::filesystem::absolute(ccgsl::fsPath("CCGSL/Downloads/" + fileName), ec));
            if (!ccgsl::fileExists(abs)) {
                ContentDialog dlg;
                ccgsl::ui::applyDialogTheme(dlg);
                dlg.Title(box_value(ccgsl::tr(L"核心文件不存在")));
                dlg.Content(box_value(hstring(
                    ccgsl::trs(L"「") + ccgsl::utf8ToWide(fileName)
                    + ccgsl::trs(L"」已不在下载目录中。请重新下载。"))));
                dlg.CloseButtonText(ccgsl::tr(L"知道了"));
                dlg.XamlRoot(XamlRoot());
                ccgsl::ui::applyDialogTheme(dlg);
                ccgsl::ui::showDialogTotal(dlg);
                return;
            }
            ccgsl::AppBus::instance().setPendingCore(abs);
            ccgsl::AppBus::instance().requestNav("configure");
        }, [this](const std::wstring& msg) {
            try {
                SourceStatus().Text(hstring(ccgsl::trs(L"打开已下载核心失败: ") + msg));
            } catch (...) {
            }
        });
    }
}
