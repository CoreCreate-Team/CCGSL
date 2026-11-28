#include "pch.h"
#include "ActionGuard.h"

#include "core/CCGSLCommon.h"
#include "core/CCGSLLogger.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <exception>
#include <mutex>

namespace ccgsl::ui {

namespace {

// UI 失败处理状态(F-627):原来锁与出口是两个各自独立的函数局部 static
// (sinkMutex() / sinkRef()),而"首个失败落盘"的标志又是一处独立的函数局部
// static —— 锁和它保护的数据分开写,谁都能只抓其中一个,也看不出它们同属一个
// 状态机。收敛成一个具名状态:锁与被保护的数据放在一起,字段各自写明读写点。
// 写点:setUiFailureSink(主窗口注册期);读点:notifyUiFailure(任意失败路径)。
struct UiFailureState
{
    std::mutex mutex;
    UiFailureSink sink;
    // 只落盘第一条失败(避免重复刷屏);读写在 runUiAction 的 catch 里。
    std::atomic<bool> firstErrorWritten{ false };
};

UiFailureState& failureSinkState()
{
    // 函数局部 static:注册可能早于、也可能晚于第一次失败通知,首次访问即构造。
    static UiFailureState state;
    return state;
}

// stderr 兜底:开发模式关闭(不写日志文件)时,进程被终结前至少留痕。
void rawStderr(const std::string& line)
{
    std::fputs(line.c_str(), stderr);
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

// 严重错误落盘(不受开发模式开关影响):崩溃前的最后一行证据。
void appendErrorFile(const std::string& line)
{
    FILE* f = nullptr;
    if (fopen_s(&f, "CCGSL\\Logs\\ui-errors.log", "a") == 0 && f) {
        std::fputs(line.c_str(), f);
        std::fputc('\n', f);
        std::fclose(f);
    }
}

} // namespace

void recordUiFailure(std::string const& report)
{
    appendErrorFile(report);
}

void setUiFailureSink(UiFailureSink sink)
{
    auto& state = failureSinkState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.sink = std::move(sink);
}

void notifyUiFailure(std::wstring const& message)
{
    UiFailureSink sink;
    {
        auto& state = failureSinkState();
        std::lock_guard<std::mutex> lock(state.mutex);
        sink = state.sink;
    }
    if (sink) {
        // 出口本身(InfoBar/状态文本)也可能失败,一并隔离。
        try {
            sink(message);
        } catch (...) {
        }
    }
}

std::wstring describeCurrentException()
{
    try {
        throw;
    } catch (winrt::hresult_error const& e) {
        std::wstring msg = std::wstring(L"HRESULT 0x")
                         + ccgsl::hresultHexW(static_cast<unsigned>(e.code()));
        const std::wstring detail = std::wstring(e.message().c_str());
        if (!detail.empty()) {
            msg += L": " + detail;
        }
        return msg;
    } catch (std::exception const& e) {
        return std::wstring(L"异常 ") + ccgsl::utf8ToWide(e.what());
    } catch (...) {
        return std::wstring(L"未知异常");
    }
}

bool runUiAction(std::string const& page, std::string const& action,
                 std::function<void()> const& body,
                 std::function<void(std::wstring const&)> const& onFailure)
{
    if (!body) {
        return true;
    }
    try {
        body();
        return true;
    } catch (...) {
        const std::wstring reason = describeCurrentException();
        std::string report = "ui-error: page=" + page + " action=" + action
                             + " reason=" + ccgsl::wideToUtf8(reason);
        CCGSL_LOG_ERROR(report);
        rawStderr(report);
        // 同一原因重复刷屏无意义:首个失败落盘,后续只记日志。
        // (F-627:这个"只落盘一次"的进程级标志原先也是函数局部 static,一并归位。)
        if (!failureSinkState().firstErrorWritten.exchange(true)) {
            recordUiFailure(report);
        }
        const std::wstring shown = L"操作失败(" + ccgsl::utf8ToWide(page) + L"): " + reason;
        if (onFailure) {
            try {
                onFailure(shown);
            } catch (...) {
            }
        } else {
            notifyUiFailure(shown);
        }
        return false;
    }
}

} // namespace ccgsl::ui
