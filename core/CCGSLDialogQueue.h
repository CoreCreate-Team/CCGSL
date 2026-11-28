/*
 * CCGSL - CoreCreateGameServerLauncher
 * 对话框串行化的**簿记**(纯逻辑,不碰 winrt / 不碰界面)。
 *
 * 为什么需要它:WinUI 的一条硬事实 —— **同一个 XamlRoot 上同时只允许一个
 * ContentDialog**。第二次 ShowAsync 会被平台拒绝,而 ui/DialogUtils.h 原来的
 * showDialogTotal 把失败**全吞了**(注释原文:"dialog simply does not appear"),
 * 于是"后一个对话框静默消失"在真机上的观感就是"点了没反应"。
 * run11 打到的正是这一条:恢复完成回调里连续开了「恢复完成」与「缺核心游戏文件」
 * 两个对话框 ⇒ 承载"交给服务器安装/修复流程补齐"入口的那一个**从未出现**
 * (全仓唯一调用点 ⇒ 缺核心文件时该入口必然不可达)。
 *
 * 结论:不许再把"能不能开"交给平台去拒绝。**入队 + 前一个关闭后再开下一个**,
 * 并且把"请求了几次 / 真的开了几次 / 有没有被丢弃"记成可观测的数。
 *
 * 本头只放**判定**:入队时"现在轮到谁",出队时"还有没有下一个"。真正的
 * co_await ShowAsync 在 ui/DialogUtils.h 里(界面层只负责照着这个判定开)。
 */
#pragma once

namespace ccgsl::ui {

struct DialogQueueBook {
    bool inFlight = false;      // 此刻是否已经有一个对话框在屏上
    int waiting = 0;            // 排队等着开的个数(不含在屏的那个)

    // 诊断面(可观测/可判据):请求、真的开出来、开失败、被丢弃。
    long long requested = 0;
    long long shown = 0;
    long long failed = 0;
    long long dropped = 0;

    // 入队一次请求。返回 true ⇒ **现在由你开**(队列里没有别人);false ⇒ 已排队,
    // 调用方必须把它留着,等前一个关闭后再开 —— 丢掉它就是本缺陷本身。
    bool request()
    {
        ++requested;
        if (inFlight) {
            ++waiting;
            return false;
        }
        inFlight = true;
        return true;
    }

    // 当前这一个已经开完(显示成功、或显示失败都算"让出")。
    // 返回 true ⇒ **还有下一个要开**(必须开出来,不许丢);false ⇒ 队列空了,收工。
    bool release()
    {
        if (waiting > 0) {
            --waiting;
            return true;
        }
        inFlight = false;
        return false;
    }

    void noteShown() { ++shown; }        // ShowAsync 正常走完(对话框真的出现过)
    void noteFailed() { ++failed; }      // ShowAsync 抛了(被拒绝/根已撕)
    void noteDropped() { ++dropped; }    // 请求**没走到** ShowAsync(只该由缺陷造成)

    // 队列里的请求个数(在屏的那个算 1)。pump 用它跟自己的 deque 对齐。
    int outstanding() const { return (inFlight ? 1 : 0) + waiting; }

    // 不变量:每一次请求要么已经开过/开失败、要么还在队列里、要么被丢弃。
    bool consistent() const { return requested == shown + failed + outstanding() + dropped; }
};

} // namespace ccgsl::ui
