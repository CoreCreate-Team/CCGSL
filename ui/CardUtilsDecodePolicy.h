/*
 * CCGSL - CoreCreateGameServerLauncher
 * 解码落地队列的**准入/推进策略**(纯数值判定,不依赖 WinRT/XAML)。
 *
 * 为什么单独一层:这段规则决定"什么时候把一张图交给 XAML 落地",而实测
 * (w41–w44)表明崩点就在"同一时刻有第二个 SetSourceAsync 进去"这条路径上。
 * 策略抽成纯函数后,可以用**模拟序列**在任意平台回归(见验收记录:
 * 突发 300 / 排空顺序 / 过期放弃 / 字节预算 / 反旁路不变量 + 负数对照),
 * 而 XAML 那侧只剩"入队/出队/落地"三件薄事。
 *
 * 与改前的关系(2026-09-20 用户定方向:抬高队列上限 + 有界等待):
 *   改前:队列满(kMaxPendingDecodes=64)时,代码打一行 "decode dropped",然后
 *         **仍然落地** —— 这次落地跳过并发闸门(旁路)。闸门时代 18/18 个闪退现场
 *         的肇事落地都是这一支(w42 §①-c、w43 §④、w44 §③)。
 *   改后:① 上限抬高(64 → 256),常见整页突发不再触边;
 *         ② 到边之后**不再旁路**,而是进"有界等待"暂存排队等槽位;
 *         ③ 任何一次解码排队**超过 maxWaitMs 就放弃**(有界),或撞上字节预算
 *            硬上限时放弃 —— 两者都走 finishBitmapDecode(ok=false),照常收尾/推队列;
 *         ④ 不变量:**只有 inFlight < maxConcurrent 时才可能 StartNow**
 *            (改前的旁路正是唯一违反它的路径,现在这条路径不存在了)。
 *
 * 数字依据(trace-w43off11.log 实测 1713 次解码):图片字节
 * min 504 / p50 10 375 / p90 34 810 / 最大 437 508,均值 16 812 ⇒
 * 256 条待办 ≈ 4.3 MB(典型)/ ≈ 112 MB(全是最大图这种极端);
 * 所以除了条数上限,再加一条 64 MB 的字节硬闸门。
 */
#pragma once

#include <cstddef>

namespace ccgsl {
namespace decodepolicy {

struct Limits
{
    std::size_t maxConcurrent = 1;              // 并发闸门(一次只放行一个落地)
    std::size_t maxQueued = 256;                // 待办上限(改前 64)
    std::size_t maxWaiting = 256;               // 待办满时的"有界等待"暂存上限
    std::size_t maxBytes = 64u * 1024 * 1024;   // 待办 + 等待 的图片字节硬上限
    long long maxWaitMs = 3000;                 // 任何一次解码的排队等待上限
};

// 单一来源的数字:UI 侧与自测都读它,避免两处各写一套。
inline constexpr Limits kDefaultLimits{};

enum class Action
{
    None,          // 无事可做(排队为空 / 槽位被占)
    StartNow,      // 立即落地(仅当 inFlight < maxConcurrent)
    Queue,         // 入待办队列
    Wait,          // 待办已满 ⇒ 进有界等待暂存
    Promote,       // 待办腾出位置 ⇒ 把等待暂存最老的搬进待办
    DropExpired,   // 队首等待已超上限 ⇒ 放弃这一次(不落地)
    DropNoRoom,    // 两级都满 / 超字节预算 ⇒ 放弃这一次(不落地)
};

// 判定所需的全部输入(纯数值)。
struct State
{
    std::size_t inFlight = 0;         // 真正在飞的条数(已排除停滞,见 effectiveInFlightSize)
    std::size_t queued = 0;           // 待办队列长度
    std::size_t waiting = 0;          // 有界等待暂存长度
    std::size_t bytes = 0;            // 两级合计的图片字节
    std::size_t incomingBytes = 0;    // 本次到达的图片字节(推进时为 0)
    long long headWaitMs = -1;        // 队首已等待毫秒(无队首 = -1)
};

// 一次到达(StoreAsync 回来时)该怎么处理。
//
// 顺序语义:FIFO —— 只要待办里还有人在等,新来的**不插队**(Queue/Wait),
// 即使此刻槽位是空的;空闲且没人排队才 StartNow。
inline Action decideAdmit(const Limits& lim, const State& st)
{
    if (st.queued == 0 && st.inFlight < lim.maxConcurrent) {
        return Action::StartNow;
    }
    if (st.bytes + st.incomingBytes <= lim.maxBytes) {
        if (st.queued < lim.maxQueued) {
            return Action::Queue;
        }
        if (st.waiting < lim.maxWaiting) {
            return Action::Wait;
        }
    }
    return Action::DropNoRoom;
}

// 推进(每次落地终结、或新解码发起时的"顺手推一格")该怎么处理。
inline Action decidePump(const Limits& lim, const State& st)
{
    if (st.queued > 0 && st.headWaitMs >= lim.maxWaitMs) {
        return Action::DropExpired;
    }
    if (st.queued < lim.maxQueued && st.waiting > 0) {
        return Action::Promote;
    }
    if (st.queued == 0) {
        return Action::None;
    }
    if (st.inFlight >= lim.maxConcurrent) {
        return Action::None; // 额度还没回来,等下一次终结事件再推
    }
    return Action::StartNow;
}

// 不变量:只有它成立时,"落地"才被允许 —— 改前那条旁路是唯一违反它的路径。
inline bool actionLands(Action a)
{
    return a == Action::StartNow;
}

inline bool landsOnlyWhenSlotFree(const Limits& lim, const State& st, Action a)
{
    return !actionLands(a) || st.inFlight < lim.maxConcurrent;
}

} // namespace decodepolicy
} // namespace ccgsl
