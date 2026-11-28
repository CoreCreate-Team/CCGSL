/*
 * CCGSL - CoreCreateGameServerLauncher
 * 首次开服时的服务器安装目录选择弹窗。
 *
 * 规则:
 *  - 已选过(Server.dirPromptDone)或已有服务器 → 直接 proceed(true);
 *  - 否则弹窗:使用默认文件夹 / 选择其他文件夹… / 取消;
 *  - 取消 → proceed(false),不写 dirPromptDone,下次创建再问;
 *  - 弹窗/选择器任何异常一律放行(proceed(true)),绝不阻塞开服。
 */
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>

#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLServerManager.h"
#include "ui/AppBus.h"
#include "ui/DialogUtils.h"
#include "ui/ThemeUtils.h"

namespace ccgsl::ui {

namespace {
// 目录弹窗互斥:按钮连点/多入口并发时只允许一个弹窗存在。
std::atomic<bool>& serverDirPromptActive()
{
    static std::atomic<bool> s_active{ false };
    return s_active;
}
} // namespace

inline void ensureServerDirChosen(
    const winrt::Microsoft::UI::Xaml::XamlRoot& xamlRoot,
    const std::function<void(bool proceed)>& onResult)
{
    auto& cfg = CCGSLConfigManager::instance();
    if (cfg.boolValue("Server", "dirPromptDone", false)) {
        onResult(true);
        return;
    }
    // 已有服务器:目录显然已定,不再打扰。
    try {
        const auto list = CCGSLServerManager::instance().serverList();
        if (list.is_array() && !list.empty()) {
            onResult(true);
            return;
        }
    } catch (...) {
    }

    bool expected = false;
    if (!serverDirPromptActive().compare_exchange_strong(expected, true)) {
        return; // 已有目录弹窗在进行,忽略本次请求(连点)。
    }

    try {
        winrt::Microsoft::UI::Xaml::Controls::ContentDialog dlg;
        ccgsl::ui::applyDialogTheme(dlg);
        dlg.Title(winrt::box_value(ccgsl::tr(L"选择服务器安装位置")));
        dlg.PrimaryButtonText(ccgsl::tr(L"使用默认文件夹"));
        dlg.SecondaryButtonText(ccgsl::tr(L"选择其他文件夹…"));
        dlg.CloseButtonText(ccgsl::tr(L"取消"));
        dlg.DefaultButton(winrt::Microsoft::UI::Xaml::Controls::ContentDialogButton::Primary);
        dlg.XamlRoot(xamlRoot);

        winrt::Microsoft::UI::Xaml::Controls::StackPanel panel;
        panel.Spacing(10);
        panel.MinWidth(440);

        winrt::Microsoft::UI::Xaml::Controls::TextBlock tip;
        // F-233:两段各自走 tr()(相邻字面量拼接在源码层是两条,分开写才能让
        // "每一段中文都过 tr()" 在源码里逐条可见;zh_CN 下 tr() 回退原文,界面不变)。
        tip.Text(ccgsl::tr(L"首次安装服务器前,请选择服务器文件的存放文件夹。\n")
                 + ccgsl::tr(L"默认文件夹位于程序数据目录下;以后可在「设置 → 服务器设置 → 开服目录」更改。"));
        tip.Opacity(0.75);
        tip.TextWrapping(winrt::Microsoft::UI::Xaml::TextWrapping::Wrap);
        panel.Children().Append(tip);

        winrt::Microsoft::UI::Xaml::Controls::TextBlock pathText;
        pathText.Text(winrt::hstring(ccgsl::utf8ToWide(ccgsl::serverRootDir())));
        pathText.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        pathText.TextWrapping(winrt::Microsoft::UI::Xaml::TextWrapping::Wrap);
        panel.Children().Append(pathText);

        dlg.Content(panel);

        auto picked = std::make_shared<bool>(false);
        dlg.SecondaryButtonClick(
            [dlg, picked](winrt::Microsoft::UI::Xaml::Controls::ContentDialog const&,
                          winrt::Microsoft::UI::Xaml::Controls::ContentDialogButtonClickEventArgs const& args) {
                args.Cancel(true); // 保持弹窗打开,先弹系统文件夹选择器
                std::string path;
                if (ccgsl::pickFolder(
                        ccgsl::AppBus::instance().mainWindowHandle(),
                        path)
                    && !ccgsl::trim(path).empty()) {
                    ccgsl::CCGSLConfigManager::instance().setValue(
                        "Server", "serverDirectory", path);
                    ccgsl::CCGSLConfigManager::instance().setBool(
                        "Server", "dirPromptDone", true);
                    *picked = true;
                    try {
                        dlg.Hide();
                    } catch (...) {
                    }
                }
                // 选择器被取消:留在弹窗内,可重试或改用默认文件夹。
            });
        dlg.Closed(
            [picked, onResult](winrt::Microsoft::UI::Xaml::Controls::ContentDialog const&,
                               winrt::Microsoft::UI::Xaml::Controls::ContentDialogClosedEventArgs const& args) {
                serverDirPromptActive().store(false);
                if (args.Result()
                    == winrt::Microsoft::UI::Xaml::Controls::ContentDialogResult::Primary) {
                    ccgsl::CCGSLConfigManager::instance().setBool(
                        "Server", "dirPromptDone", true);
                    onResult(true);
                } else if (*picked) {
                    onResult(true);
                } else {
                    onResult(false);
                }
            });
        ccgsl::ui::showDialogTotal(dlg);
    } catch (...) {
        // 弹窗构建失败等异常:放行,用默认目录继续,不能阻塞开服。
        serverDirPromptActive().store(false);
        onResult(true);
    }
}

} // namespace ccgsl::ui
