#pragma once

// CardUtils 内部实现细节(仅在 CardUtils.cpp 的 pch.h 与 XAML 头之后、全局 using 之后包含)。

#include <winrt/Microsoft.UI.Composition.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Media.Animation.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>

#include "core/CCGSLCommon.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLModpackConverter.h"
#include "core/CCGSLSteamService.h"
#include "ui/AppBus.h"
#include "ui/DialogUtils.h"

#include <chrono>

namespace {
bool applyCardShadow(Border& card, FrameworkElement const& shadowReceiver,
                     bool hoverLift, bool accentUnderline,
                     Border& underline, Storyboard& lineIn, Storyboard& lineOut)
{
    // 阴影与 Z 位移必须等卡片真正进入视觉树之后再设置 —— 这是本文件里
    // 最要命的一条时序要求:
    //   短时间批量创建"已设 ThemeShadow、但尚未挂载"的卡片(下载页核心列表
    //   一次 30 张,AMD 8845H 集显 + WinUI 1.8 上可复现),XAML 会在随后的
    //   布局阶段在框架内部抛 E_UNEXPECTED,逃出去就是 fail-fast 0xC000027B ——
    //   绕过 VEH/未处理异常过滤器/XAML UnhandledException,用户看到的是
    //   "点下载页偶尔直接闪退、没有任何弹窗"(生产 WER:故障模块
    //   Microsoft.UI.Xaml.dll,P7=8000ffff)。
    // 做法:Loaded 之前只登记一个一次性回调,卡片挂上树后再挂阴影与 Z 位移。
    const auto applyShadow = [](Border target, FrameworkElement receiver) {
        try {
            Media::ThemeShadow shadow;
            if (receiver) {
                shadow.Receivers().Append(receiver);
            }
            target.Shadow(shadow);
            // 阴影深度固定,悬停只做上浮+缩放,视觉位置稳定。
            target.Translation(Windows::Foundation::Numerics::float3{ 0.0f, 0.0f, kRestZ });
        } catch (...) {
            // 阴影失败只影响观感,绝不能让异常逃出去。
        }
    };
    if (card.IsLoaded()) {
        applyShadow(card, shadowReceiver);
    } else {
        card.Loaded([card, shadowReceiver, applyShadow](auto&&, auto&&) {
            applyShadow(card, shadowReceiver);
        });
    }
    if (!hoverLift) {
        return false;
    }

    // 悬停强调色底线(WinUI 3 搜索框风):包一层 Grid,把内容放第 0 行,
    // 底线叠放在同一格底部,不挤占内容布局;负边距让底线贴满卡片
    // 下边缘(越过 Padding),底角圆角与卡片一致。
    // 注意:必须先 card.Child(nullptr) 再挂到 wrap 上——元素已有父级时
    // 直接 Append 会抛 "Element is already the child of another element",
    // 把整个 styleCard 吞进 catch,导致上浮动画与底线全部失效。
    if (accentUnderline) {
        const AccentUnderline built = buildAccentUnderline(card);
        underline = built.underline;
        lineIn = built.lineIn;
        lineOut = built.lineOut;
    }
    return true;
}

// 悬停上浮/缩放动画 + 指针事件(全部内置 XAML 组件)。lineIn/lineOut 与
// underline 由 applyCardShadow 构建,按值传入以被事件 lambda 捕获保活。
void attachCardAnimations(Border& card, Border underline, Storyboard lineIn, Storyboard lineOut)
{
    // 变换:围绕卡片中心的缩放 + Y 轴平移,全部用内置 XAML 组件。
    card.RenderTransformOrigin(Windows::Foundation::Point{ 0.5f, 0.5f });
    TransformGroup group;
    ScaleTransform scaleTf;
    group.Children().Append(scaleTf);
    TranslateTransform moveTf;
    group.Children().Append(moveTf);
    card.RenderTransform(group);

    Storyboard upY = makeEasedSb(moveTf, L"Y", -2.5, 150);
    Storyboard upS = makeEasedSb(scaleTf, L"ScaleX", 1.015, 150);
    Storyboard upSY = makeEasedSb(scaleTf, L"ScaleY", 1.015, 150);
    Storyboard downY = makeEasedSb(moveTf, L"Y", 0.0, 200);
    Storyboard downS = makeEasedSb(scaleTf, L"ScaleX", 1.0, 200);
    Storyboard downSY = makeEasedSb(scaleTf, L"ScaleY", 1.0, 200);
    Storyboard pressS = makeEasedSb(scaleTf, L"ScaleX", 0.985, 90);
    Storyboard pressSY = makeEasedSb(scaleTf, L"ScaleY", 0.985, 90);

    // 生命周期:Storyboard 不塞进卡片的 ResourceDictionary。
    // 下面每个指针事件处理器都按值捕获了需要的 Storyboard(std::function 持有),
    // 只要卡片活着它们就活着 —— 塞进 Resources 保活是多余的,而且代价很大:
    // 下载页核心列表一次建 30 张卡 = 240 次资源字典改动,与 XAML 内部
    // fail-fast(0xC000027B,Microsoft.UI.Xaml.dll)在时间上高度相关。

    // 灵敏度修正:指针移到卡片内部的子控件(按钮/文字)上时,
    // 卡片的 PointerExited 会误触发(WinUI 3 无 IsPointerOver 可查)。
    // 方案:Exited 延迟 150ms 回落;期间只要卡片收到 PointerMoved
    // (子控件冒泡)或重新 Entered,就取消回落并保持抬起状态。
    auto hovering = std::make_shared<bool>(false);
    auto pendingTimer = std::make_shared<Microsoft::UI::Dispatching::DispatcherQueueTimer>(nullptr);
    card.PointerEntered([hovering, pendingTimer, upY, upS, upSY, lineIn, underline](auto&&, auto&&) {
        try {
            if (pendingTimer && *pendingTimer) {
                (*pendingTimer).Stop();
            }
            if (*hovering) {
                return;
            }
            *hovering = true;
            upY.Begin();
            upS.Begin();
            upSY.Begin();
            if (lineIn && underline) {
                lineIn.Begin();
            }
        } catch (...) {
        }
    });
    card.PointerExited([hovering, pendingTimer, downY, downS, downSY, lineOut, underline](auto&& sender, auto&&) {
        try {
            if (const auto el = sender.try_as<Microsoft::UI::Xaml::UIElement>()) {
                const auto dq = el.DispatcherQueue();
                if (!dq) {
                    return;
                }
                auto timer = dq.CreateTimer();
                *pendingTimer = timer;
                timer.Interval(std::chrono::milliseconds(150));
                timer.IsRepeating(false);
                timer.Tick([hovering, downY, downS, downSY, lineOut, underline](auto&&, auto&&) {
                    try {
                        if (!*hovering) {
                            return;
                        }
                        *hovering = false;
                        downY.Begin();
                        downS.Begin();
                        downSY.Begin();
                        if (lineOut && underline) {
                            lineOut.Begin();
                        }
                    } catch (...) {
                    }
                });
                timer.Start();
            }
        } catch (...) {
        }
    });
    card.PointerMoved([hovering, pendingTimer, upY, upS, upSY, lineIn, underline](auto&&, auto&&) {
        try {
            if (pendingTimer && *pendingTimer) {
                (*pendingTimer).Stop();
            }
            if (!*hovering) {
                *hovering = true;
                upY.Begin();
                upS.Begin();
                upSY.Begin();
            }
            if (lineIn && underline) {
                lineIn.Begin();
            }
        } catch (...) {
        }
    });
    card.PointerPressed([pressS, pressSY](auto&&, auto&&) {
        try {
            pressS.Begin();
            pressSY.Begin();
        } catch (...) {
        }
    });
    card.PointerReleased([upY, upS, upSY](auto&&, auto&&) {
        try {
            upY.Begin();
            upS.Begin();
            upSY.Begin();
        } catch (...) {
        }
    });
}

} // namespace


