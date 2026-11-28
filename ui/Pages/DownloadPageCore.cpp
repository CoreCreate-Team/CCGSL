#include "pch.h"
#include "DownloadPage.xaml.h"
#if __has_include("DownloadPage.g.cpp")
#include "DownloadPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLCoreProfile.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLDownloadApi.h"
#include "core/CCGSLDownloadEntries.h"
#include "core/CCGSLDownloadTask.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLIconCache.h"
#include "core/CCGSLJavaDetector.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLVersion.h"
#include "ui/AppBus.h"
#include "ui/ActionGuard.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
// 卡片版式族单一来源(B4b):必须在**文件作用域**包含,不要放进下面的
// `namespace winrt::CCGSL::implementation` 里(那会造成嵌套遮蔽,见该头注释)。
#include "ui/Pages/CoreCardChrome.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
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

    void DownloadPage::appendCoreCard(const std::string& rawName, const nlohmann::json& core,
                                      const GridView& grid)
    {
        // 取证埋点:每张卡片的构建耗时(高频点,只在离开时一行;超过阈值才打 [SLOW])。
        ccgsl::ui::ProbeScope probeAppendCoreCard("download appendCoreCard(卡片创建)", true);
        // 核心名来自镜像接口(可能含非法 UTF-8 / 代理区 / 超长文本):
        // 进入 hstring/XAML 之前统一净化 + 按字符边界截断。
        const std::string name = ccgsl::sanitizeUiText(rawName, 64);
        if (name.empty()) {
            return;
        }
        Border card;
        // 卡片外壳(单一来源,见 ui/Pages/CoreCardChrome.h):230 宽 / 最小高 170 /
        // 圆角 10 / 内边距 14 / 四周 8px 留白 / 透明描边。
        // 四周 8px 留白:GridView 布局会忽略 GridViewItem 的 Margin,
        // 但内容(卡片)自身的 Margin 参与测量——悬浮放大/上浮时
        // 卡片不会被滚动视口边缘裁切。230+8*2 的单元宽度让默认
        // 1555px 窗口宽度下每行正好排 4 张卡片。
        {
            ccgsl::ui::CoreCardChrome chrome;
            chrome.width = 230;
            chrome.minHeight = 170;
            chrome.margin8 = true;
            chrome.cornerRadius = 10;
            chrome.padLeft = chrome.padTop = chrome.padRight = chrome.padBottom = 14;
            chrome.bg = ccgsl::ui::CoreCardChrome::Bg::Alt;
            chrome.stroke = ccgsl::ui::CoreCardChrome::Stroke::Transparent;
            chrome.tagText = H(name);
            ccgsl::ui::applyCoreCardChrome(card, chrome);
        }

        StackPanel panel;
        panel.Spacing(8);

        // Logo:创云镜像核心优先用其 icon 接口图片(字节缓存 + 磁盘
        // 缓存);未缓存时先显示本地内置图标/首字母,拉取完成后换图。
        // FastMirror 等无 icon 地址的核心用本地内置图标。
        const std::string iconUrl = ccgsl::sanitizeUiText(
            ccgsl::jget(core, "icon", std::string()), 512);
        // 图标策略(单一来源,见 ui/Pages/CoreCardChrome.h 的 CoreIconRequest):
        // 先摆一个 WinUI3 内置字形占位,真实图片只在**拿到并解码成功**
        // 之后才替换上去;等待中 / 拉取失败 / 解码失败一律保持字形。
        //
        // 不这么做的话:"图标请求失败"的环境(日志里的 iconcache fetch failed)
        // 下,点核心下载后 XAML 会在内部 fail-fast(0xC000027B,绕过所有崩溃钩子
        // → 没有弹窗),该路径与图片的解码/上传到合成器高度相关。用内置字形兜底
        // 后,失败路径完全不碰图片对象:既不会出现空白卡片,也不给合成器制造半成品图元。
        const bool iconsOn = ccgsl::CCGSLConfigManager::instance().boolValue(
            "Software", "cardIcons", true);
        //   1) **随包内置图标优先**(CCGSL/CoreLogos/<core>.png):同步读盘、零网络、
        //      不会再出现"图标加载不出来/加载慢"。构建流程会把创云镜像的核心图标
        //      预先下载进包(见 scripts/build_windows.ps1)。先试 type 再试核心名。
        //   2) 其次用本地图标字节缓存(创云 icon 接口的字节缓存):同样零网络。
        //   3) 都没有 → 保持内置字形占位,并挂 prefetch:拿到图后只切换可见性。
        const std::string coreType = ccgsl::sanitizeUiText(
            ccgsl::jget(core, "type", std::string()), 64);
        ccgsl::ui::CoreIconRequest iconReq;
        iconReq.logoKeys = { coreType, name };
        iconReq.type = coreType;
        iconReq.fileName = name;
        iconReq.iconUrl = iconUrl;
        iconReq.size = 48;
        iconReq.placeholder = ccgsl::ui::CoreIconRequest::Placeholder::Glyph;
        iconReq.glyphPlaceholder = true;
        iconReq.alignLeft = true;
        iconReq.cache = iconsOn;
        iconReq.checkImageData = true;
        iconReq.cacheDecodeSize = 96;
        // 图标解码是异步的(SetSourceAsync 经 AppBus 回 UI 线程):发起页可能早已
        // 被切走,收紧前必须在注册侧取弱引用(禁止在延迟回调里现取)。
        iconReq.alive = ccgsl::ui::pageAliveGate(get_weak());
        const ccgsl::ui::CoreIcon icon = ccgsl::ui::buildCoreIcon(iconReq);
        // 字形与图片**都**挂进面板(图片默认折叠),后续拿到图只切换可见性 ——
        // 不再出现"图片没挂上、却去设置它可见"的错位(上一版就是这样导致图标
        // 永远显示不出来)。
        const bool imageShown = icon.imageShown;
        panel.Children().Append(icon.glyph);
        panel.Children().Append(icon.img);
        if (!imageShown) {
            icon.glyph.Visibility(Visibility::Visible);
        }

        TextBlock nameTb;
        nameTb.Text(H(name));
        nameTb.FontSize(16);
        nameTb.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        panel.Children().Append(nameTb);

        // 核心分型标签:核心列表里混着 Java 版、基岩版(Nukkit 系 / PocketMine)、
        // 代理端与混合端,它们的开服条件并不相同(是否需要 EULA、是否需要 Java、
        // 默认关闭命令)—— 直接标在卡片上,免得选错。
        // 刻意只用一行文本,不引入新的视觉层:每卡片阴影/变换与本机 XAML
        // 内部崩溃强相关。
        {
            std::string mirrorTag;
            if (core.contains("tag") && core["tag"].is_string()) {
                mirrorTag = core["tag"].get<std::string>();
            }
            const std::string familyLabel = ccgsl::coreFamilyLabel(name, mirrorTag);
            if (!familyLabel.empty()) {
                TextBlock familyTb;
                familyTb.Text(H(familyLabel));
                familyTb.FontSize(10);
                familyTb.Opacity(0.65);
                familyTb.TextTrimming(TextTrimming::CharacterEllipsis);
                panel.Children().Append(familyTb);
            }
        }

        TextBlock descTb;
        descTb.Text(H(coreDescriptionZh(name)));
        descTb.FontSize(11);
        descTb.Opacity(0.7);
        descTb.TextWrapping(TextWrapping::Wrap);
        descTb.MaxLines(3);
        descTb.TextTrimming(TextTrimming::CharacterEllipsis);
        panel.Children().Append(descTb);

        card.Child(panel);
        // 扁平卡片:圆角 + 主题底色 + 描边。悬停反馈由框架的 GridView 容器提供,
        // 不为每张卡建变换/Storyboard/指针处理器/阴影(它们是合成器压力的
        // 主要来源,与本机 XAML 内部闪退强相关)。
        ccgsl::ui::styleCardFlat(card);
        grid.Items().Append(card);
    }

    void DownloadPage::CoreCard_ItemClick(IInspectable const&, ItemClickEventArgs const& args)
    {
        // 卡片点击 → 弹出版本/构建对话框:整链(isolate+弹窗+首次构建请求)
        // 隔离,失败时状态文本给出原因而不是把异常抛给 XAML 点击回调。
        ccgsl::ui::runUiAction("DownloadPage", "CoreCard_ItemClick", [this, &args]() {
            const auto el = args.ClickedItem().try_as<FrameworkElement>();
            if (!el) {
                return;
            }
            const std::string name = winrt::to_string(winrt::unbox_value_or<hstring>(el.Tag(), hstring{}));
            if (name.empty()) {
                return;
            }
            OpenCoreDialog(name);
        }, [this](const std::wstring& msg) {
            try {
                SourceStatus().Text(hstring(ccgsl::trs(L"打开核心下载失败: ") + msg));
            } catch (...) {
            }
        });
    }

    void DownloadPage::OpenCoreDialog(const std::string& rawCoreName)
    {
        // 核心名(镜像接口数据)先净化:非法 UTF-8/代理区/超长文本一律在
        // 进入 hstring 之前处理,名称同时用于 m_cores 匹配,故保持一致。
        const std::string coreName = ccgsl::sanitizeUiText(rawCoreName, 64);
        if (coreName.empty()) {
            return;
        }
        // Find the core's mc_versions from the loaded list (FastMirror cores
        // carry them; 创云镜像 cores need a separate versions request).
        const bool coreyun = currentSource() == "CoreYun";
        json versions = json::array();
        std::string typeKey;
        for (const auto& c : m_cores) {
            if (c.is_object() && ccgsl::jget(c, "name", std::string()) == coreName) {
                if (c.contains("type") && c["type"].is_string()) {
                    typeKey = c["type"].get<std::string>();
                }
                if (c.contains("mc_versions") && c["mc_versions"].is_array()) {
                    versions = c["mc_versions"];
                }
                break;
            }
        }

        auto dlg = std::make_shared<DialogState>();
        dlg->coreName = coreName;
        dlg->typeKey = typeKey;
        m_coreDialog = dlg;

        buildCoreVersionDialog(coreName, versions, coreyun, typeKey, dlg);
        ccgsl::ui::showDialogTotal(dlg->dialog);
    }

    void DownloadPage::buildCoreVersionDialog(const std::string& coreName,
                                              const nlohmann::json& versions,
                                              bool coreyun,
                                              const std::string& typeKey,
                                              const std::shared_ptr<DialogState>& dlg)
    {
        ContentDialog dialog;
        ccgsl::ui::applyDialogTheme(dialog);
        dialog.CloseButtonText(ccgsl::tr(L"关闭"));
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        StackPanel panel;
        panel.Spacing(10);
        panel.MinWidth(420);
        panel.MinHeight(300);

        buildVersionDialogHeader(panel, coreName);

        TextBlock verLabel;
        verLabel.Text(ccgsl::tr(L"选择游戏版本"));
        verLabel.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        panel.Children().Append(verLabel);

        ComboBox versionBox = buildVersionSelector(panel, versions, coreyun, typeKey);

        // Java 兼容性提示(随所选版本更新)。
        TextBlock javaHintTb;
        javaHintTb.FontSize(11);
        javaHintTb.Opacity(0.75);
        javaHintTb.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(javaHintTb);
        dlg->javaHint = javaHintTb;
        if (dlg->versionBox && dlg->versionBox.SelectedIndex() >= 0) {
            UpdateJavaHint(dlg);
        }

        TextBlock statusTb;
        statusTb.Opacity(0.7);
        statusTb.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(statusTb);

        TextBlock buildLabel;
        buildLabel.Text(ccgsl::tr(L"构建版本"));
        buildLabel.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        panel.Children().Append(buildLabel);

        ScrollViewer sv;
        sv.MaxHeight(260);
        StackPanel buildsPanel;
        buildsPanel.Spacing(2);
        sv.Content(buildsPanel);
        panel.Children().Append(sv);

        dialog.Content(panel);
        dlg->dialog = dialog;
        dlg->versionBox = versionBox;
        dlg->buildsPanel = buildsPanel;
        dlg->statusTb = statusTb;
        dlg->open = true;

        versionBox.SelectionChanged([this, dlg, coreName, coreyun](IInspectable const&, SelectionChangedEventArgs const&) {
            if (!dlg->open) {
                return;
            }
            loadBuildsForSelection(dlg, coreName, coreyun);
        });

        // FastMirror 核心的版本列表在处理器挂接之前就已完成首次自动选中,
        // 这里补一次初始构建加载(否则构建列表为空,要用户重选版本)。
        if (versionBox.Items().Size() > 0 && versionBox.SelectedIndex() >= 0) {
            loadBuildsForSelection(dlg, coreName, coreyun);
        }

        // 关闭检测用 Closed 事件(同步、对话框对象仍存活)——绝不在
        // ShowAsync 恢复协程里触碰捕获状态(协程帧在该路径被破坏,
        // 曾导致闪退)。
        dialog.Closed([dlg](ContentDialog const&, ContentDialogClosedEventArgs const&) {
            dlg->open = false;
        });
    }

    // 版本对话框头部:核心 LOGO(镜像 icon 缓存优先,内置 Logo 兜底)+ 名称。
    void DownloadPage::buildVersionDialogHeader(const StackPanel& panel, const std::string& coreName)
    {
        StackPanel header;
        header.Orientation(Orientation::Horizontal);
        header.Spacing(10);
        std::string iconUrl;
        for (const auto& c : m_cores) {
            if (c.is_object() && ccgsl::jget(c, "name", std::string()) == coreName) {
                iconUrl = ccgsl::jget(c, "icon", std::string());
                break;
            }
        }
        // 图标回退链走单一实现(F-456):这里与核心卡片不同 ——
        // 先看镜像 icon 的字节缓存,再退到内置 Logo;两处都拿不到就**不放图标**
        // (与卡片不同,卡片有字形占位)。
        ccgsl::ui::CoreIconRequest iconReq;
        iconReq.logoKeys = { coreName };
        iconReq.iconUrl = iconUrl;
        iconReq.size = 32;
        iconReq.placeholder = ccgsl::ui::CoreIconRequest::Placeholder::None;
        iconReq.order = ccgsl::ui::CoreIconRequest::Order::CacheThenBundled;
        iconReq.cache = !iconUrl.empty();
        iconReq.checkImageData = false; // 原实现这里不校验图片头
        iconReq.cacheDecodeSize = 64;
        iconReq.alive = ccgsl::ui::pageAliveGate(get_weak());
        const ccgsl::ui::CoreIcon icon = ccgsl::ui::buildCoreIcon(iconReq);
        if (icon.imageShown) {
            header.Children().Append(icon.img);
        }
        TextBlock titleTb;
        titleTb.Text(H(coreName));
        titleTb.FontSize(18);
        titleTb.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        titleTb.VerticalAlignment(VerticalAlignment::Center);
        header.Children().Append(titleTb);
        panel.Children().Append(header);
    }

    // 版本下拉框:排序填充(版本号从高到低),空列表时按镜像源补请求或提示;
    // 返回下拉框供调用方挂接事件。
    ComboBox DownloadPage::buildVersionSelector(const StackPanel& panel,
                                                const nlohmann::json& versions,
                                                bool coreyun, const std::string& typeKey)
    {
        ComboBox versionBox;
        versionBox.MinWidth(380);
        // 版本列表按版本号从高到低排序:默认选中最高的(且与已装 Java
        // 兼容)版本,镜像返回顺序不再影响默认选项。
        std::vector<std::string> sortedVersions;
        for (const auto& v : versions) {
            if (v.is_string()) {
                sortedVersions.push_back(v.get<std::string>());
            }
        }
        std::sort(sortedVersions.begin(), sortedVersions.end(),
                  [](const std::string& a, const std::string& b) {
                      return ccgsl::compareVersion(a, b) > 0;
                  });
        for (const auto& v : sortedVersions) {
            versionBox.Items().Append(box_value(hstring(ccgsl::utf8ToWide(v))));
        }
        if (versionBox.Items().Size() == 0) {
            if (coreyun && !typeKey.empty()) {
                // 创云镜像:版本列表需要单独请求,先挂上空下拉框,
                // 版本返回后由 ApplyCoreyunVersions 填充。
                panel.Children().Append(versionBox);
                ccgsl::CCGSLDownloadApi::instance().fetchCoreyunVersions(typeKey);
            } else {
                TextBlock none;
                none.Text(ccgsl::tr(L"该核心暂无可用版本。"));
                none.Opacity(0.7);
                panel.Children().Append(none);
            }
        } else {
            panel.Children().Append(versionBox);
            // 默认选中排序后的最高版本(如 26.2 正式版);若已装 Java 不满足,
            // 下方提示区会给出所需 Java 版本(可到「Java 下载」页安装)。
            versionBox.SelectedIndex(0);
        }
        return versionBox;
    }

    // 构建列表加载(版本已选中):清空面板 → 提示 → 按镜像源取构建。
    // SelectionChanged 与首次自动选中共用。
    void DownloadPage::loadBuildsForSelection(const std::shared_ptr<DialogState>& dlg,
                                              const std::string& coreName, bool coreyun)
    {
        const auto cb = dlg->versionBox;
        if (!cb || cb.SelectedIndex() < 0) {
            return;
        }
        const std::string version = winrt::to_string(
            winrt::unbox_value_or<hstring>(cb.SelectedItem(), hstring{}));
        m_dialogVersion = version;
        UpdateJavaHint(dlg);
        if (dlg->buildsPanel) {
            dlg->buildsPanel.Children().Clear();
        }
        if (dlg->statusTb) {
            dlg->statusTb.Text(ccgsl::tr(L"正在加载构建…"));
        }
        if (coreyun) {
            ccgsl::CCGSLDownloadApi::instance().fetchCoreyunBuilds(dlg->typeKey, version);
        } else {
            ccgsl::CCGSLDownloadApi::instance().fetchFastMirrorBuilds(coreName, version);
        }
    }

    void DownloadPage::StartCoreDownload(const std::string& coreName, const std::string& buildLabel,
                                         const std::string& url)
    {
        // 创云镜像构建自带直链;FastMirror 按固定规则拼接下载地址。
        std::string finalUrl = url;
        std::string fileName;
        if (!finalUrl.empty()) {
            fileName = fileNameFromUrl(finalUrl);
        } else {
            // https://download.fastmirror.net/download/{core}/{mc}/{core_version}
            finalUrl = "https://download.fastmirror.net/download/"
                + coreName + "/" + m_dialogVersion + "/" + buildLabel;
            fileName = coreName + "-" + m_dialogVersion + "-" + buildLabel + ".jar";
        }
        if (auto dlg = m_coreDialog; dlg && dlg->open && dlg->dialog) {
            dlg->dialog.Hide();
        }
        // 下载记录带上 核心类型/游戏版本/构建版本,「已下载的核心」
        // 卡片区按镜像源卡片格式展示。
        Enqueue(finalUrl, fileName, coreName, m_dialogVersion, buildLabel);
    }

}
