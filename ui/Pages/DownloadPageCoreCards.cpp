// DownloadPageCoreCards.cpp - 核心卡片列表(外层节流 + 内层构建)。
//
// 从 DownloadPage.xaml.cpp 按变化轴拆出(B10-7 / F-451):核心清单的数据来源与
// 卡片版式的改动只落在本文件。类声明 DownloadPage.xaml.h 未改动。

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

    void DownloadPage::BuildCoreCards(const json& cores)
    {
        ccgsl::ui::ProbeScope probeBuildCoreCards("download BuildCoreCards");
        ccgsl::ui::runUiAction("DownloadPage", "BuildCoreCards", [this, &cores]() {
            BuildCoreCardsInner(cores);
        }, [this](const std::wstring& msg) {
            try {
                SourceStatus().Text(hstring(ccgsl::trs(L"核心列表显示失败: ") + msg));
            } catch (...) {
            }
        });
    }

    void DownloadPage::BuildCoreCardsInner(const json& cores)
    {
        // 取证埋点:整树重建核心卡片(骨架 8 项 → 清空 → 逐张建卡)的总耗时;
        // 单张卡片的耗时见 appendCoreCard / styleCard 的埋点。
        ccgsl::ui::ProbeScope probeBuildCoreCardsInner("download BuildCoreCardsInner(可见树+卡片创建)");
        const auto grid = CoreCardGrid();
        if (!grid) {
            return;
        }
        grid.Items().Clear();
        if (!cores.is_array()) {
            SourceStatus().Text(ccgsl::tr(L"核心列表加载失败"));
            return;
        }
        // 分类下拉框:固定顺序(全部 → 插件 → 模组 → 混合 → 其他),
        // 仅收录镜像返回的分类;分类仅对创云镜像生效。
        {
            static const std::vector<std::string> kOrder = {
                "全部", "插件", "模组", "混合", "其他",
            };
            std::set<std::string> seen;
            for (const auto& c : cores) {
                if (!c.is_object()) {
                    continue;
                }
                const std::string cat = ccgsl::sanitizeUiText(
                    ccgsl::jget(c, "category", std::string()), 16);
                if (!cat.empty()) {
                    seen.insert(cat);
                }
            }
            m_suppressCategoryEvent = true;
            const auto box = CategoryBox();
            box.Items().Clear();
            box.Items().Append(box_value(ccgsl::tr(L"全部")));
            for (const auto& cat : kOrder) {
                if (cat != "全部" && seen.count(cat)) {
                    box.Items().Append(box_value(hstring(ccgsl::utf8ToWide(cat))));
                }
            }
            for (const auto& cat : seen) {
                if (std::find(kOrder.begin(), kOrder.end(), cat) == kOrder.end()) {
                    box.Items().Append(box_value(hstring(ccgsl::utf8ToWide(cat))));
                }
            }
            int selectIndex = 0;
            for (uint32_t i = 0; i < box.Items().Size(); ++i) {
                const std::string itemText = winrt::to_string(
                    winrt::unbox_value_or<hstring>(box.Items().GetAt(i), hstring{}));
                if (itemText == m_category) {
                    selectIndex = static_cast<int>(i);
                    break;
                }
            }
            if (selectIndex == 0) {
                m_category = "全部";
            }
            box.SelectedIndex(selectIndex);
            m_suppressCategoryEvent = false;
        }
        std::vector<std::pair<std::string, json>> picked;
        for (const auto& c : cores) {
            if (!c.is_object()) {
                continue;
            }
            const std::string name = ccgsl::sanitizeUiText(
                ccgsl::jget(c, "name", std::string()), 64);
            if (name.empty()) {
                continue;
            }
            const std::string cat = ccgsl::sanitizeUiText(
                ccgsl::jget(c, "category", std::string()), 16);
            if (m_category != "全部" && cat != m_category) {
                continue;
            }
            picked.emplace_back(name, c);
        }

        // 分批建卡(每帧 kBatch 张),而不是一帧内塞满整个列表。
        //
        // 一次往列表里推 30 张卡(每张带变换、8 个 Storyboard、图标图片)会把
        // "视觉树改动 + 合成器"在同一帧里顶到峰值:部分显卡/驱动组合上紧接着
        // 就会在 XAML 内部抛异常并 fail-fast 闪退(0xC000027B,
        // Microsoft.UI.Xaml.dll+0x3A7515,last-stage 停在 download BuildCoreCards
        // done),该异常绕过 VEH/未处理异常过滤器,用户看到的是"点核心下载直接
        // 消失、没有任何弹窗"。摊到多帧后峰值大幅下降,用户几乎察觉不到
        // (每帧 5 张,几十毫秒内建完)。
        constexpr size_t kBatch = 5;
        const auto weakThis = get_weak();
        auto cursor = std::make_shared<size_t>(0);
        auto step = std::make_shared<std::function<void()>>();
        *step = [weakThis, picked, grid, cursor, step, kBatch]() {
            const auto strong = weakThis.get();
            if (!strong) {
                return;                      // 页面已销毁
            }
            if (!strong.get()->uiAlive()) {
                return;                      // 已切走:不再往树里加元素
            }
            size_t added = 0;
            while (*cursor < picked.size() && added < kBatch) {
                try {
                    strong.get()->appendCoreCard(picked[*cursor].first, picked[*cursor].second,
                                                 grid);
                } catch (...) {
                    // 单张卡失败不影响其余卡片。
                }
                ++(*cursor);
                ++added;
            }
            if (*cursor < picked.size()) {
                strong.get()->DispatcherQueue().TryEnqueue([step]() { (*step)(); });
                return;
            }
            strong.get()->SourceStatus().Text(hstring(
                ccgsl::trs(L"共 ") + std::to_wstring(grid.Items().Size())
                + ccgsl::trs(L" 个核心，点击卡片选择版本下载")));
        };
        (*step)();

        // 自测钩子:Download.autoTest=1 时自动走一遍 Paper 核心下载流程
        // (打开对话框 → 等构建列表 → 下载第一个构建),全程记录日志。
        if (!m_autoTestDone
            && ccgsl::CCGSLConfigManager::instance().value("Download", "autoTest", "0") == "1") {
            m_autoTestDone = true;
            RunAutoTest();
        }
    }
}
