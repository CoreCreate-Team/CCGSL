#include "pch.h"
#include "SteamPage.xaml.h"
#if __has_include("SteamPage.g.cpp")
#include "SteamPage.g.cpp"
#endif

#include "core/CCGSLAssetRepo.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLIconCache.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerProcess.h"
#include "core/CCGSLSteamService.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"

#include "nlohmann/json.hpp"

#include <winrt/Microsoft.UI.Xaml.Automation.h>

#include <algorithm>
#include <functional>
#include <limits>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;
using namespace Microsoft::UI::Xaml::Shapes;

namespace winrt::CCGSL::implementation
{
#include "SteamPageDetail.h"

    void SteamPage::RenderGames()
    {
        // Total: runs inside a XAML TextChanged handler — an exception here
        // (e.g. a broken egg file in CCGSL/eggs) would fail-fast the app.
        // Also fires during InitializeComponent when GameCardList may not be
        // connected yet (null deref -> AV).
        const auto cards = GameCardList();
        if (!cards) {
            return;
        }
        try {
            m_renderQueue.clear();
            m_renderIndex = 0;
            cards.Items().Clear();
            // 骨架式加载:游戏列表解析期间显示占位卡片。
            for (int i = 0; i < 12; ++i) {
                cards.Items().Append(ccgsl::ui::skeletonGameCard(320, 280));
            }
            // 资源仓库未就绪时保持骨架屏(加载完成后由回调重渲染);
            // 加载失败则放行,渲染内置兜底列表。
            auto& repo = ccgsl::CCGSLAssetRepo::instance();
            if (!repo.ready() && !m_repoFailed) {
                repo.ensureLoaded();
                return;
            }
            m_games = ccgsl::CCGSLSteamService::instance().games();
            // filter by Chinese name / English name / AppID.
            const auto searchBox = GameSearchBox();
            const std::string query = searchBox
                ? ccgsl::toLower(winrt::to_string(searchBox.Text())) : std::string();
            m_filteredGames.clear();
            if (m_games.is_array()) {
                for (const auto& g : m_games) {
                    if (!g.is_object()) {
                        continue;
                    }
                    if (!query.empty()) {
                        const std::string hay = ccgsl::toLower(
                            ccgsl::jget(g, "name_cn", std::string()) + " "
                            + ccgsl::jget(g, "name_en", std::string()) + " "
                            + ccgsl::jget(g, "appid", std::string()));
                        if (hay.find(query) == std::string::npos) {
                            continue;
                        }
                    }
                    m_filteredGames.push_back(g);
                }
            }
            if (m_filteredGames.empty()) {
                cards.Items().Clear(); // 无结果:移除骨架屏
            }
            // 搜索条件变化/重新渲染时回到第一页。
            m_page = 0;
            RenderCurrentPage();
        } catch (const std::exception& e) {
            CCGSL_LOG_ERROR("RenderGames 异常: " + std::string(e.what()));
        } catch (...) {
            CCGSL_LOG_ERROR("RenderGames 未知异常");
        }
    }

    void SteamPage::RenderCurrentPage()
    {
        // 从过滤后的完整列表切出当前页,分块渐进渲染(分页 + 分块
        // 双保险,大列表下页面滚动依然顺滑)。
        const auto cards = GameCardList();
        if (!cards) {
            return;
        }
        const size_t total = m_filteredGames.size();
        const size_t pageCount = total == 0 ? 1 : (total + m_pageSize - 1) / m_pageSize;
        if (m_page >= pageCount) {
            m_page = pageCount - 1;
        }
        const size_t begin = m_page * m_pageSize;
        const size_t end = (std::min)(begin + m_pageSize, total);
        m_renderQueue.clear();
        m_renderIndex = 0;
        for (size_t i = begin; i < end; ++i) {
            m_renderQueue.push_back(m_filteredGames[i]);
        }
        cards.Items().Clear();
        for (int i = 0; i < 8; ++i) {
            cards.Items().Append(ccgsl::ui::skeletonGameCard(320, 280));
        }
        UpdatePager();
        RenderGamesChunk();
    }

    void SteamPage::UpdatePager()
    {
        const size_t total = m_filteredGames.size();
        const size_t pageCount = total == 0 ? 1 : (total + m_pageSize - 1) / m_pageSize;
        try {
            GamePagerBar().Visibility(total > m_pageSize ? Visibility::Visible : Visibility::Collapsed);
            PrevPageButton().IsEnabled(m_page > 0);
            NextPageButton().IsEnabled(m_page + 1 < pageCount);
            PageInfoText().Text(hstring(
                ccgsl::trs(L"第 ") + std::to_wstring(m_page + 1) + L" / " + std::to_wstring(pageCount)
                + ccgsl::trs(L" 页 · 共 ") + std::to_wstring(total) + ccgsl::trs(L" 个游戏")));
        } catch (...) {
        }
    }

    void SteamPage::RenderGamesChunk()
    {
        // Incremental rendering: build the cards in small batches spread
        // across UI ticks so a large game library never freezes the page
        // (Microsoft-Store-style progressive fill).
        const auto cards = GameCardList();
        if (!cards) {
            return;
        }
        const size_t end = (std::min)(m_renderIndex + 12, m_renderQueue.size());
        if (m_renderIndex == 0) {
            cards.Items().Clear(); // 移除骨架屏
        }
        for (; m_renderIndex < end; ++m_renderIndex) {
            cards.Items().Append(BuildGameCard(m_renderQueue[m_renderIndex]));
        }
        if (m_renderIndex < m_renderQueue.size()) {
            const auto weak = get_weak();
            ccgsl::AppBus::instance().dispatch([weak]() {
                if (const auto strong = weak.get()) {
                    strong.get()->RenderGamesChunk();
                }
            });
        }
    }

    void SteamPage::RenderDeployed()
    {
        DeployedList().Items().Clear();
        m_running = ccgsl::CCGSLServerProcess::instance().runningServers();
        const json servers = ccgsl::CCGSLSteamService::instance().steamServers();
        int count = 0;
        if (servers.is_array()) {
            for (const auto& entry : servers) {
                if (!entry.is_object()) {
                    continue;
                }
                const int globalIndex = ccgsl::jget(entry, "global_index", -1);
                const json cfg = ccgsl::jget(entry, "config", json::object());
                if (!cfg.is_object()) {
                    continue;
                }
                DeployedList().Items().Append(BuildDeployedCard(cfg, globalIndex));
                ++count;
            }
        }
        EmptyDeployedTip().Visibility(count == 0 ? Visibility::Visible : Visibility::Collapsed);
    }

    FrameworkElement SteamPage::BuildGameCard(const json& game)
    {
        const std::string nameCn = ccgsl::jget(game, "name_cn", std::string());
        const std::string nameEn = ccgsl::jget(game, "name_en", std::string());
        const std::string display = nameCn.empty() ? nameEn : nameCn;
        const std::string appid = ccgsl::jget(game, "appid", std::string());
        const std::string tip = ccgsl::jget(game, "tip", std::string());

        const auto cardBrush = lookupBrush(L"CardBackgroundFillColorDefaultBrush", ccgsl::ui::kFallbackCardBg);
        const auto strokeBrush = lookupBrush(L"CardStrokeColorDefaultBrush", ccgsl::ui::kFallbackCardStroke);
        const auto fgBrush = lookupBrush(L"TextFillColorPrimaryBrush", ccgsl::ui::kFallbackTextPrimary);
        const auto fgSecondary = lookupBrush(L"TextFillColorSecondaryBrush", ccgsl::ui::kFallbackTextSecondary);

        Border card;
        card.Background(cardBrush);
        card.BorderBrush(strokeBrush);
        card.BorderThickness(ThicknessHelper::FromUniformLength(1));
        card.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
        card.Margin(ThicknessHelper::FromLengths(12, 12, 12, 12));
        card.Padding(ThicknessHelper::FromLengths(14, 12, 14, 12));
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(
            card, L"SteamGameCard");

        StackPanel panel;
        panel.Spacing(6);

        // Steam 卡片图:固定高度图片区,静态骨架占位 + 图片字节缓存
        // 直换;图片加载与否都不改变卡片文字布局高度。
        {
            const std::string key = ccgsl::jget(game, "key", std::string());
            const std::string iconPath =
                ccgsl::CCGSLSteamService::instance().localIconPath(appid, key);
            // 诊断日志:仅记录前几张卡片的解析结果,确认图标 URL 是否命中。
            static int s_cardDiag = 0;
            if (s_cardDiag < 5) {
                ++s_cardDiag;
                CCGSL_LOG_INFO("steamcard diag: appid=" + appid + " key=" + key
                               + " icon=" + iconPath);
            }
            Border imgBorder;
            imgBorder.CornerRadius(CornerRadiusHelper::FromUniformRadius(6));
            imgBorder.HorizontalAlignment(HorizontalAlignment::Stretch);
            imgBorder.Height(132); // 固定高度:布局稳定,不受图片加载状态影响
            SolidColorBrush staticBg;
            staticBg.Color(Windows::UI::Color{ 0xFF, 0xE6, 0xE8, 0xEA });
            imgBorder.Background(staticBg);
            Grid wrap;
            // 骨架占位:静态灰色块,自适应填满图片区(加载中/失败/无图均可见),
            // 自带 6px 圆角,与图片区一致。
            auto skel = ccgsl::ui::skeletonBlock(268, 132, 6);
            skel.Width(std::numeric_limits<double>::quiet_NaN());
            skel.Height(std::numeric_limits<double>::quiet_NaN());
            skel.HorizontalAlignment(HorizontalAlignment::Stretch);
            skel.VerticalAlignment(VerticalAlignment::Stretch);
            wrap.Children().Append(skel);
            // 无图占位文字:始终垫在图片层下方(图片加载成功后盖住它,
            // 无图/图片加载失败时显示「暂无图片」)。
            TextBlock noImgTb;
            noImgTb.Text(W(ccgsl::trs(L"暂无图片")));
            noImgTb.FontSize(13);
            noImgTb.Opacity(0.55);
            noImgTb.HorizontalAlignment(HorizontalAlignment::Center);
            noImgTb.VerticalAlignment(VerticalAlignment::Center);
            wrap.Children().Append(noImgTb);
            if (!iconPath.empty()) {
                // 图片层:圆角 Border + ImageBrush 背景(背景随 CornerRadius
                // 自动圆角裁切),UniformToFill 铺满不留骨架边。
                // 图片字节经 CCGSLIconCache 预取后同步解码直换,无淡入
                // 动画、无骨架微光,消除加载期闪烁;未缓存时后台预取,
                // 到位后直接换图(骨架保持静态)。
                Border imgFill;
                imgFill.CornerRadius(CornerRadiusHelper::FromUniformRadius(6));
                imgFill.HorizontalAlignment(HorizontalAlignment::Stretch);
                imgFill.VerticalAlignment(VerticalAlignment::Stretch);
                imgFill.Opacity(0);
                const auto applyImage =
                    [imgFill](const Microsoft::UI::Xaml::Media::Imaging::BitmapImage& bmp,
                              std::function<void(bool ok)> onDone) {
                        try {
                            Microsoft::UI::Xaml::Media::ImageBrush brush;
                            brush.ImageSource(bmp);
                            brush.Stretch(Microsoft::UI::Xaml::Media::Stretch::UniformToFill);
                            brush.AlignmentX(Microsoft::UI::Xaml::Media::AlignmentX::Center);
                            brush.AlignmentY(Microsoft::UI::Xaml::Media::AlignmentY::Center);
                            imgFill.Background(brush);
                            if (onDone) {
                                onDone(true);
                            }
                        } catch (...) {
                            if (onDone) {
                                onDone(false);
                            }
                        }
                    };
                const auto fadeIn = [imgFill](bool ok) {
                    if (!ok) {
                        return; // 解码失败:保留静态骨架
                    }
                    try {
                        imgFill.Opacity(1);
                    } catch (...) {
                    }
                };
                // 发起页存活判定(注册时取弱引用,见 CardUtils.h 的 DecodeAliveGate):
                // 图标解码是异步的,落地时这一页可能已经被导航切走,那时再让 XAML
                // 处理这张 BitmapImage 会抛 E_UNEXPECTED 后 fail-fast。
                const ccgsl::ui::DecodeAliveGate alive = ccgsl::ui::pageAliveGate(get_weak());
                bool applied = false;
                if (iconPath.rfind("http", 0) == 0) {
                    const auto* bytes = ccgsl::CCGSLIconCache::instance().getBytes(iconPath);
                    if (bytes && !bytes->empty()) {
                        try {
                            applyImage(ccgsl::ui::bitmapFromBytes(
                            *bytes, 640, fadeIn, alive,
                            ccgsl::ui::DecodeSource{ "SteamPageGames.cpp 缓存命中",
                                                     ccgsl::ui::decodeFileBaseName(iconPath) }), {});
                            applied = true;
                        } catch (...) {
                        }
                    }
                    if (!applied) {
                        ccgsl::CCGSLIconCache::instance().prefetch(
                            iconPath, [imgFill, applyImage, fadeIn, iconPath, alive](bool ok) {
                                if (!ok) {
                                    CCGSL_LOG_WARNING("steamcard prefetch failed: " + iconPath);
                                    return; // 保留静态骨架
                                }
                                const auto* b =
                                    ccgsl::CCGSLIconCache::instance().getBytes(iconPath);
                                if (!b || b->empty()) {
                                    return;
                                }
                                try {
                                    applyImage(ccgsl::ui::bitmapFromBytes(
                                *b, 640, fadeIn, alive,
                                ccgsl::ui::DecodeSource{ "SteamPageGames.cpp prefetch 回填",
                                                         ccgsl::ui::decodeFileBaseName(iconPath) }), {});
                                } catch (...) {
                                }
                            });
                    }
                } else {
                    // 本地路径走"宽路径读字节 + 内存流解码"(不挂 file:// URI:
                    // 中文目录下 URI 层按 ANSI 解百分号编码 ⇒ 图标静默不显示)。
                    try {
                        Microsoft::UI::Xaml::Media::Imaging::BitmapImage bmp;
                        if (ccgsl::ui::bitmapFromLocalFile(
                        iconPath, 640, bmp, {}, alive,
                        ccgsl::ui::DecodeSource{ "SteamPageGames.cpp 本地图标",
                                                 ccgsl::ui::decodeFileBaseName(iconPath) })) {
                            applyImage(bmp, {});
                            imgFill.Opacity(1);
                            applied = true;
                        }
                    } catch (...) {
                    }
                }
                wrap.Children().Append(imgFill);
            }
            // 无图/图片解码失败时,骨架块上的「暂无图片」文字即为占位。
            imgBorder.Child(wrap);
            panel.Children().Append(imgBorder);
        }

        // 标题行:名称列(*)自动省略超长名称,AppID 徽标完整显示,
        // 不再因横向排布溢出被卡片裁切。
        Grid header;
        {
            ColumnDefinition c0;
            c0.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
            header.ColumnDefinitions().Append(c0);
            ColumnDefinition c1;
            c1.Width(GridLengthHelper::Auto());
            header.ColumnDefinitions().Append(c1);
        }
        TextBlock nameTb;
        nameTb.Text(H(display));
        nameTb.FontSize(16);
        nameTb.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        nameTb.Foreground(fgBrush);
        nameTb.TextTrimming(TextTrimming::CharacterEllipsis);
        nameTb.VerticalAlignment(VerticalAlignment::Center);
        header.Children().Append(nameTb);
        Grid::SetColumn(nameTb, 0);

        // 右侧徽标列 = 可选「需 wine/proton/mono」小标记 + AppID 徽标。
        // 用横向 StackPanel 装:没有标记时它只有一个子元素,与改前的单徽标布局
        // **逐像素等价**(间距只作用在子元素之间,不引入外边距)。
        //
        // 为什么是"标记"而不是"过滤"(用户口径):这 27 个 egg 的启动方式依赖
        // wine/proton/mono,在 Windows 上直接部署跑不起来 —— 但**能不能跑**是用户的
        // 环境问题(装了转译层就能跑),CCGSL 不该替用户把列表砍掉。所以只提示、
        // 不过滤,决策权留在用户手里。
        // 视觉上刻意"不喧宾夺主":沿用卡片现有的小徽标样式(圆角 4 / padding 6,2 /
        // FontSize 11),**没有**新增阴影、变换或任何 Storyboard(红线 §3)。
        StackPanel badgeRow;
        badgeRow.Orientation(Orientation::Horizontal);
        badgeRow.Spacing(6);
        badgeRow.VerticalAlignment(VerticalAlignment::Center);

        const std::string via = ccgsl::jget(game, "runs_windows_binary_via", std::string());
        if (!via.empty()) {
            // 全句走词条表:en_US 下不会漏汉字(三句都有对应英文词条)。
            const hstring viaText = via == "wine"     ? ccgsl::tr(L"需要 Wine")
                                  : via == "proton"   ? ccgsl::tr(L"需要 Proton")
                                  : via == "mono"     ? ccgsl::tr(L"需要 Mono")
                                                      : ccgsl::tr(L"需要兼容层");
            Border viaBadge;
            viaBadge.CornerRadius(CornerRadiusHelper::FromUniformRadius(4));
            viaBadge.Padding(ThicknessHelper::FromLengths(6, 2, 6, 2));
            viaBadge.VerticalAlignment(VerticalAlignment::Center);
            SolidColorBrush viaBg;
            viaBg.Color(Windows::UI::Color{ 0x22, 0xE6, 0x8A, 0x00 }); // 与「部署中」徽标同色
            viaBadge.Background(viaBg);
            TextBlock viaTb;
            viaTb.Text(viaText);
            viaTb.FontSize(11);
            SolidColorBrush viaFg;
            viaFg.Color(Windows::UI::Color{ 0xFF, 0xB5, 0x6A, 0x00 });
            viaTb.Foreground(viaFg);
            Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(
                viaTb, L"SteamTranscodeBadge");
            viaBadge.Child(viaTb);
            badgeRow.Children().Append(viaBadge);
        }

        Border badge;
        badge.CornerRadius(CornerRadiusHelper::FromUniformRadius(4));
        badge.Padding(ThicknessHelper::FromLengths(6, 2, 6, 2));
        badge.Margin(ThicknessHelper::FromLengths(8, 0, 0, 0));
        badge.VerticalAlignment(VerticalAlignment::Center);
        SolidColorBrush badgeBg;
        badgeBg.Color(Windows::UI::Color{ 0x22, 0x4D, 0x9F, 0xE3 });
        badge.Background(badgeBg);
        TextBlock badgeTb;
        badgeTb.Text(H(appid));
        badgeTb.FontSize(11);
        SolidColorBrush badgeFg;
        badgeFg.Color(Windows::UI::Color{ 0xFF, 0x4D, 0x9F, 0xE3 });
        badgeTb.Foreground(badgeFg);
        badge.Child(badgeTb);
        badgeRow.Children().Append(badge);
        header.Children().Append(badgeRow);
        Grid::SetColumn(badgeRow, 1);
        panel.Children().Append(header);

        // 描述最多两行(超出省略号截断),并固定预留两行高度:
        // 一行描述不把卡片压矮,所有卡片高度一致,翻页/搜索整齐不跳动。
        // 完整介绍仍可在点击卡片后的详情弹窗查看。
        TextBlock tipTb;
        tipTb.Text(H(tip.empty() ? "暂无简介" : tip));
        tipTb.FontSize(12);
        tipTb.Foreground(fgSecondary);
        tipTb.TextWrapping(TextWrapping::Wrap);
        tipTb.MaxLines(2);
        tipTb.TextTrimming(TextTrimming::CharacterEllipsis);
        tipTb.MinHeight(32); // 两行高度预留(FontSize 12 × 2)
        panel.Children().Append(tipTb);

        Button deploy;
        deploy.Content(box_value(W(ccgsl::trs(L"部署"))));
        deploy.HorizontalAlignment(HorizontalAlignment::Left);
        // 强调色按钮:从应用资源取 AccentButtonStyle(代码构建的按钮需手动应用)。
        try {
            const auto res = Application::Current().Resources();
            if (res.HasKey(box_value(ccgsl::tr(L"AccentButtonStyle")))) {
                const auto styleObj = res.Lookup(box_value(ccgsl::tr(L"AccentButtonStyle")));
                if (styleObj) {
                    deploy.Style(styleObj.as<winrt::Microsoft::UI::Xaml::Style>());
                }
            }
        } catch (...) {
        }
        deploy.Click([this, game](auto&&, auto&&) { PromptDeploy(game); });
        // A template TextBlock can be the original tap source; stop the
        // deployment button's routed tap before the card opens another dialog.
        deploy.Tapped([](IInspectable const&,
                        Microsoft::UI::Xaml::Input::TappedRoutedEventArgs const& e) {
            e.Handled(true);
        });
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(
            deploy, L"SteamDeployBtn");
        panel.Children().Append(deploy);

        // 点击卡片(除部署按钮外)弹出详情弹窗。
        card.Tapped([this, game](auto&&, auto&& e) {
            try {
                if (const auto src = e.OriginalSource().try_as<FrameworkElement>()) {
                    // 点在按钮/可交互子控件上时不弹详情。
                    if (src.try_as<Button>() || src.try_as<HyperlinkButton>()) {
                        return;
                    }
                }
            } catch (...) {
            }
            ShowGameDetail(game);
        });

        card.Child(panel);
        ccgsl::ui::styleCardFlat(card);
        return card;
    }

    void SteamPage::ShowGameDetail(const json& game)
    {
        const std::string nameCn = ccgsl::jget(game, "name_cn", std::string());
        const std::string nameEn = ccgsl::jget(game, "name_en", std::string());
        const std::string display = nameCn.empty() ? nameEn : nameCn;
        const std::string appid = ccgsl::jget(game, "appid", std::string());
        const std::string author = ccgsl::jget(game, "author", std::string());
        const std::string version = ccgsl::jget(game, "version", std::string());
        const std::string tip = ccgsl::jget(game, "tip", std::string());

        ContentDialog dialog;

        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(H(display)));
        dialog.PrimaryButtonText(ccgsl::tr(L"部署"));
        dialog.CloseButtonText(ccgsl::tr(L"关闭"));
        dialog.DefaultButton(ContentDialogButton::Close);
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        ScrollViewer sv;
        sv.MaxHeight(440);
        StackPanel panel;
        panel.Spacing(10);
        panel.MinWidth(480);

        const auto addRow = [&panel](const winrt::hstring& label, const std::string& value) {
            if (value.empty()) {
                return;
            }
            StackPanel row;
            row.Orientation(Orientation::Horizontal);
            row.Spacing(8);
            TextBlock lb;
            lb.Text(label);
            lb.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
            lb.MinWidth(70);
            row.Children().Append(lb);
            TextBlock vb;
            vb.Text(H(value));
            vb.TextWrapping(TextWrapping::Wrap);
            row.Children().Append(vb);
            panel.Children().Append(row);
        };
        addRow(W(ccgsl::trs(L"AppID")), appid);
        addRow(W(ccgsl::trs(L"作者")), author);
        addRow(W(ccgsl::trs(L"版本")), version);

        TextBlock desc;
        desc.Text(H(tip.empty() ? "暂无简介" : tip));
        desc.TextWrapping(TextWrapping::Wrap);
        desc.Opacity(0.85);
        panel.Children().Append(desc);

        sv.Content(panel);
        dialog.Content(sv);

        dialog.PrimaryButtonClick([this, game](ContentDialog const&, ContentDialogButtonClickEventArgs const&) {
            // 等本弹窗关闭后再打开配置弹窗(同一 XamlRoot 上同时
            // 显示两个 ContentDialog 会失败)。
            const auto weak = get_weak();
            ccgsl::AppBus::instance().dispatch([weak, game]() {
                if (const auto strong = weak.get()) {
                    strong.get()->PromptDeploy(game);
                }
            });
        });
        ccgsl::ui::showDialogTotal(dialog);
    }

}
