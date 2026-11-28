/*
 * CCGSL - CoreCreateGameServerLauncher
 * Dialog helpers. A fire_and_forget coroutine that throws (e.g. a second
 * ContentDialog on the same XamlRoot, double-clicks, torn-down popup) has
 * no handler: the process dies via std::terminate. All ShowAsync calls go
 * through total coroutines here.
 *
 * ★ 串行化(run11 缺陷的根治):WinUI **同一个 XamlRoot 上只允许一个
 *   ContentDialog**。原来的实现直接 co_await ShowAsync(),第二个被平台拒绝,
 *   而失败被这里**吞掉** ⇒ "后一个对话框静默消失"(真机观感:"点了没反应")。
 *   run11 实测:恢复完成后连续开的「恢复完成」与「缺核心游戏文件」里,承载
 *   "交给服务器安装/修复流程补齐(由你显式触发)"入口的那一个从未出现。
 *
 *   现在:每个 XamlRoot 一个**队列** —— 入队 + 前一个关闭(让路给拆窗口)后再开
 *   下一个。判定在 core/CCGSLDialogQueue.h(纯逻辑、可回归、可变异)。
 *   **新增的对话框自动受益**:只要走 showDialogTotal,同根上再也不会
 *   "第二个被丢弃"。
 *
 * ★ 失败不再静默:每一次 ShowAsync 失败都记数 + 记原因 + 写 error 日志
 *   (CCGSL/Logs/*.log 里可 grep),计数与原因从 dialogFailureCount() /
 *   dialogLastFailure() 读得到(判据/自测可断言)。为什么不弹一个"对话框失败"
 *   的提示框:那本身又是一个对话框(会自锁在同一个根上);而 WinUI 的失败面里
 *   绝大多数是"根已撕 / 双击重复"这类无害情形,全仓 54 个调用点里没有一个是
 *   "不显示就必须失败"的闸门(闸门都在 PrimaryButtonClick 的取值逻辑里,与
 *   "能不能显示"无关)⇒ 做成"可观测 + 可断言"而不是用户可见弹窗:零噪声、
 *   可查性满格。
 */
#pragma once

#include "core/CCGSLDialogQueue.h"
#include "ui/ActionGuard.h"
#include "core/CCGSLLogger.h"

#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Windows.Foundation.h>

#include <atomic>
#include <coroutine>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace ccgsl::ui {

// ---------------------------------------------------------------- 诊断面 ----

namespace detail {

struct DialogDiagnostics {
    std::atomic<long long> failures{ 0 };
    std::atomic<long long> shown{ 0 };
    std::atomic<long long> queued{ 0 };
    std::mutex m;
    std::string lastFailure;
};

inline DialogDiagnostics& dialogDiagnostics()
{
    static DialogDiagnostics d;
    return d;
}

} // namespace detail

// ShowAsync 失败了几次(恒 0 才是"一个对话框都没被丢")。
inline long long dialogFailureCount()
{
    return detail::dialogDiagnostics().failures.load();
}

// 真的显示出来的对话框个数。
inline long long dialogShownCount()
{
    return detail::dialogDiagnostics().shown.load();
}

// 排过队(等前一个关闭)的对话框个数。> 0 说明串行化**真的在工作**。
inline long long dialogQueuedCount()
{
    return detail::dialogDiagnostics().queued.load();
}

// 最近一次失败的原因(人话;空 = 没失败过)。
inline std::string dialogLastFailure()
{
    auto& d = detail::dialogDiagnostics();
    std::lock_guard<std::mutex> g(d.m);
    return d.lastFailure;
}

// 自测/判据用:把三个计数与原因清掉(只在测试入口调用)。
inline void resetDialogDiagnostics()
{
    auto& d = detail::dialogDiagnostics();
    d.failures.store(0);
    d.shown.store(0);
    d.queued.store(0);
    std::lock_guard<std::mutex> g(d.m);
    d.lastFailure.clear();
}

namespace detail {

using winrt::Microsoft::UI::Xaml::Controls::ContentDialog;
using winrt::Microsoft::UI::Xaml::Controls::ContentDialogResult;

inline std::wstring dialogTitleOf(const ContentDialog& dlg)
{
    try {
        const auto title = dlg.Title();
        if (!title) {
            return std::wstring();
        }
        // 标题是按需装箱的字符串(unbox 失败 ⇒ 没有可读标题,诊断面就用空串)。
        const winrt::hstring text = winrt::unbox_value<winrt::hstring>(title);
        return std::wstring(text.c_str());
    } catch (...) {
        return std::wstring();
    }
}

// 把异常翻译成人话(诊断面用;hresult 的码与 message 都要有)。
inline std::string describeDialogException(std::exception_ptr ep)
{
    if (!ep) {
        return std::string();
    }
    try {
        std::rethrow_exception(ep);
    } catch (const winrt::hresult_error& e) {
        return "hresult_error:" + winrt::to_string(e.message());
    } catch (const std::exception& e) {
        return std::string("exception:") + e.what();
    } catch (...) {
        return "未知异常";
    }
}

// 一次失败:**响亮**(计数 + 原因 + error 日志)。
inline void recordDialogFailure(const ContentDialog& dlg, const std::string& reason)
{
    auto& d = dialogDiagnostics();
    d.failures.fetch_add(1);
    std::string text = reason;
    const std::wstring title = dialogTitleOf(dlg);
    if (!title.empty()) {
        text += " (标题:" + winrt::to_string(winrt::hstring(title)) + ")";
    }
    {
        std::lock_guard<std::mutex> g(d.m);
        d.lastFailure = text;
    }
    try {
        ccgsl::CCGSLLogger::instance().error(
            "ContentDialog show failed (dialog dropped): " + text);
    } catch (...) {
    }
    // ★ 无条件落盘:开发模式关掉时 CCGSLLogger 一个字节都不写,而"这一次弹窗没
    //   出现"必须留下可查的证据 —— 用本仓既有的 ui-errors.log 通道
    //   (ui/ActionGuard.cpp 的 recordUiFailure;它的注释原话:"不受「开发模式」开关影响")。
    try {
        ccgsl::ui::recordUiFailure("ContentDialog show failed (dialog dropped): " + text);
    } catch (...) {
    }
}

// 给"关闭"让路:把下一个对话框的打开动作**排到 UI 队列尾**再执行。
// 为什么不让 ShowAsync 的续体立刻再 ShowAsync:那一刻弹窗还在拆,平台会拒;
// 这也是本仓既有手写做法(ServerManagerPage::ConfirmDelete / ShowBackupPreflight
// 都在"关闭之后"再开下一个)。这里把它统一收进队列实现。
inline bool postToUiQueue(winrt::Microsoft::UI::Dispatching::DispatcherQueueHandler handler)
{
    try {
        const auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
        if (dq && dq.TryEnqueue(handler)) {
            return true;
        }
    } catch (...) {
    }
    return false;
}

struct DialogQueue;

struct DialogQueueHub {
    std::mutex m;
    std::map<void*, std::shared_ptr<DialogQueue>> perRoot;
};

inline DialogQueueHub& dialogQueueHub()
{
    static DialogQueueHub h;
    return h;
}

// 一个 XamlRoot 一个队列;队列持着 root,避免"根已撕之后 key 被复用"。
// 队列里的一项:要显示的对话框 + (可选)点了哪个按钮的回执。
//   需要知道结果的调用方给 done(它会在 **UI 线程**上被叫,并在叫完之后才轮到下一个);
//   不需要结果的(只弹一句告示)留空 —— 那 50 多处调用点一行都不用改。
struct QueuedDialog {
    ContentDialog dialog{ nullptr };
    std::function<void(ContentDialogResult, std::exception_ptr)> done;
};

struct DialogQueue : std::enable_shared_from_this<DialogQueue> {
    winrt::Microsoft::UI::Xaml::XamlRoot root{ nullptr };
    DialogQueueBook book;
    std::mutex m;
    std::deque<QueuedDialog> waiting;

    void push(QueuedDialog item);
    void showNext();                              // 开队列里的下一个(有就让一个协程去开)
    winrt::fire_and_forget showOne(QueuedDialog item);
};

inline winrt::Microsoft::UI::Xaml::XamlRoot dialogRootOf(const ContentDialog& dlg)
{
    try {
        if (const auto r = dlg.XamlRoot()) {
            return r;
        }
    } catch (...) {
    }
    try {
        if (const auto fe = dlg.Content().try_as<winrt::Microsoft::UI::Xaml::FrameworkElement>()) {
            if (const auto r = fe.XamlRoot()) {
                return r;
            }
        }
    } catch (...) {
    }
    return nullptr;
}

inline void* dialogRootKey(const winrt::Microsoft::UI::Xaml::XamlRoot& root)
{
    if (!root) {
        return nullptr;
    }
    try {
        return reinterpret_cast<void*>(winrt::get_abi(root));
    } catch (...) {
        return nullptr;
    }
}

inline std::shared_ptr<DialogQueue> dialogQueueFor(
    const winrt::Microsoft::UI::Xaml::XamlRoot& root)
{
    void* key = dialogRootKey(root);
    auto& hub = dialogQueueHub();
    std::lock_guard<std::mutex> g(hub.m);
    const auto it = hub.perRoot.find(key);
    if (it != hub.perRoot.end()) {
        return it->second;
    }
    auto q = std::make_shared<DialogQueue>();
    q->root = root;
    hub.perRoot.emplace(key, q);
    return q;
}

inline void forgetDialogQueue(void* key)
{
    auto& hub = dialogQueueHub();
    std::lock_guard<std::mutex> g(hub.m);
    hub.perRoot.erase(key);
}

inline void DialogQueue::push(QueuedDialog item)
{
    bool immediate = false;
    {
        std::lock_guard<std::mutex> g(m);
        immediate = book.request();
        waiting.push_back(std::move(item));
        if (!immediate) {
            dialogDiagnostics().queued.fetch_add(1);
        }
    }
    if (immediate) {
        showNext(); // 第一个:立刻开(与老的"直接 ShowAsync"同一条时序)
    }
}

inline void DialogQueue::showNext()
{
    QueuedDialog item;
    {
        std::lock_guard<std::mutex> g(m);
        if (waiting.empty()) {
            if (book.outstanding() != 0) {
                // 只该在簿记与队列不一致时发生(内部错误):**响亮**记一笔,不静默。
                book.noteDropped();
                recordDialogFailure(ContentDialog{ nullptr },
                                    "队列与簿记不一致:有请求没有对应的对话框");
            }
            book.release(); // 收工(inFlight = false)
            return;
        }
        item = std::move(waiting.front());
        waiting.pop_front();
    }
    if (!item.dialog) {
        return;
    }
    showOne(std::move(item)); // 独立协程:显示 → 让出 → 再开下一个
}

inline winrt::fire_and_forget DialogQueue::showOne(QueuedDialog item)
{
    // 强引用自己:协程活得比调用点长(队列由 hub 的 map 持有;跑空之后条目会被摘掉)。
    auto self = shared_from_this();
    ContentDialog dlg = item.dialog;
    ContentDialogResult result{ ContentDialogResult::None };
    std::exception_ptr failure;
    try {
        result = co_await dlg.ShowAsync();
        book.noteShown();
        dialogDiagnostics().shown.fetch_add(1);
    } catch (...) {
        book.noteFailed();
        failure = std::current_exception();
        recordDialogFailure(dlg, describeDialogException(failure));
    }
    // 结果回执:在 **UI 线程**上叫,而且要在放行下一个之前(调用方可能拿结果继续开下一个)。
    if (item.done) {
        try {
            item.done(result, failure);
        } catch (...) {
        }
    }
    {
        std::lock_guard<std::mutex> g(m);
        if (!book.release()) {
            // 队列空了:把这条 key 摘掉(下一次请求会新建一条干净队列)。
            forgetDialogQueue(dialogRootKey(root));
            co_return;
        }
    }
    // ★ 还有下一个:排到 UI 队列尾再开(给"关闭"让路),一个都不许丢。
    auto strong = shared_from_this();
    if (!postToUiQueue([strong]() { strong->showNext(); })) {
        showNext(); // 拿不到队列(理论上不该发生)也不丢:直接接着开。
    }
}

// 需要知道"点了哪个按钮"时的等待器:与 showDialogTotal 走同一条队列(同一份串行化),
// 差别只是把结果交回调用方(旧的 5 处 `co_await dlg.ShowAsync()` 正是这么用的)。
struct DialogAwaiterState {
    ContentDialogResult result{ ContentDialogResult::None };
    std::exception_ptr error;
    std::coroutine_handle<> continuation{};
};

struct DialogResultAwaitable {
    ContentDialog dialog{ nullptr };
    std::shared_ptr<DialogAwaiterState> state;

    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) const
    {
        if (!state) {
            h.resume();
            return;
        }
        state->continuation = h;
        const auto st = state;
        try {
            const auto q = dialogQueueFor(dialogRootOf(dialog));
            q->push(QueuedDialog{ dialog,
                                  [st](ContentDialogResult r, std::exception_ptr ep) {
                                      st->result = r;
                                      st->error = ep;
                                      if (st->continuation) {
                                          st->continuation.resume();
                                      }
                                  } });
        } catch (...) {
            // 入队都失败:立即恢复调用方(异常从 await_resume 抛出去,与旧写法一致)。
            state->error = std::current_exception();
            h.resume();
        }
    }
    ContentDialogResult await_resume() const
    {
        if (state && state->error) {
            std::rethrow_exception(state->error);
        }
        return state ? state->result : ContentDialogResult::None;
    }
};

} // namespace detail

// Show one dialog, never silently: 同一个 XamlRoot 上排队串行;失败记数 + 记原因 + 日志。
inline winrt::fire_and_forget showDialogTotal(
    winrt::Microsoft::UI::Xaml::Controls::ContentDialog dialog)
{
    try {
        const auto root = detail::dialogRootOf(dialog);
        const auto q = detail::dialogQueueFor(root);
        q->push(detail::QueuedDialog{ std::move(dialog), nullptr });
    } catch (...) {
        // 连入队都失败(理论上不该发生):仍然**响亮**。
        detail::recordDialogFailure(dialog, "入队失败");
    }
    co_return;
}

// 需要"点了哪个按钮":同样的队列(同样的串行化),额外把 ContentDialogResult 交回来。
// 失败时**照旧抛**(与旧的 `co_await dlg.ShowAsync()` 语义一致:调用方的 catch 仍然管用),
// 而且失败已经被队列记进诊断面了 —— 不会静默。
inline detail::DialogResultAwaitable showDialogQueued(
    winrt::Microsoft::UI::Xaml::Controls::ContentDialog dialog)
{
    return detail::DialogResultAwaitable{ std::move(dialog),
                                          std::make_shared<detail::DialogAwaiterState>() };
}

} // namespace ccgsl::ui
