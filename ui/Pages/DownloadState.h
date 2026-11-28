#pragma once
/*
 * CCGSL - CoreCreateGameServerLauncher
 * 下载队列条目状态(F-452 单一来源)。
 *
 * 改前:`DownloadPage.xaml.h` 的 QueueItem::state 是一个 std::string,
 * 值域只写在注释里(`// waiting / downloading / finished / error / canceled`),
 * 全页 20 余处用裸字面量比较与赋值,并且:
 *   1) 拼错不会有任何编译或运行期提示(改显示文案时静默漏判);
 *   2) 同一函数里两套拼写并存 —— `DownloadPage.xaml.cpp` 用
 *      `error == "cancelled"`(英式,来自下载任务回调)判取消,落库却写
 *      `"canceled"`(美式,终止态判定 `isTerminalDownloadState` 认的是这个)。
 *
 * 现在:状态是 `enum class DownloadState`,比较/赋值全部走枚举;两套拼写各自
 * 只剩一个来源 —— 回调文案 = `ccgsl::kDownloadCancelledError`(生产者
 * `core/CCGSLDownloadTask.h`),取消态的对外键 = 本头的 `downloadStateKey()`。
 * 「error 文案 → 取消还是失败」的换算只有 `downloadStateForFailure()` 一处。
 *
 * 两个刻意的约束(不要顺手"改好"):
 *   1) `downloadStateKey()` 返回的是**历史字面量本身**,因为队列行的状态文本
 *      就是它(`DownloadPageQueue.cpp` 的 `status = utf8ToWide(downloadStateKey(...))`,
 *      界面历史上显示的就是 "waiting"/"finished"/"canceled" 这些英文小写词)。
 *      想改成中文是可见行为变更,不在 F-452 范围内。
 *   2) 取消态对外键是美式 "canceled"、回调文案是英式 "cancelled" —— 这是
 *      改动前的既有事实,本次**没有**统一拼写(统一任一方向都会改变落库/比对
 *      字符串),只把两处各自收敛成一个来源。
 */
#include <string>

#include "core/CCGSLDownloadTask.h" // kDownloadCancelledError(取消文案的唯一来源)

namespace ccgsl::ui {

// 队列条目生命周期。取值顺序 = 历史字符串顺序(便于人肉对照)。
enum class DownloadState {
    Waiting,     // "waiting"
    Downloading, // "downloading"
    Finished,    // "finished"
    Error,       // "error"
    Canceled,    // "canceled"
};

// 枚举 → 历史字面量(队列行状态文本、日志、落库字符串的唯一来源)。
inline const char* downloadStateKey(DownloadState state)
{
    switch (state) {
    case DownloadState::Waiting:
        return "waiting";
    case DownloadState::Downloading:
        return "downloading";
    case DownloadState::Finished:
        return "finished";
    case DownloadState::Error:
        return "error";
    case DownloadState::Canceled:
        return "canceled";
    }
    return "waiting"; // 不可达(枚举已穷举);给编译器一个返回路径
}

// 终止态:完成 / 失败 / 已取消。
// F-469 把这三处字面量收敛成了一个函数,但它当时仍在 `ui/Pages/PageHelpers.h`
// 里收 std::string;F-452 起它只认枚举(PageHelpers.h 的定义已删除)。
inline bool isTerminalDownloadState(DownloadState state)
{
    return state == DownloadState::Finished || state == DownloadState::Error
        || state == DownloadState::Canceled;
}

// 下载失败回调 → 队列状态。**唯一一处**"error 文案 → 取消/失败"的换算,
// 取代改前 `DownloadPage.xaml.cpp` 里紧挨着 `state = "canceled"` 的
// `error == "cancelled"` 裸比较。
inline DownloadState downloadStateForFailure(const std::string& error)
{
    return error == ccgsl::kDownloadCancelledError ? DownloadState::Canceled
                                                   : DownloadState::Error;
}

} // namespace ccgsl::ui
