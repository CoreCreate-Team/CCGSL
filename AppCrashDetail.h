#pragma once

// App 崩溃处理细节(错误弹窗/过滤器/VEH 捕获)——声明。
// 实现位于 AppCrashDetail.cpp(单一 TU,崩溃状态全局唯一,避免
// 共享头文件把 g_crashDialogShown/过滤器链复制成多份)。
// 仅在 pch.h 与所需头、全局 using 之后包含。

#include <cstddef>
#include <string>

const wchar_t* friendlyExceptionName(unsigned long code);
bool isInterestingCrashCode(unsigned long code);
bool isFatalFaultCode(unsigned long code);

// MCP stdio 是唯一不建窗口的命令行模式。
bool isHeadlessArg(const std::wstring& arg);

// 按完整参数精确识别 MCP stdio；exe 路径和无关参数不能命中。
bool isHeadlessCommandLine(const wchar_t* cmdline);

// MCP stdio 出错时不能显示模态弹窗阻塞协议响应。
bool isHeadlessMode();

// 崩溃前弹窗:任意崩溃路径只弹一次;点击确定后进程退出。
// detail 可携带具体错误文本(如 XAML 异常消息)。
struct CrashDialogInfo {
    const wchar_t* kind;
    unsigned long code;
    const void* addr;
    const wchar_t* detail;
    void* const* frames;
    size_t frameCount;
};

void showCrashDialog(const CrashDialogInfo& info);

// 写崩溃日志(调用栈)+ minidump;开发模式关闭时不落盘。
void writeCrashArtifacts(unsigned long code, EXCEPTION_POINTERS* ep,
                         void** frames, USHORT count);

// 未处理异常过滤器:写崩溃日志(开发模式)+ 崩溃前错误弹窗。
// WinUI/XAML 在窗口创建期间会用自带过滤器覆盖 SetUnhandledExceptionFilter,
// 因此除启动早期安装外,还必须在 OnLaunched 末尾(窗口就绪后)重新断言。
LONG WINAPI crashFilter(EXCEPTION_POINTERS* ep);

void installCrashFilter();
