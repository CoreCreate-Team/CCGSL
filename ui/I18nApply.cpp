#include "pch.h"
#include "ui/I18nApply.h"

// 语言应用(F-627):本文件只承载"进程状态"这一件事 —— 延迟重扫定时器的
// 强引用容器。语言的遍历/替换逻辑仍然是 I18nApply.h 里的 inline 函数
// (每个调用方都要内联展开,且没有自己的状态)。

namespace ccgsl::ui {

std::vector<winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer>&
pendingLangTimers()
{
    // 进程级单例:定时器在被回调停掉之前必须一直活着 —— DispatcherQueue
    // 只持弱引用,没人强引用它就不会触发(reapplyLanguageLater 的整段设计
    // 就靠这个容器)。
    static std::vector<winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer> timers;
    return timers;
}

} // namespace ccgsl::ui
