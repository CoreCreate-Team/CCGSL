/*
 * CCGSL - CoreCreateGameServerLauncher
 * 语言应用:遍历可视树,把**命中词典的静态文本**替换为译文(XAML 与 C++ 创建的
 * 静态文本统一覆盖)。仅在 en_US 时调用;未入词典的文本保持原文。
 *
 * F-233(第十七轮):覆盖的属性从 3 种扩到 7 种。
 *   改前只认 TextBlock.Text / ContentControl.Content / AutomationProperties.Name ——
 *   这三条之外的静态中文(XAML 里写死的 `PlaceholderText` / `Header` / InfoBar 的
 *   `Title` / `ToolTipService.ToolTip`)**永远走不到这里**,于是"词条表里明明有译文"
 *   也照样渲染汉字。实测代价:`scripts/i18n_literal_scan.py` 报出的 31 条
 *   `[xaml-nocover]` 里有 **28 条的译文早已存在**(当年加了词条、没人发现属性不过反查表)。
 *   现在这几类属性进**同一次**遍历:新增静态文本只要补词条就生效。
 *
 * 仍然够不到的两类(别把它们当成已覆盖):
 *   * `ContentDialog` 的**本体**是即建即显、不进页面可视树 ⇒ 弹窗文案仍必须走 `tr()`
 *     (台账第十六轮实测结论)。挂在元素上的 `ToolTipService.ToolTip` 是另一回事:
 *     气泡本体是 Popup,但**属性值**就在这棵树上,这里换掉它,弹出的气泡自然是译文。
 *   * `Window.Title`:`Window` 不是 DependencyObject,遍历够不到 ⇒ 走代码里的 `tr()`
 *     (ui/ServerWindow.xaml.cpp 的构造函数)。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <vector>

#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Windows.Foundation.h>

#include "core/CCGSLI18n.h"
#include "core/CCGSLLogger.h"

namespace ccgsl::ui {

// 待触发的延迟重扫定时器:DispatcherQueue 只持弱引用,局部变量出作用域即被
// 释放(定时器永不触发),必须由强引用容器持有,回调触发后自我移除。
//
// (F-627:这个容器原来直接定义在本头文件里的 inline 函数局部 static —— 头文件
//  定义进程状态,任何包含它的 TU 看起来都"有自己一份"。现在只在这里声明,
//  定义搬到 ui/I18nApply.cpp:单一定义点显式、头文件不再持有状态。
//  容器只增不减的边界:回调没触发(队列随窗口一起销毁)时条目会留下,但每个
//  页面最多几条 250ms 定时器,不构成泄漏路径。)
std::vector<winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer>&
pendingLangTimers();

// 命中词典返回译文;未命中(或原文为空)返回空 hstring —— 调用方据此跳过写入
// (绝不能把"查不到"写成空串,那会把界面清空)。
inline winrt::hstring i18nLookup(winrt::hstring const& zh)
{
    if (zh.empty()) {
        return {};
    }
    const auto& d = ccgsl::i18nDict();
    const auto it = d.find(std::wstring(zh.c_str()));
    if (it == d.end()) {
        return {};
    }
    return winrt::hstring(it->second);
}

// 纯字符串属性(PlaceholderText 这类)。
template <typename TSet>
inline void applyTextProp(winrt::hstring const& cur, TSet&& set)
{
    const winrt::hstring en = i18nLookup(cur);
    if (!en.empty()) {
        set(en);
    }
}

// 对象属性(Header / InfoBar.Title / ToolTipService.ToolTip 这类,值类型是
// IInspectable):只有按 hstring 解箱**成功**且命中词条时才写回;控件、绑定、
// 模板等非字符串一律原样留着。
template <typename TSet>
inline void applyBoxedProp(winrt::Windows::Foundation::IInspectable const& cur, TSet&& set)
{
    if (!cur) {
        return;
    }
    winrt::hstring t;   // 注意:不能写 hstring{ nullptr } —— 那个构造函数是 delete 的(C2280)
    try {
        t = winrt::unbox_value<winrt::hstring>(cur);
    } catch (...) {
        return;
    }
    const winrt::hstring en = i18nLookup(t);
    if (!en.empty()) {
        set(winrt::box_value(en));
    }
}

inline void applyLanguageNode(winrt::Microsoft::UI::Xaml::DependencyObject const& node)
{
    // 词典是「中文→英文」单向映射:非英文界面绝不能应用,否则会把中文替换成
    // 英文(服务器详情窗口曾因调用方漏判语言而始终显示英文)。
    if (ccgsl::currentLanguage() != "en_US") {
        return;
    }
    using namespace winrt::Microsoft::UI::Xaml;
    using namespace winrt::Microsoft::UI::Xaml::Controls;
    using namespace winrt::Microsoft::UI::Xaml::Media;
    using namespace winrt::Microsoft::UI::Xaml::Automation;
    try {
        const auto& d = ccgsl::i18nDict();
        if (const auto tb = node.try_as<TextBlock>()) {
            const std::wstring t(tb.Text().c_str());
            const auto it = d.find(t);
            if (it != d.end()) {
                tb.Text(winrt::hstring(it->second));
            }
        } else if (const auto cc = node.try_as<ContentControl>()) {
            const auto content = cc.Content();
            if (content) {
                try {
                    const winrt::hstring t = winrt::unbox_value<winrt::hstring>(content);
                    const auto it = d.find(std::wstring(t.c_str()));
                    if (it != d.end()) {
                        cc.Content(box_value(winrt::hstring(it->second)));
                    }
                } catch (...) {
                    // Content 无法按 hstring 解箱(是控件等),跳过。
                }
            }
        }
        // 无障碍名称按词典同步翻译(读屏与自动化测试读到的名字)。
        try {
            const winrt::hstring name = AutomationProperties::GetName(node);
            if (!name.empty()) {
                const auto it = d.find(std::wstring(name.c_str()));
                if (it != d.end()) {
                    AutomationProperties::SetName(node, winrt::hstring(it->second));
                }
            }
        } catch (...) {
        }
        // F-233:TextBox / ComboBox 的 PlaceholderText(纯 hstring)与 Header(对象属性)。
        // 只列仓库里**实际用到**的两种控件:全仓 .xaml 实测 PlaceholderText 27 处
        // 全部落在 TextBox / ComboBox 上,Header 同样 —— 不预先给没出现的控件加分支。
        try {
            if (const auto tb = node.try_as<TextBox>()) {
                applyTextProp(tb.PlaceholderText(),
                              [&](winrt::hstring const& v) { tb.PlaceholderText(v); });
                applyBoxedProp(tb.Header(),
                               [&](winrt::Windows::Foundation::IInspectable const& v) { tb.Header(v); });
            } else if (const auto cb = node.try_as<ComboBox>()) {
                applyTextProp(cb.PlaceholderText(),
                              [&](winrt::hstring const& v) { cb.PlaceholderText(v); });
                applyBoxedProp(cb.Header(),
                               [&](winrt::Windows::Foundation::IInspectable const& v) { cb.Header(v); });
            }
        } catch (...) {
        }
        // F-233:InfoBar 的标题/正文。文案上它们是"标题",但类型是 **hstring** ——
        // 不是 `ContentDialog.Title` 那种 IInspectable(第一版按对象属性写,
        // 编译期就报 C2665/C2672:"没有重载函数可以转换所有参数类型")。
        // 主窗口那条全局错误条的标题(`MainWindow.xaml` 的 UiErrorBar)就写死在 Title 上。
        try {
            if (const auto ib = node.try_as<InfoBar>()) {
                applyTextProp(ib.Title(),
                              [&](winrt::hstring const& v) { ib.Title(v); });
                applyTextProp(ib.Message(),
                              [&](winrt::hstring const& v) { ib.Message(v); });
            }
        } catch (...) {
        }
        // F-233:提示气泡。值挂在对 DependencyObject 的附加属性上,所以**任何**节点都查;
        // 气泡本体是 Popup、不在可视树里,但属性值在这里换掉之后弹出的就是译文。
        try {
            applyBoxedProp(ToolTipService::GetToolTip(node),
                           [&](winrt::Windows::Foundation::IInspectable const& v) {
                               ToolTipService::SetToolTip(node, v);
                           });
        } catch (...) {
        }
    } catch (...) {
    }
    int n = 0;
    try {
        n = VisualTreeHelper::GetChildrenCount(node);
    } catch (...) {
        return;
    }
    for (int i = 0; i < n; ++i) {
        try {
            applyLanguageNode(VisualTreeHelper::GetChild(node, i));
        } catch (...) {
            // 单个子树异常不中断整树遍历。
        }
    }
}

// 根元素起整树应用语言(仅 en_US 时调用)。
// 控件模板(Button 内容等)在首次加载后才实例化,Loaded 时再补一次。
inline void applyLanguageToTree(winrt::Microsoft::UI::Xaml::DependencyObject const& root)
{
    if (!root) {
        return;
    }
    applyLanguageNode(root);
    if (const auto fe = root.try_as<winrt::Microsoft::UI::Xaml::FrameworkElement>()) {
        fe.Loaded([fe](auto&&, auto&&) {
            try {
                applyLanguageNode(fe);
            } catch (...) {
            }
        });
    }
}

// 折叠内容(Visibility=Collapsed)在显示前模板子元素未实例化,导航时的整树
// 遍历够不到;面板显示后延迟重新应用一次(等布局完成)。仅 en_US 生效。
// root 仍处于折叠状态时其 DispatcherQueue() 为空,故允许传入页面自身的队列。
inline void reapplyLanguageLater(
    winrt::Microsoft::UI::Xaml::FrameworkElement const& root,
    winrt::Microsoft::UI::Dispatching::DispatcherQueue const& fallbackQueue = nullptr)
{
    if (ccgsl::currentLanguage() != "en_US" || !root) {
        return;
    }
    try {
        auto dq = root.DispatcherQueue();
        if (!dq) {
            dq = fallbackQueue;
        }
        if (!dq) {
            return;
        }
        auto timer = dq.CreateTimer();
        timer.Interval(std::chrono::milliseconds(250));
        timer.IsRepeating(false);
        winrt::weak_ref<winrt::Microsoft::UI::Xaml::FrameworkElement> weak{ root };
        // 用 sender 停止并移除自己:lambda 不捕获 timer(无循环引用),
        // 也不能在回调内移除自身处理器(那会在 CoreMessaging 里崩溃)。
        timer.Tick([weak](winrt::Windows::Foundation::IInspectable const& sender, auto&&) {
            try {
                if (const auto t =
                        sender.try_as<winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer>()) {
                    t.Stop();
                    auto& timers = pendingLangTimers();
                    timers.erase(std::remove(timers.begin(), timers.end(), t), timers.end());
                }
                if (const auto strong = weak.get()) {
                    applyLanguageToTree(strong);
                }
            } catch (...) {
            }
        });
        pendingLangTimers().push_back(timer);
        timer.Start();
    } catch (const std::exception& e) {
        CCGSL_LOG_ERROR("i18n: reapply failed: " + std::string(e.what()));
    } catch (...) {
        CCGSL_LOG_ERROR("i18n: reapply failed: unknown");
    }
}

} // namespace ccgsl::ui
