// DownloadPageSource.cpp - 镜像源与分类切换、源内容刷新。
//
// 从 DownloadPage.xaml.cpp 按变化轴拆出(B10-7 / F-451):镜像源集合(SourceBox)、
// 分类集合(CategoryBox)与每个源的加载规则(RefreshSource)的改动只落在本文件。
// 类声明 DownloadPage.xaml.h 未改动 —— 这些仍是 DownloadPage 的成员函数。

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

    std::string DownloadPage::currentSource() const
    {
        // 只有 CoreYun / FastMirror 是合法值(界面下拉也只有这两项)。其余值
        // (历史配置里残留的 MCSLSync / PolarsAPI / RainYun 等)按默认值创云镜像
        // 处理,并留一条 WARN —— 静默降级会让用户以为"选的是极星/雨云",实际
        // 全程走创云镜像,是最难被发现的那种误导。
        // WARN 每次进程只发一条:本函数在页面构造与刷新时都会被调用,同一份坏配置
        // 反复刷同一条警告只会把日志淹掉(有 WARN 可查才是目的)。
        const std::string src = ccgsl::CCGSLConfigManager::instance()
                                    .value("Download", "downloadSource", "CoreYun");
        if (src == "CoreYun" || src == "FastMirror") {
            return src;
        }
        static std::atomic<bool> warnedOnce{false};
        if (!warnedOnce.exchange(true)) {
            CCGSL_LOG_WARNING("镜像源配置不是可用值(downloadSource=\"" + src
                              + "\"),按默认值 CoreYun 处理");
        }
        return "CoreYun";
    }

    void DownloadPage::SourceBox_SelectionChanged(IInspectable const&,
                                                  SelectionChangedEventArgs const&)
    {
        if (m_suppressSourceEvent) {
            return;
        }
        // 切换镜像源会重建整个核心列表:同样隔离异常(网络源切换失败不闪退)。
        ccgsl::ui::runUiAction("DownloadPage", "SourceBox_SelectionChanged", [this]() {
            const auto item = SourceBox().SelectedItem().try_as<ComboBoxItem>();
            if (!item) {
                return;
            }
            const std::string tag = winrt::to_string(
                winrt::unbox_value_or<hstring>(item.Tag(), hstring{}));
            if (tag == "FastMirror" || tag == "CoreYun") {
                ccgsl::CCGSLConfigManager::instance().setValue("Download", "downloadSource", tag);
                RefreshSource();
            }
        }, [this](const std::wstring& msg) {
            try {
                SourceStatus().Text(hstring(ccgsl::trs(L"切换下载源失败: ") + msg));
            } catch (...) {
            }
        });
    }

    void DownloadPage::CategoryBox_SelectionChanged(IInspectable const&,
                                                    SelectionChangedEventArgs const&)
    {
        if (m_suppressCategoryEvent) {
            return;
        }
        // 分类过滤是纯客户端重渲染:失败保留原卡片并提示。
        ccgsl::ui::runUiAction("DownloadPage", "CategoryBox_SelectionChanged", [this]() {
            const auto item = CategoryBox().SelectedItem();
            if (!item) {
                return;
            }
            const std::string cat = winrt::to_string(winrt::unbox_value_or<hstring>(item, hstring{}));
            if (cat.empty()) {
                return;
            }
            m_category = cat;
            // 纯客户端过滤:按当前分类重渲染核心卡片。
            BuildCoreCards(m_cores);
        }, [this](const std::wstring& msg) {
            try {
                SourceStatus().Text(hstring(ccgsl::trs(L"筛选核心失败: ") + msg));
            } catch (...) {
            }
        });
    }

    void DownloadPage::RefreshSource()
    {
        // 网络回调链的入口:请求发起、骨架渲染、镜像源配置读取任一步失败都
        // 不得冒泡到导航/消息泵之外(未捕获异常 = 0xE06D7363 闪退)。
        ccgsl::ui::ProbeScope probeRefreshSource("download RefreshSource(骨架+镜像源列表拉取)");
        ccgsl::ui::runUiAction("DownloadPage", "RefreshSource", [this]() {
            SourceStatus().Text(ccgsl::tr(L"加载中…"));
            // 骨架式加载:API 请求期间显示占位卡片。
            if (const auto grid = CoreCardGrid()) {
                grid.Items().Clear();
                for (int i = 0; i < 8; ++i) {
                    grid.Items().Append(ccgsl::ui::skeletonBlock(240, 170, 10));
                }
            }
            // 分类仅创云镜像提供;FastMirror 源隐藏分类下拉框。
            const bool coreyun = currentSource() == "CoreYun";
            const auto catVis = coreyun ? Visibility::Visible : Visibility::Collapsed;
            try {
                CategoryLabel().Visibility(catVis);
                CategoryBox().Visibility(catVis);
            } catch (...) {
            }
            if (coreyun) {
                m_category = "全部";
            }
            auto& api = ccgsl::CCGSLDownloadApi::instance();
            if (coreyun) {
                api.fetchCoreyunCores();
            } else {
                api.fetchFastMirrorCores();
            }
        }, [this](const std::wstring& msg) {
            // 可见失败:状态文本写明原因,界面保持可用。
            try {
                SourceStatus().Text(hstring(ccgsl::trs(L"获取核心列表失败: ") + msg));
            } catch (...) {
            }
        });
    }

    void DownloadPage::RefreshSourceButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        // XAML 点击回调:RefreshSource 内部已隔离,这里再兜一层边界,
        // 保证任何异常都不逃出回调之外(逃出即 0xC000027B fail-fast 闪退)。
        ccgsl::ui::runUiAction("DownloadPage", "RefreshSourceButton_Click", [this]() {
            RefreshSource();
        }, [this](const std::wstring& msg) {
            try {
                SourceStatus().Text(hstring(ccgsl::trs(L"刷新核心列表失败: ") + msg));
            } catch (...) {
            }
        });
    }
}
