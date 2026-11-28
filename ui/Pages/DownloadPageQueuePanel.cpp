// DownloadPageQueuePanel.cpp - 下载队列面板控制(打开目录 / 暂停 / 继续 / 取消 / 清空 / 展开折叠)。
//
// 从 DownloadPage.xaml.cpp 按变化轴拆出(B10-7 / F-451):队列面板按钮的可用性
// 与展开动画的改动只落在本文件。类声明 DownloadPage.xaml.h 未改动。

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

    void DownloadPage::OpenFolderButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        // XAML 点击回调:文件系统/Shell 调用同样可能抛,隔离后给状态文本。
        ccgsl::ui::runUiAction("DownloadPage", "OpenFolderButton_Click", [this]() {
            std::error_code ec;
            std::filesystem::create_directories("CCGSL/Downloads", ec);
            ccgsl::openLocalFile("CCGSL/Downloads");
        }, [this](const std::wstring& msg) {
            try {
                SourceStatus().Text(hstring(ccgsl::trs(L"打开下载目录失败: ") + msg));
            } catch (...) {
            }
        });
    }

    void DownloadPage::PauseButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::ui::runUiAction("DownloadPage", "PauseButton_Click", []() {
            ccgsl::CCGSLDownloadTask::instance().pause();
        });
    }

    void DownloadPage::ResumeButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::ui::runUiAction("DownloadPage", "ResumeButton_Click", []() {
            ccgsl::CCGSLDownloadTask::instance().resume();
        });
    }

    void DownloadPage::CancelButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::ui::runUiAction("DownloadPage", "CancelButton_Click", []() {
            ccgsl::CCGSLDownloadTask::instance().cancel();
        });
    }

    void DownloadPage::ClearButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::ui::runUiAction("DownloadPage", "ClearButton_Click", [this]() {
            std::erase_if(m_queue, [](const QueueItem& item) {
                return ccgsl::ui::isTerminalDownloadState(item.state);
            });
            RenderQueue();
        });
    }

    void DownloadPage::QueueExpand_Click(IInspectable const&, RoutedEventArgs const&)
    {
        try {
            animateQueuePanel(true);
        } catch (...) {
        }
    }

    void DownloadPage::QueueCollapse_Click(IInspectable const&, RoutedEventArgs const&)
    {
        try {
            animateQueuePanel(false);
        } catch (...) {
        }
    }

    // 右侧下载列表栏伸缩:面板宽度 44 ↔ 250,200ms CubicEase InOut 缓动。
    void DownloadPage::animateQueuePanel(bool expand)
    {
        using Microsoft::UI::Xaml::Media::Animation::CubicEase;
        using Microsoft::UI::Xaml::Media::Animation::DoubleAnimation;
        using Microsoft::UI::Xaml::Media::Animation::Storyboard;
        const auto panel = QueuePanel();
        if (!panel) {
            return;
        }
        constexpr double kExpandedWidth = 250.0;
        constexpr double kCollapsedWidth = 44.0;
        if (expand) {
            QueueContent().Visibility(Visibility::Visible);
            QueueExpandButton().Visibility(Visibility::Collapsed);
            ccgsl::ui::reapplyLanguageLater(QueueContent(), DispatcherQueue());
        }

        CubicEase ease;
        ease.EasingMode(Microsoft::UI::Xaml::Media::Animation::EasingMode::EaseInOut);

        m_queueStoryboard = Storyboard{};
        DoubleAnimation width;
        width.From(expand ? kCollapsedWidth : kExpandedWidth);
        width.To(expand ? kExpandedWidth : kCollapsedWidth);
        width.Duration(Microsoft::UI::Xaml::DurationHelper::FromTimeSpan(
            std::chrono::milliseconds(200)));
        width.EnableDependentAnimation(true);
        width.EasingFunction(ease);
        Storyboard::SetTarget(width, panel);
        Storyboard::SetTargetProperty(width, L"Width");
        m_queueStoryboard.Children().Append(width);

        if (!expand) {
            // 收起动画结束后隐藏内容并显示展开箭头。
            const auto weak = get_weak();
            m_queueStoryboard.Completed([weak](IInspectable const&, IInspectable const&) {
                // 页面可能已被导航切走(对象还活着但脱离视觉树):先判存活再碰元素,
            // 否则 XAML 会抛 E_UNEXPECTED,逃出去就是 fail-fast 闪退。
            if (const auto strong = weak.get(); strong && strong.get()->uiAlive()) {
                    try {
                        strong->QueueContent().Visibility(Visibility::Collapsed);
                        strong->QueueExpandButton().Visibility(Visibility::Visible);
                    } catch (...) {
                    }
                }
            });
        }
        m_queueStoryboard.Begin();
    }
}
