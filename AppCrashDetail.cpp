#include "pch.h"
#include "AppCrashDetail.h"

#include "core/CCGSLCommon.h"
#include "core/CCGSLCrashReporter.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLProbe.h"
#include "core/CCGSLSystemInfo.h"

#include <atomic>
#include <cstdarg>
#include <dbghelp.h>
#include <shellapi.h>   // CommandLineToArgvW(F-2:无头判定改成按 argv 精确匹配)
#include <filesystem>
#include <fstream>

namespace {

std::atomic<bool> g_crashDialogShown{ false };

// 我们安装过滤器之前已存在的过滤器(链式调用用)。
LONG(WINAPI* s_prevCrashFilter)(EXCEPTION_POINTERS*) = nullptr;

// 异常码分类表(单一事实来源):名称、是否记录(VEH interesting)、是否
// 硬故障(弹错误弹窗)。VEH 与 friendlyExceptionName 共用此表,
// 新增异常码只改这一处。
struct CrashCodeInfo {
    unsigned long code;
    const wchar_t* name;
    bool interesting;
    bool fatal;
};

constexpr CrashCodeInfo kCrashCodes[] = {
    {0xE06D7363, L"C++ 异常", true, false},
    {0x8001010D, L"RPC 调用失败(COM 上下文错误)", true, false},
    {0xC0000005, L"访问冲突", true, true},
    {0xC00000FD, L"栈溢出", true, true},
    {0xC0000409, L"快速失败(fail-fast)", true, true},
    {0xC000027B, L"未处理异常(界面回调异常被终止)", true, true},
    {0x80000003, L"断点", true, false},
    {0xC0000374, L"堆损坏", true, true},
    {0xC0000094, L"整数除零", true, true},
    {0x80004005, L"一般性失败(E_FAIL)", true, false},
    {0xC0000096, L"特权指令", false, true},
    {0xC0000135, L"找不到 DLL", false, false},
};

const CrashCodeInfo* crashCodeInfo(unsigned long code)
{
    for (const auto& e : kCrashCodes) {
        if (e.code == code) {
            return &e;
        }
    }
    return nullptr;
}

// 有界格式化追加;_TRUNCATE 保证截断时也以 NUL 结尾。
int fmtAppend(wchar_t* buf, size_t cap, int off, const wchar_t* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    const int n = _vsnwprintf_s(buf + off, cap - off, _TRUNCATE, fmt, args);
    va_end(args);
    return n > 0 ? off + n : off;
}

// 追加最新日志文件尾部(仅开发模式有日志文件),最多 wantChars 个字符。
void appendLogTail(wchar_t* buf, size_t cap, int& off, size_t wantChars)
{
    try {
        std::error_code ec;
        const std::filesystem::path dir =
            std::filesystem::path(ccgsl::utf8ToWide("CCGSL/Logs"));
        std::filesystem::path newest;
        std::filesystem::file_time_type newestTime{};
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec) {
                break;
            }
            if (!entry.is_regular_file(ec)) {
                continue;
            }
            const std::wstring name = entry.path().filename().wstring();
            if (name.rfind(L"CCGSL_", 0) != 0 || name.find(L".log") == std::wstring::npos) {
                continue;
            }
            if (newest.empty() || entry.last_write_time(ec) > newestTime) {
                newest = entry.path();
                newestTime = entry.last_write_time(ec);
            }
        }
        if (newest.empty()) {
            return;
        }
        std::ifstream in(newest, std::ios::binary);
        if (!in) {
            return;
        }
        in.seekg(0, std::ios::end);
        const std::streamoff size = in.tellg();
        if (size <= 0) {
            return;
        }
        const std::streamoff want = size > 4096 ? 4096 : size;
        in.seekg(size - want);
        std::string tail(static_cast<size_t>(want), '\0');
        in.read(tail.data(), want);
        const std::wstring wtail = ccgsl::utf8ToWide(tail);
        const size_t start = wtail.size() > wantChars ? wtail.size() - wantChars : 0;
        off = fmtAppend(buf, cap, off, L"\n[最新日志尾部]\n");
        for (size_t i = start; i < wtail.size(); ++i) {
            if (static_cast<size_t>(off) + 2 >= cap) {
                break;
            }
            buf[off++] = wtail[i];
        }
        buf[off] = L'\0';
    } catch (...) {
    }
}

} // namespace

// MCP stdio 的错误只写日志；弹窗会阻塞等待协议响应的客户端。
bool isHeadlessArg(const std::wstring& arg)
{
    return arg == L"--mcp-stdio";
}

bool isHeadlessCommandLine(const wchar_t* cmdline)
{
    if (cmdline == nullptr) {
        return false;
    }
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(cmdline, &argc);
    if (argv == nullptr) {
        return false;
    }
    bool headless = false;
    for (int i = 1; i < argc && !headless; ++i) {
        headless = isHeadlessArg(argv[i]);
    }
    LocalFree(argv);
    return headless;
}

bool isHeadlessMode()
{
    return isHeadlessCommandLine(GetCommandLineW());
}

const wchar_t* friendlyExceptionName(unsigned long code)
{
    const CrashCodeInfo* info = crashCodeInfo(code);
    return info != nullptr ? info->name : L"未处理异常";
}

bool isInterestingCrashCode(unsigned long code)
{
    const CrashCodeInfo* info = crashCodeInfo(code);
    return info != nullptr && info->interesting;
}

bool isFatalFaultCode(unsigned long code)
{
    const CrashCodeInfo* info = crashCodeInfo(code);
    return info != nullptr && info->fatal;
}

// ---- 问题反馈窗口 ----
//
// 为什么用 MessageBox 而不是 TaskDialog:实测把 TaskDialogIndirect 作为静态
// 导入链进来后,**进程根本起不来**(退出码 0xC0000138 = 找不到入口点)——
// 本应用没有 comctl32 v6 的清单依赖,系统目录里的 comctl32 提供不了这个
// 导出。崩溃现场也没有 XAML 可用(XAML 对话框此时不可靠),所以用最稳的
// MessageBox:报告先自动进剪贴板,「是」= 打开反馈页面,「否」= 关闭。
std::atomic<bool> g_feedbackShown{ false };

void showFeedbackDialog(const wchar_t* mainInstruction, const std::wstring& content,
                        const std::string& reportUtf8, bool isError = true)
{
    if (g_feedbackShown.exchange(true)) {
        return;  // 一次崩溃/卡死只弹一次
    }
    // 先把报告放进剪贴板:无论用户点哪个按钮,内容都已在手边。
    ccgsl::crashreport::copyToClipboard(reportUtf8);

    std::wstring text;
    if (mainInstruction != nullptr && *mainInstruction != L'\0') {
        text += mainInstruction;
        text += L"\n\n";
    }
    // 弹窗只放摘要:实测把报告整段(甚至首尾节选)塞进 MessageBox,窗口都会
    // 高于屏幕 —— 底部的「是/否」按钮跑到屏幕外,用户反而没法反馈。所以这里
    // 硬性限长(约 10 行),完整报告一个字不少地进剪贴板,并保存在
    // CCGSL\crash\ 下的文件里。
    constexpr size_t kMaxDialogChars = 700;
    if (content.size() > kMaxDialogChars) {
        text += content.substr(0, kMaxDialogChars);
        text += L"\n…(完整报告已复制到剪贴板)";
    } else {
        text += content;
    }
    text += L"\n\n—— 报告已复制到剪贴板 ——\n"
            L"点「是」打开反馈页面,粘贴后提交即可(内容已去掉用户名、机器名、"
            L"家目录、IP 等信息);点「否」先关闭。\n"
            L"反馈页面: ";
    text += ccgsl::utf8ToWide(ccgsl::crashreport::kIssueUrl);

    const int pressed = ::MessageBoxW(nullptr, text.c_str(), L"CCGSL 问题反馈",
                                      MB_YESNO
                                          | (isError ? MB_ICONERROR : MB_ICONINFORMATION)
                                          | MB_SETFOREGROUND | MB_TOPMOST | MB_DEFBUTTON1);
    if (pressed == IDYES) {
        ccgsl::crashreport::openIssuePage();
    }
}

void showCrashDialog(const CrashDialogInfo& info)
{
    const wchar_t* kind = info.kind;
    const unsigned long code = info.code;
    const void* addr = info.addr;
    const wchar_t* detail = info.detail;
    void* const* frames = info.frames;
    const size_t frameCount = info.frameCount;
    if (isHeadlessMode()) {
        return;
    }
    // [diag] 开发模式下留痕(仅 ASCII,避免文本模式流转换问题)。
    if (ccgsl::CCGSLLogger::instance().enabled()) {
        FILE* mf = nullptr;
        _wfopen_s(&mf, L"CCGSL\\crash-dialog.log", L"a");
        if (mf) {
            fprintf(mf, "showCrashDialog code=0x%08lX\n", code);
            fclose(mf);
        }
    }
    bool expected = false;
    if (!g_crashDialogShown.compare_exchange_strong(expected, true)) {
        return; // 已弹过(例如 XAML UnhandledException 先触发)
    }
    wchar_t buf[8192];
    const size_t cap = 8192;
    int off = 0;
    if (code != 0) {
        off = fmtAppend(buf, cap, off,
                        L"CCGSL 程序出现错误,即将退出。\n\n错误类型: %s (0x%08lX)\n出错地址: 0x%p\n",
                        kind, code, addr);
    } else {
        off = fmtAppend(buf, cap, off,
                        L"CCGSL 程序出现错误,即将退出。\n\n错误类型: %s\n", kind);
    }
    if (detail != nullptr && *detail != L'\0') {
        off = fmtAppend(buf, cap, off, L"错误信息: %s\n", detail);
    }
    if (frames != nullptr && frameCount > 0) {
        const size_t show = frameCount > 10 ? 10 : frameCount;
        off = fmtAppend(buf, cap, off, L"\n调用堆栈:\n");
        for (size_t i = 0; i < show; ++i) {
            // 每帧解析为 模块名+偏移:免开发模式也能直接定位崩溃点。
            wchar_t modName[64] = L"?";
            wchar_t dispText[24] = L"";
            HMODULE m = nullptr;
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                                       | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   static_cast<LPCWSTR>(frames[i]), &m)
                && m) {
                wchar_t path[MAX_PATH];
                if (GetModuleFileNameW(m, path, MAX_PATH)) {
                    const wchar_t* slash = wcsrchr(path, L'\\');
                    const wchar_t* name = slash ? slash + 1 : path;
                    wcsncpy_s(modName, name, _TRUNCATE);
                }
                const unsigned long long disp =
                    reinterpret_cast<unsigned long long>(frames[i])
                    - reinterpret_cast<unsigned long long>(m);
                swprintf_s(dispText, L"+0x%llX", disp);
            }
            off = fmtAppend(buf, cap, off, L"  [%llu] 0x%p  %s%s\n",
                            static_cast<unsigned long long>(i), frames[i],
                            modName, dispText);
        }
    }
    if (ccgsl::CCGSLLogger::instance().enabled()) {
        appendLogTail(buf, cap, off, 900);
    } else {
        off = fmtAppend(buf, cap, off,
                        L"\n提示:开启「设置 → 开发模式」后复现,可生成完整日志(CCGSL\\Logs)。");
    }
    // 崩前最后完成到哪一步(取证埋点的全局阶段标记):让用户截图就直接带出来。
    off = fmtAppend(buf, cap, off, L"\n最后完成阶段: %s\n",
                    ccgsl::utf8ToWide(ccgsl::probeLastStage()).c_str());
    // 剪贴板里的报告 = 抬头 + 完整现场(调用栈、日志尾部,一个字不少)。
    std::string report = "### CCGSL 问题报告(软件自动生成,可直接粘贴)\n";
    report += "- 软件版本: " + ccgsl::appVersion() + "\n";
    report += "- 系统: " + ccgsl::osDisplayName() + " " + ccgsl::systemArchitecture() + "\n";
    report += "- 反馈页面: " + std::string(ccgsl::crashreport::kIssueUrl) + "\n\n";
    report += ccgsl::wideToUtf8(std::wstring(buf, off));
    // 窗口里只显示摘要(完整内容已进剪贴板),这样按钮一定在屏幕内。
    std::wstring instruction = L"CCGSL 遇到问题,即将退出";
    if (info.kind != nullptr && *info.kind != L'\0') {
        instruction = std::wstring(L"CCGSL 遇到问题:") + info.kind;
        if (code != 0) {
            wchar_t codeText[32] = {};
            swprintf_s(codeText, L" (0x%08lX)", code);
            instruction += codeText;
        }
    }
    std::wstring brief;
    brief += L"软件版本: " + ccgsl::utf8ToWide(ccgsl::appVersion()) + L"\n";
    brief += L"系统: " + ccgsl::utf8ToWide(ccgsl::osDisplayName() + " "
                                          + ccgsl::systemArchitecture()) + L"\n";
    if (addr != nullptr) {
        wchar_t addrText[48] = {};
        swprintf_s(addrText, L"出错地址: 0x%p\n", addr);
        brief += addrText;
    }
    const std::string stage = ccgsl::probeLastStage();
    if (!stage.empty()) {
        brief += L"最后完成的阶段: " + ccgsl::utf8ToWide(stage.substr(0, 90)) + L"\n";
    }
    brief += L"完整报告(含调用栈与日志尾部)已复制到剪贴板。";
    showFeedbackDialog(instruction.c_str(), brief, report);
}

// 写崩溃日志(调用栈)+ minidump;开发模式关闭时不落盘
// (与 CCGSLLogger 同一开关,运行中切换开发模式即时生效)。
void writeCrashArtifacts(unsigned long code, EXCEPTION_POINTERS* ep, void** frames, USHORT count)
{
    if (!ccgsl::CCGSLLogger::instance().enabled()) {
        return;
    }
    {
        FILE* f = nullptr;
        fopen_s(&f, "CCGSL\\crash.log", "a");
        if (f) {
            fprintf(f, "SEH code=0x%08lX addr=%p\n", code,
                    ep->ExceptionRecord->ExceptionAddress);
            fprintf(f, "  last-stage: %s\n", ccgsl::probeLastStage().c_str());
            for (USHORT i = 0; i < count; ++i) {
                fprintf(f, "  %p\n", frames[i]);
            }
            fclose(f);
        }
    }
    // Write a minidump for offline analysis.
    HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll");
    if (dbghelp) {
        using MDWDFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                     PMINIDUMP_EXCEPTION_INFORMATION,
                                     PMINIDUMP_USER_STREAM_INFORMATION,
                                     PMINIDUMP_CALLBACK_INFORMATION);
        const auto mdwd = reinterpret_cast<MDWDFn>(GetProcAddress(dbghelp, "MiniDumpWriteDump"));
        if (mdwd) {
            HANDLE file = CreateFileW(L"CCGSL\\crash.dmp", GENERIC_WRITE, 0, nullptr,
                                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION mei{};
                mei.ThreadId = GetCurrentThreadId();
                mei.ExceptionPointers = ep;
                mei.ClientPointers = FALSE;
                mdwd(GetCurrentProcess(), GetCurrentProcessId(), file,
                     MiniDumpNormal, &mei, nullptr, nullptr);
                CloseHandle(file);
            }
        }
    }
}

// 未处理异常过滤器:写崩溃日志(开发模式)+ 崩溃前错误弹窗。
LONG WINAPI crashFilter(EXCEPTION_POINTERS* ep)
{
    // Record the call stack (dialog + optional diagnostics).
    void* frames[40];
    const USHORT count = CaptureStackBackTrace(0, 40, frames, nullptr);
    const unsigned long code =
        static_cast<unsigned long>(ep->ExceptionRecord->ExceptionCode);
    writeCrashArtifacts(code, ep, frames, count);
    // 严重问题探针:落盘一条待上报记录(开发模式打开时),下一次启动补交到
    // Gitee issues。崩溃线程里只做文件 I/O,不发网络 —— 在崩溃现场跑 HTTP
    // 会把现场毁掉。
    ccgsl::crashreport::onCrash(
        code, std::string("未处理异常: ")
                  + ccgsl::wideToUtf8(std::wstring(friendlyExceptionName(code)))
                  + "(崩溃地址已写入 CCGSL\\crash.log)");
    showCrashDialog({ friendlyExceptionName(code), code,
                      ep->ExceptionRecord->ExceptionAddress, nullptr, frames, count });
    // 链式调用被覆盖的旧过滤器(如 XAML 自带的),尊重其决定;
    // 否则按未处理异常终止进程。
    if (s_prevCrashFilter) {
        return s_prevCrashFilter(ep);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

void installCrashFilter()
{
    // 严重问题探针(卡死/闪退)复用同一个反馈窗口:探针只负责检测与落盘,
    // 弹窗统一在这里实现,避免两套 UI。
    static bool s_hookRegistered = false;
    if (!s_hookRegistered) {
        s_hookRegistered = true;
        ccgsl::crashreport::setDialogHook([](const ccgsl::crashreport::Report& rep) {
            const std::wstring instruction =
                L"CCGSL " + ccgsl::utf8ToWide(rep.title)
                + (rep.file.empty() ? L"" : L"(报告已保存在 CCGSL\\crash\\)");
            // 摘要 = 报告里"日志尾部"之前的部分(问题类型/时间/版本/系统/阶段/详情),
            // 日志尾部与调用栈留在剪贴板与文件里,窗口保持一屏之内。
            std::string brief = rep.body;
            const size_t tail = brief.find("#### 日志尾部");
            if (tail != std::string::npos) {
                brief.resize(tail);
            }
            // 崩溃/卡死用错误图标;「上次没正常退出」用信息图标 —— 后者可能只是
            // 更新重启或被强杀,不该让用户以为软件崩了。
            showFeedbackDialog(instruction.c_str(), ccgsl::utf8ToWide(brief), rep.body,
                               rep.kind != "abnormal-exit");
        });
    }
    static bool s_first = true;
    const auto prev = SetUnhandledExceptionFilter(crashFilter);
    if (s_first) {
        // 只记住第一次(我们自己的)之前的过滤器,避免把我们的
        // 过滤器链回自己造成死循环。
        s_prevCrashFilter = prev;
        s_first = false;
    }
}
