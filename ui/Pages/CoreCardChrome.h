#pragma once

// 核心卡片版式族单一来源(B4b:F-448 / F-449 / F-455 / F-456)。
//
// 为什么:同一个「核心卡片」在三个文件里各写了一遍 ——
//   ui/Pages/DownloadPageCore.cpp      核心下载列表卡片(230×170、内边距 14)
//   ui/Pages/DownloadPage.xaml.cpp     「已下载的核心」卡片(230×120、内边距 12,10)
//   ui/Pages/ConfigurePageCreate.cpp   新建页「从下载的核心中导入」弹窗行卡片
//                                     (圆角 8、无宽度/最小高度、主题描边)
// 三处必须是"同款卡片",但**数值本来就不同**(审计说三处数值相同是错的:
// 圆角 10/10/8、内边距 14,14,14,14 与 12,10,12,10、两个页面设 230 宽而弹窗不设)。
// 所以这里抽的是**机制**(哪些属性必须一起设、图标回退按什么顺序、
// 「已下载核心」的标题与描述文案怎么拼),不是把数值归一 ——
// 归一数值是可见变化,属于产品决策,不在本次范围。
//
// 包含方式:本头**自带 include**(json/CardUtils/IconCache),因此在
// pch.h 之后于**文件作用域**包含即可。**不要**放进 XAML TU 的
// `namespace winrt::CCGSL::implementation` 里:那会在该命名空间内声明嵌套的
// ccgsl,之后同 TU 所有 `ccgsl::xxx` 都先命中它(实测一次报上百错)。

#include <cstdint>
#include <string>
#include <vector>

#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.Foundation.h>

#include "core/CCGSLCommon.h"
#include "core/CCGSLIconCache.h"
#include "ui/CardUtils.h"
#include "ui/ThemeBrush.h"

#include "nlohmann/json.hpp"

namespace ccgsl::ui {

// ---------------------------------------------------------------------------
// F-455:核心卡片外壳
// ---------------------------------------------------------------------------

// 卡片外壳规格(0 / false = 该站点不设这个属性,保持 WinUI 默认)。
struct CoreCardChrome {
    enum class Bg {
        Default, // CardBackgroundFillColorDefaultBrush + kFallbackCardBg
        Alt,     // 同键 + kFallbackCardBgAlt(下载页两处用的回退色)
    };
    enum class Stroke {
        Transparent, // 中性透明描边(网格卡片:悬停反馈交给框架容器)
        Theme,       // CardStrokeColorDefaultBrush(弹窗里的列表卡片)
    };
    double width = 0;     // 0 = 不设宽度
    double maxWidth = 0;  // 0 = 不设最大宽度
    double minHeight = 0; // 0 = 不设最小高度
    bool margin8 = false; // 四周 8px 留白(GridView 忽略 GridViewItem 的 Margin,
                          // 卡片自身的 Margin 才参与测量,保证悬浮不裁切)
    double cornerRadius = 10;
    double padLeft = 12;
    double padTop = 10;
    double padRight = 12;
    double padBottom = 10;
    Bg bg = Bg::Default;
    Stroke stroke = Stroke::Transparent;
    winrt::hstring tagText{}; // 空 = 不设 Tag
};

inline void applyCoreCardChrome(winrt::Microsoft::UI::Xaml::Controls::Border& card,
                                const CoreCardChrome& s)
{
    using winrt::Microsoft::UI::Xaml::CornerRadiusHelper;
    using winrt::Microsoft::UI::Xaml::ThicknessHelper;
    if (s.width > 0) {
        card.Width(s.width);
    }
    if (s.maxWidth > 0) {
        card.MaxWidth(s.maxWidth);
    }
    if (s.minHeight > 0) {
        card.MinHeight(s.minHeight);
    }
    if (s.margin8) {
        card.Margin(ThicknessHelper::FromLengths(8, 8, 8, 8));
    }
    card.Background(themeBrush(L"CardBackgroundFillColorDefaultBrush",
                               s.bg == CoreCardChrome::Bg::Alt ? kFallbackCardBgAlt
                                                               : kFallbackCardBg));
    card.CornerRadius(CornerRadiusHelper::FromUniformRadius(s.cornerRadius));
    card.Padding(ThicknessHelper::FromLengths(s.padLeft, s.padTop, s.padRight, s.padBottom));
    card.BorderThickness(ThicknessHelper::FromUniformLength(1));
    if (s.stroke == CoreCardChrome::Stroke::Theme) {
        card.BorderBrush(themeBrush(L"CardStrokeColorDefaultBrush", kFallbackCardStroke));
    } else {
        // 中性描边(透明)。商店风悬浮(上浮+阴影+底部强调色底线)在
        // card.Child(panel) 之后调用:底线需要包住真实内容,否则
        // 内容替换会把底线动画目标丢弃,悬停时抛
        // "Animation target not specified" 导致闪退。
        winrt::Microsoft::UI::Xaml::Media::SolidColorBrush transparent;
        transparent.Color(winrt::Windows::UI::Color{ 0x00, 0, 0, 0 });
        card.BorderBrush(transparent);
    }
    if (!s.tagText.empty()) {
        card.Tag(winrt::box_value(s.tagText));
    }
}

// ---------------------------------------------------------------------------
// F-456:核心图标(内置 logo → 图标字节缓存 → 异步换图;失败保持占位)
// ---------------------------------------------------------------------------

// 图标占位物。原先三处的占位方式不同,这里显式写成参数而不是各写一遍:
//   None   只有真图才显示(版本对话框头部:没有图就不放图标)
//   Letter 首字母(「已下载的核心」卡片,识别不出 logo 时)
//   Glyph  内置字形 E7B8(核心下载列表卡片;失败路径完全不碰图片对象 ——
//          图标请求失败的环境下点下载会触发 XAML 内部 fail-fast 0xC000027B)
struct CoreIconRequest {
    enum class Placeholder { None, Letter, Glyph };
    // 内置 logo 的查找顺序:核心下载卡片是「先内置 logo,再字节缓存」;
    // 版本对话框头部相反(它先看缓存里有没有图)。
    enum class Order { BundledThenCache, CacheThenBundled };

    std::vector<std::string> logoKeys; // 按顺序试内置 logo(核心下载卡片 = type, name)
    std::string type;                  // 首字母取它
    std::string fileName;              // 首字母兜底
    std::string iconUrl;               // 字节缓存键(空 = 不走缓存)
    double size = 40;
    Placeholder placeholder = Placeholder::None;
    Order order = Order::BundledThenCache;
    bool cache = false;          // 允许读字节缓存 + 挂 prefetch 换图
    bool checkImageData = false; // 读缓存字节时校验 looksLikeImageData
    int cacheDecodeSize = 96;
    bool glyphPlaceholder = false; // Glyph 占位用内置款(28 号字形、0.75 透明度)
    double placeholderFontSize = 24;
    double placeholderOpacity = 0.5;
    bool alignLeft = false;
    bool verticalCenter = false;
    // Letter 占位是否与图片同尺寸。两处语义不同,故显式区分:
    //   下载页「已下载的核心」卡片 = true(占位顶替图片的位置)
    //   新建页弹窗行卡片 = false(占位在 Auto 列里按自身宽度排版)
    bool letterSized = false;
    // 发起页的存活判定(见 CardUtils.h 的 DecodeAliveGate)。异步解码落地时
    // 页面可能已被导航切走:此时让 XAML 处理这张 BitmapImage 会在
    // Microsoft.UI.Xaml.dll 内部抛 E_UNEXPECTED 并 fail-fast(0xC000027B,
    // 无弹窗无报告)。空 = 不判(调用方保证生命周期)。
    DecodeAliveGate alive;
};

struct CoreIcon {
    winrt::Microsoft::UI::Xaml::Controls::Image img{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock letter{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon glyph{ nullptr };
    bool imageShown = false; // 真图已就位(调用方据此决定挂图还是挂占位)
};

// 首字母:核心类型优先,其次文件名;都空时 '?'。
// 注意语义:原实现把字节值**直接**转 wchar_t(不是按 UTF-8 解码),
// 所以中文名取到的是首字节 —— 这里逐字保留。
inline wchar_t coreIconLetterChar(const std::string& type, const std::string& fileName)
{
    const std::string& src = type.empty() ? fileName : type;
    if (src.empty()) {
        return L'?';
    }
    return static_cast<wchar_t>(static_cast<unsigned char>(src[0]));
}

inline CoreIcon buildCoreIcon(const CoreIconRequest& r)
{
    using winrt::Microsoft::UI::Xaml::HorizontalAlignment;
    using winrt::Microsoft::UI::Xaml::VerticalAlignment;
    using winrt::Microsoft::UI::Xaml::Visibility;
    CoreIcon out;
    out.img = winrt::Microsoft::UI::Xaml::Controls::Image();
    out.img.Width(r.size);
    out.img.Height(r.size);
    out.img.Stretch(winrt::Microsoft::UI::Xaml::Media::Stretch::Uniform);
    if (r.alignLeft) {
        out.img.HorizontalAlignment(HorizontalAlignment::Left);
    }
    if (r.verticalCenter) {
        out.img.VerticalAlignment(VerticalAlignment::Center);
    }

    if (r.placeholder == CoreIconRequest::Placeholder::Glyph) {
        out.glyph = winrt::Microsoft::UI::Xaml::Controls::FontIcon();
        out.glyph.Glyph(L"\xE7B8"); // Segoe Fluent:包/模组图标(与列表里的模组图标一致)
        out.glyph.FontSize(r.glyphPlaceholder ? 28 : r.placeholderFontSize);
        out.glyph.Width(r.size);
        out.glyph.Height(r.size);
        if (r.alignLeft) {
            out.glyph.HorizontalAlignment(HorizontalAlignment::Left);
        }
        out.glyph.Opacity(0.75);
        out.img.Visibility(Visibility::Collapsed); // 只有真正拿到图片才显示
    } else if (r.placeholder == CoreIconRequest::Placeholder::Letter) {
        out.letter = winrt::Microsoft::UI::Xaml::Controls::TextBlock();
        out.letter.Text(winrt::hstring(std::wstring(1, coreIconLetterChar(r.type, r.fileName))));
        out.letter.FontSize(r.placeholderFontSize);
        out.letter.FontWeight(winrt::Microsoft::UI::Text::FontWeights::Bold());
        out.letter.Opacity(r.placeholderOpacity);
        if (r.alignLeft) {
            out.letter.HorizontalAlignment(HorizontalAlignment::Left);
        }
        if (r.verticalCenter) {
            out.letter.VerticalAlignment(VerticalAlignment::Center);
        }
        // 占位与图片同尺寸:只在"占位顶替图片位置"的站点设(见 letterSized 注释)。
        if (r.letterSized) {
            out.letter.Width(r.size);
            out.letter.Height(r.size);
        }
    }

    // 换图:成功才切可见性(+收起字形)。失败一律保持占位 —— 这就是
    // "图标加载不出来"不再演变成卡片空白/fail-fast 的原因。
    const auto applyImage = [&out](const winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage& bmp) {
        try {
            out.img.Source(bmp);
            out.img.Visibility(Visibility::Visible);
            if (out.glyph) {
                out.glyph.Visibility(Visibility::Collapsed);
            }
            out.imageShown = true;
        } catch (...) {
        }
    };
    const auto tryBundledLogo = [&out, &r, &applyImage]() {
        for (const std::string& key : r.logoKeys) {
            if (key.empty()) {
                continue;
            }
            const std::string local = coreLogoPath(key);
            if (local.empty()) {
                continue;
            }
            try {
                // 内置 Logo 走"宽路径读字节 + 内存流解码":file:// URI 在
                // 中文目录下会被 URI 层按 ANSI 解百分号编码 ⇒ 图标静默不显示。
                winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage bmp;
                if (bitmapFromLocalFile(local, 0, bmp, {}, r.alive,
                                        DecodeSource{ "CoreCardChrome.h tryBundledLogo",
                                                      decodeFileBaseName(local) })) {
                    applyImage(bmp);
                }
            } catch (...) {
            }
            break; // 命中第一个存在的内置 logo 就定下来(与收敛前一致)
        }
    };
    const auto cacheBytesUsable = [&r](const std::vector<uint8_t>* bytes) {
        return bytes && !bytes->empty()
               && (!r.checkImageData || ccgsl::CCGSLIconCache::looksLikeImageData(*bytes));
    };
    const auto tryCacheBytes = [&r, &applyImage, &cacheBytesUsable]() {
        const auto* bytes = ccgsl::CCGSLIconCache::instance().getBytes(r.iconUrl);
        if (!cacheBytesUsable(bytes)) {
            return;
        }
        try {
            applyImage(bitmapFromBytes(*bytes, r.cacheDecodeSize, {}, r.alive,
                                       DecodeSource{ "CoreCardChrome.h tryCacheBytes",
                                                     decodeFileBaseName(r.iconUrl) }));
        } catch (...) {
        }
    };

    if (r.order == CoreIconRequest::Order::CacheThenBundled) {
        if (r.cache && !r.iconUrl.empty() && !out.imageShown) {
            tryCacheBytes();
        }
        if (!out.imageShown) {
            tryBundledLogo();
        }
    } else {
        tryBundledLogo();
        if (!out.imageShown && r.cache && !r.iconUrl.empty()) {
            tryCacheBytes();
        }
    }

    // prefetch:拿到图后换掉占位(只在还没有图时挂)。
    if (!out.imageShown && r.cache && !r.iconUrl.empty()) {
        const winrt::Microsoft::UI::Xaml::Controls::Image img = out.img;
        const winrt::Microsoft::UI::Xaml::Controls::FontIcon glyph = out.glyph;
        const std::string url = r.iconUrl;
        const int decodeSize = r.cacheDecodeSize;
        const bool check = r.checkImageData;
        const DecodeAliveGate alive = r.alive;
        ccgsl::CCGSLIconCache::instance().prefetch(
            url, [img, glyph, url, decodeSize, check, alive](bool ok) {
                // 图标拉取是异步的:回来时这一页可能已经被切走。先判存活再碰
                // 任何元素(与本仓既有的 uiAlive 口径一致)。
                if (!ok || (alive && !alive())) {
                    return; // 失败 / 页面已切走:继续保持占位
                }
                const auto* b = ccgsl::CCGSLIconCache::instance().getBytes(url);
                if (!b || b->empty() || (check && !ccgsl::CCGSLIconCache::looksLikeImageData(*b))) {
                    return;
                }
                try {
                    img.Source(ccgsl::ui::bitmapFromBytes(
                    *b, decodeSize, {}, alive,
                    ccgsl::ui::DecodeSource{ "CoreCardChrome.h prefetch 回填",
                                             ccgsl::ui::decodeFileBaseName(url) }));
                    img.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Visible);
                    if (glyph) {
                        glyph.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
                    }
                } catch (...) {
                }
            });
    }
    return out;
}

// ---------------------------------------------------------------------------
// F-448 / F-449:下载记录 → 卡片内容
// ---------------------------------------------------------------------------

struct DownloadedCoreInfo {
    std::string fileName;
    std::string type;
    std::string mcVersion;
    std::string build;
    long long size = 0;
};

// 取展示字段:文件名 / 核心类型 / 游戏版本 / 构建版本 / 大小;结构化字段缺失时
// 用文件名兜底解析(ccgsl::resolveCoreFieldsFromName 单一实现)。
// 文件名不可用时返回 fileName 为空的结构,调用方据此跳过该条目。
inline DownloadedCoreInfo downloadedCoreInfo(const nlohmann::json& entry)
{
    DownloadedCoreInfo info;
    if (!entry.is_object()) {
        return info;
    }
    info.fileName = ccgsl::jget(entry, "name", std::string());
    if (info.fileName.empty()) {
        return info;
    }
    info.type = ccgsl::jget(entry, "core_type", std::string());
    info.mcVersion = ccgsl::jget(entry, "mc_version", std::string());
    info.build = ccgsl::jget(entry, "build", std::string());
    ccgsl::resolveCoreFieldsFromName(info.fileName, info.type, info.mcVersion, info.build);
    info.size = ccgsl::jget(entry, "size", static_cast<long long>(0));
    return info;
}

// 标题:核心类型优先;旧记录识别失败时用文件名去掉扩展名。
inline std::string downloadedCoreTitle(const DownloadedCoreInfo& i)
{
    return i.type.empty() ? i.fileName.substr(0, i.fileName.find_last_of('.')) : i.type;
}

// 描述:游戏版本 / 构建版本 / 大小(空值用 "—");withFileName 时追加
// 换行 + 原文件名(新建页弹窗用,下载页卡片不用)。
inline std::wstring downloadedCoreDesc(const DownloadedCoreInfo& i, bool withFileName = false)
{
    std::wstring desc = ccgsl::trs(L"游戏版本: ")
                        + ccgsl::utf8ToWide(i.mcVersion.empty() ? "—" : i.mcVersion)
                        + ccgsl::trs(L" · 构建版本: ")
                        + ccgsl::utf8ToWide(i.build.empty() ? "—" : i.build) + L" · "
                        + ccgsl::utf8ToWide(ccgsl::humanBytes(static_cast<double>(i.size)));
    if (withFileName) {
        desc += L"\n" + ccgsl::utf8ToWide(i.fileName);
    }
    return desc;
}

// 描述文本块的外观(两处逐字相同):11 号、0.7 透明度、自动换行。
// MaxLines 与 TextTrimming 逐站点不同,由调用方设。
inline void applyCardDescText(winrt::Microsoft::UI::Xaml::Controls::TextBlock& tb)
{
    tb.FontSize(11);
    tb.Opacity(0.7);
    tb.TextWrapping(winrt::Microsoft::UI::Xaml::TextWrapping::Wrap);
}

} // namespace ccgsl::ui
