/*
 * CCGSL - CoreCreateGameServerLauncher
 * 解码落地排队的运行时统计(纯计数,不依赖 WinRT)。
 *
 * 为什么单独一个头:AppInit 的 `[exit]` 标记行要用它,而排队实现体
 * (ui/CardUtilsIcons.h)依赖 XAML 头与全局 using,不适合被 AppInit 包含。
 * 计数在这里、队列在那边,靠 statsNote* 这几个小助手同步(入队/出队/进等待/出等待)。
 *
 * 用途(验收判据,不是装饰):
 *   - 压力实验的"操作检验":每轮 trace 的 `[exit]` 行要能对上
 *     queued / waited / promoted / started / dropped 的条数(见台账 w48);
 *   - 内存上界:currentBytes 是"待办+等待"持有的图片字节,峰值应远低于
 *     ui/CardUtilsDecodePolicy.h 的 maxBytes;
 *   - 回归:`droppedNoRoom` 在正常浏览里应该很小(容量抬高后只在极端突发才触边)。
 */
#pragma once

#include <cstddef>
#include <string>

namespace ccgsl {
namespace ui {

struct DecodeQueueStats
{
    unsigned long long queued = 0;         // 进待办的条数
    unsigned long long waited = 0;         // 待办满 → 进"有界等待"的条数
    unsigned long long promoted = 0;       // 等待暂存搬进待办的条数
    unsigned long long started = 0;        // 从队列里放行落地的条数
    unsigned long long droppedExpired = 0; // 等待超时被放弃的条数
    unsigned long long droppedNoRoom = 0;  // 两级都满 / 超字节预算被放弃的条数
    unsigned long long landedOverCap = 0;  // **不变量报警**:落地时槽位并不空闲(必须恒为 0)
    std::size_t currentQueued = 0;
    std::size_t currentWaiting = 0;
    std::size_t currentBytes = 0;
    std::size_t peakQueued = 0;
    std::size_t peakWaiting = 0;
    std::size_t peakBytes = 0;
};

inline DecodeQueueStats& decodeQueueStats()
{
    static DecodeQueueStats s;
    return s;
}

inline void statsNoteQueued(std::size_t bytes)
{
    auto& s = decodeQueueStats();
    ++s.queued;
    ++s.currentQueued;
    s.currentBytes += bytes;
    if (s.currentQueued > s.peakQueued) {
        s.peakQueued = s.currentQueued;
    }
    if (s.currentBytes > s.peakBytes) {
        s.peakBytes = s.currentBytes;
    }
}

inline void statsNoteDequeued(std::size_t bytes)
{
    auto& s = decodeQueueStats();
    if (s.currentQueued > 0) {
        --s.currentQueued;
    }
    s.currentBytes -= (bytes <= s.currentBytes ? bytes : s.currentBytes);
}

inline void statsNoteWaiting(std::size_t bytes)
{
    auto& s = decodeQueueStats();
    ++s.waited;
    ++s.currentWaiting;
    s.currentBytes += bytes;
    if (s.currentWaiting > s.peakWaiting) {
        s.peakWaiting = s.currentWaiting;
    }
    if (s.currentBytes > s.peakBytes) {
        s.peakBytes = s.currentBytes;
    }
}

inline void statsNoteUnwaiting(std::size_t bytes)
{
    auto& s = decodeQueueStats();
    if (s.currentWaiting > 0) {
        --s.currentWaiting;
    }
    s.currentBytes -= (bytes <= s.currentBytes ? bytes : s.currentBytes);
}

// `[exit]` 标记行/自测用的一行文本。
inline std::string decodeQueueStatsText()
{
    const auto& s = decodeQueueStats();
    return "gate=queue q=" + std::to_string(s.queued)
           + " wait=" + std::to_string(s.waited)
           + " promoted=" + std::to_string(s.promoted)
           + " started=" + std::to_string(s.started)
           + " drop_expired=" + std::to_string(s.droppedExpired)
           + " drop_noroom=" + std::to_string(s.droppedNoRoom)
           + " over_cap=" + std::to_string(s.landedOverCap)
           + " peak_q=" + std::to_string(s.peakQueued)
           + " peak_wait=" + std::to_string(s.peakWaiting)
           + " peak_bytes=" + std::to_string(s.peakBytes)
           + " pend=" + std::to_string(s.currentQueued)
           + " waitq=" + std::to_string(s.currentWaiting)
           + " bytes=" + std::to_string(s.currentBytes);
}

} // namespace ui
} // namespace ccgsl
