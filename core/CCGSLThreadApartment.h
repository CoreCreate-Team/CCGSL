/*
 * CCGSL - CoreCreateGameServerLauncher
 * 自定义工作线程的公寓(apartment)声明 —— **唯一写法**。
 *
 * 为什么不是裸 `winrt::init_apartment`:线程若**已经有**公寓,CoInitializeEx 返回
 * RPC_E_CHANGED_MODE(0x80010106),C++/WinRT 把它当异常抛出来 —— 而对调用方而言
 * 这**不是**故障:线程本来就有可用公寓,沿用现状继续即可。裸写法在"线程已有公寓"
 * 那条路上会把异常一路掀到调用者(实测:`--mcp-stdio` 从上线起零输出,OnLaunched
 * 报 CRITICAL 0x80010106);在新 std::thread 那条路上虽然不炸,但只要哪天调用点被
 * 挪到已有公寓的线程(线程池回调 / UI 回调 / 复用线程),同一个坑会原样重现。
 *
 * 本实现与 core/CCGSLMcpServerTransports.cpp 的
 * `mcpdetail::ensureMultiThreadedApartment()` 是**同一套写法**(同一语义、同一
 * "只 warn 一次"抑制)。新线程代码一律走这里,不要再各写一份裸 init_apartment。
 *
 * 用法:线程函数体第一行 `ccgsl::ensureThreadApartment();`(返回值只在"是否需要
 * 知道本次是否新开了公寓"时才有意义,绝大多数调用点忽略即可)。**在 worker 入口
 * 处调用要放进既有的 try 里**:非 RPC_E_CHANGED_MODE 的失败会原样抛出(与 MCP
 * 那份一致),不容许它掀出线程函数 —— 那等于 std::terminate。
 *
 * 影响面提醒:ui/AppBus.cpp 的 runWorker 是所有 UI 后台任务的入口(云存档页 8 处
 * worker 全走它)。在这一层声明公寓,等于把"无公寓线程 + WinRT"这条隐患一次性收敛
 * 成确定行为。
 *
 * **说清楚"不声明会怎样"(复核 G-2;以第 10 次构建的实测为准,别把话说大)**:实测
 * (`--dev-cloudupload` 的 G-2 探针)在本进程里新线程**第一条语句**时就已经在 MTA 里 ——
 * `CoGetApartmentType` ⇒ hr=0x00000000、type=1(APTTYPE_MTA)、qualifier=1
 * (APTTYPEQUALIFIER_IMPLICIT_MTA);裸 `CreateThread` 线程同样如此。所以
 * "新线程 + WinRT 一定以某 HRESULT 失败"这个说法**不成立**(隐式 MTA 是运行时给的,
 * 属**实现细节、不是契约**)。本调用因此**不宣称"修了某个错误"**,它的价值是**确定化**:
 * 不依赖运行时是否/何时给隐式 MTA,worker 行为一致,并与调度线程、MCP 同一套写法。
 *
 * 另有一条与公寓无关的边界(不要张冠李戴):UI 线在**老 exe** 上用慢上游复现过
 * `E_ILLEGAL_DELEGATE_ASSIGNMENT`("某个委派在分配时未获得许可"),而那枚 exe 的调度
 * 线程**已经**显式 init_apartment ⇒ 那个错误的成因**不是**"缺公寓",至今未定。
 */
#pragma once

#include <atomic>

#include <winerror.h> // RPC_E_CHANGED_MODE(不依赖调用方的 pch 顺序)

#include <winrt/base.h>

#include "CCGSLLogger.h"

namespace ccgsl {

// 尽力把当前线程加入多线程公寓(MTA)。
// 返回 true = 本次协商成功;false = 线程本来就有公寓(非 MTA,沿用现状)。
// 非 RPC_E_CHANGED_MODE 的失败原样抛出(见文件头)。
inline bool ensureThreadApartment()
{
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        return true;
    } catch (const winrt::hresult_error& e) {
        if (e.code() != RPC_E_CHANGED_MODE) {
            throw;
        }
        // 只提示一次:worker 每次任务都会走到这里,逐次打日志会刷屏。
        static std::atomic<bool> warned{ false };
        if (!warned.exchange(true)) {
            CCGSLLogger::instance().warning("apartment: 线程已有公寓(非 MTA),沿用现状");
        }
        return false;
    }
}

} // namespace ccgsl
