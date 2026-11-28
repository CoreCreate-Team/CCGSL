#include "pch.h"
#include "CCGSLConPty.h"
#include "CCGSLCommon.h"

#include <array>
#include <cwchar>
#include <mutex>

namespace ccgsl {

namespace {

constexpr DWORD kExtendedStartupinfoPresent = 0x00080000;
constexpr DWORD kProcThreadAttributePseudoconsole = 0x00020016;
constexpr DWORD kCreateUnicodeEnvironment = 0x00000400;
// CreatePseudoConsole 的 dwFlags 合法值只有:
//   PSEUDOCONSOLE_INHERIT_CURSOR = 0x1 / PSEUDOCONSOLE_WIN32_INPUT_MODE = 0x4 /
//   PSEUDOCONSOLE_PASSTHROUGH_MODE = 0x8
// 这里原来写 0x2 —— 不是 Win32InputMode(是已废弃的 RESIZE_QUIRK 位)。已改正。
// 注意:改正它**并没有**修好"ConPTY 输出读不到"那个缺陷(见台账缺陷②,仍未修复),
// 两者是独立的事情,不要因为这条注释以为终端问题是它引起的。
constexpr DWORD kPseudoConsoleWin32InputMode = 0x00000004;
constexpr DWORD kStillActive = 259;

} // namespace

bool CCGSLConPty::isSupported()
{
    static bool supported = ([]() {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        return k32 && GetProcAddress(k32, "CreatePseudoConsole") != nullptr;
    })();
    return supported;
}

CCGSLConPty::~CCGSLConPty()
{
    close();
}

bool CCGSLConPty::start(const std::vector<std::wstring>& command, const std::wstring& cwd, Mode mode)
{
    m_error.clear();
    if (command.empty()) {
        m_error = "command is empty";
        return false;
    }
    if (mode == Mode::ConPty && isSupported()) {
        m_mode = Mode::ConPty;
        return startConPty(command, cwd);
    }
    m_mode = Mode::PlainPipe;
    return startPlainPipe(command, cwd);
}

bool CCGSLConPty::startPlainPipe(const std::vector<std::wstring>& command, const std::wstring& cwd)
{
    const std::wstring cmdline = buildWindowsCmdline(command);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE inputRead = INVALID_HANDLE_VALUE;
    HANDLE inputWrite = INVALID_HANDLE_VALUE;
    HANDLE outputRead = INVALID_HANDLE_VALUE;
    HANDLE outputWrite = INVALID_HANDLE_VALUE;

    if (!CreatePipe(&inputRead, &inputWrite, &sa, 0)) {
        m_error = lastErrorText("CreatePipe(input) failed");
        return false;
    }
    if (!CreatePipe(&outputRead, &outputWrite, &sa, 0)) {
        m_error = lastErrorText("CreatePipe(output) failed");
        CloseHandle(inputRead);
        CloseHandle(inputWrite);
        return false;
    }
    SetHandleInformation(inputWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outputRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inputRead;
    si.hStdOutput = outputWrite;
    si.hStdError = outputWrite;

    PROCESS_INFORMATION pi{};
    std::wstring cmdMutable = cmdline;
    if (!CreateProcessW(nullptr, cmdMutable.data(), nullptr, nullptr, TRUE, 0, nullptr,
                        cwd.empty() ? nullptr : cwd.c_str(), &si, &pi)) {
        m_error = lastErrorText("CreateProcessW failed");
        CloseHandle(inputRead);
        CloseHandle(inputWrite);
        CloseHandle(outputRead);
        CloseHandle(outputWrite);
        return false;
    }
    CloseHandle(inputRead);
    CloseHandle(outputWrite);
    CloseHandle(pi.hThread);

    m_hProcess = pi.hProcess;
    m_pid = pi.dwProcessId;
    m_inputWrite = inputWrite;
    m_outputRead = outputRead;
    m_hpc = INVALID_HANDLE_VALUE;
    m_closed = false;
    return true;
}

bool CCGSLConPty::startConPty(const std::vector<std::wstring>& command, const std::wstring& cwd)
{
    const std::wstring cmdline = buildWindowsCmdline(command);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE inputRead = INVALID_HANDLE_VALUE;
    HANDLE inputWrite = INVALID_HANDLE_VALUE;
    HANDLE outputRead = INVALID_HANDLE_VALUE;
    HANDLE outputWrite = INVALID_HANDLE_VALUE;

    if (!CreatePipe(&inputRead, &inputWrite, &sa, 0)) {
        m_error = lastErrorText("CreatePipe(input) failed");
        return false;
    }
    if (!CreatePipe(&outputRead, &outputWrite, &sa, 0)) {
        m_error = lastErrorText("CreatePipe(output) failed");
        CloseHandle(inputRead);
        CloseHandle(inputWrite);
        return false;
    }

    COORD size;
    size.X = static_cast<SHORT>(kPtyCols);
    size.Y = static_cast<SHORT>(kPtyRows);
    HRESULT hr = CreatePseudoConsole(size, inputRead, outputWrite, kPseudoConsoleWin32InputMode, &m_hpc);
    if (FAILED(hr)) {
        hr = CreatePseudoConsole(size, inputRead, outputWrite, 0, &m_hpc);
    }
    if (FAILED(hr)) {
        char buf[64];
        snprintf(buf, sizeof(buf), "CreatePseudoConsole failed (HRESULT 0x%08lX)", static_cast<unsigned long>(hr));
        m_error = buf;
        CloseHandle(inputRead);
        CloseHandle(inputWrite);
        CloseHandle(outputRead);
        CloseHandle(outputWrite);
        return false;
    }

    CloseHandle(inputRead);
    CloseHandle(outputWrite);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    // ⚠ 子进程的标准句柄必须**显式置空** —— 这是「ConPTY 输出读不到」的真因
    // (台账第十四轮 ③ 用单 TU repro 定的因,见 ccgsl-functestD/f236_conpty_repro.cpp):
    // 不写 dwFlags 时 CreateProcess 走"子进程继承父进程的标准句柄",而 CCGSL.exe 是
    // GUI 程序,它自己那套标准句柄是从**启动它的 shell** 继承来的(控制台 / 管道 / 文件)。
    // 于是服务器进程的 echo / java 输出全写到**那里**去了,伪控制台只剩 conhost 的
    // 开场序列(\e[?9001h\e[?1004h,16 字节),readOutput() 永远 raw=0、快捷终端一片空白。
    // 置空之后,控制台子系统才会把子进程的标准句柄绑到**伪控制台**上。
    // (repro 实测:同一套调用序列,只有这一处不同 —— 不置空 16 字节 / 置空 237 字节且
    //  带完整回显;交互式 cmd.exe 的"写入 → 执行 → 输出回来"也在置空后成立。)
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nullptr;
    si.StartupInfo.hStdOutput = nullptr;
    si.StartupInfo.hStdError = nullptr;

    SIZE_T attrListSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrListSize);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
        HeapAlloc(GetProcessHeap(), 0, attrListSize));
    if (!si.lpAttributeList
        || !InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attrListSize)) {
        m_error = lastErrorText("InitializeProcThreadAttributeList failed");
        ClosePseudoConsole(m_hpc);
        m_hpc = INVALID_HANDLE_VALUE;
        CloseHandle(inputWrite);
        CloseHandle(outputRead);
        return false;
    }
    if (!UpdateProcThreadAttribute(si.lpAttributeList, 0, kProcThreadAttributePseudoconsole, m_hpc,
                                   sizeof(m_hpc), nullptr, nullptr)) {
        m_error = lastErrorText("UpdateProcThreadAttribute failed");
        DeleteProcThreadAttributeList(si.lpAttributeList);
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
        ClosePseudoConsole(m_hpc);
        m_hpc = INVALID_HANDLE_VALUE;
        CloseHandle(inputWrite);
        CloseHandle(outputRead);
        return false;
    }

    PROCESS_INFORMATION pi{};
    std::wstring cmdMutable = cmdline;
    if (!CreateProcessW(nullptr, cmdMutable.data(), nullptr, nullptr, FALSE,
                        kExtendedStartupinfoPresent | kCreateUnicodeEnvironment, nullptr,
                        cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi)) {
        m_error = lastErrorText("CreateProcessW failed");
        DeleteProcThreadAttributeList(si.lpAttributeList);
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
        ClosePseudoConsole(m_hpc);
        m_hpc = INVALID_HANDLE_VALUE;
        CloseHandle(inputWrite);
        CloseHandle(outputRead);
        return false;
    }
    DeleteProcThreadAttributeList(si.lpAttributeList);
    HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
    CloseHandle(pi.hThread);

    m_hProcess = pi.hProcess;
    m_pid = pi.dwProcessId;
    m_inputWrite = inputWrite;
    m_outputRead = outputRead;
    m_closed = false;
    return true;
}

bool CCGSLConPty::isRunning() const
{
    if (m_closed || m_hProcess == INVALID_HANDLE_VALUE) {
        return false;
    }
    // An exit status alone is not the process-completion barrier. Keep the
    // pseudo console and pipes alive until this exact primary handle signals;
    // WAIT_FAILED is unknown and must not cause normal-exit cleanup either.
    return WaitForSingleObject(m_hProcess, 0) != WAIT_OBJECT_0;
}

bool CCGSLConPty::tryExitCode(DWORD& code) const
{
    if (m_closed || m_hProcess == INVALID_HANDLE_VALUE) {
        return false;
    }
    if (WaitForSingleObject(m_hProcess, 0) != WAIT_OBJECT_0) {
        return false;
    }
    DWORD finalCode = 0;
    if (!GetExitCodeProcess(m_hProcess, &finalCode)) {
        return false;
    }
    code = finalCode;
    return true;
}

DWORD CCGSLConPty::exitCode() const
{
    DWORD code = kStillActive;
    return tryExitCode(code) ? code : kStillActive;
}

bool CCGSLConPty::writeInput(const std::string& data)
{
    if (m_closed || m_inputWrite == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    return WriteFile(m_inputWrite, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) != FALSE;
}

CCGSLConPty::ConsoleLineResult CCGSLConPty::writeSvenConsoleLine(const std::string& command)
{
    // AttachConsole is process-wide. Never detach an existing owner console or
    // overlap another attachment; preserve all three original standard handles.
    static std::mutex consoleInputMutex;
    const std::lock_guard<std::mutex> lock(consoleInputMutex);
    if (m_closed || m_hProcess == INVALID_HANDLE_VALUE || !isRunning()
        || GetProcessId(m_hProcess) != static_cast<DWORD>(m_pid)
        || GetConsoleWindow() != nullptr) {
        return ConsoleLineResult::Unavailable;
    }
    std::array<wchar_t, 32768> image{};
    DWORD chars = static_cast<DWORD>(image.size());
    if (!QueryFullProcessImageNameW(m_hProcess, 0, image.data(), &chars)) {
        return ConsoleLineResult::Unavailable;
    }
    const wchar_t* leaf = std::wcsrchr(image.data(), L'\\');
    leaf = leaf ? leaf + 1 : image.data();
    if (CompareStringOrdinal(leaf, -1, L"SvenDS.exe", -1, TRUE) != CSTR_EQUAL) {
        return ConsoleLineResult::Unavailable;
    }
    if (command.size() > 4096 || command.find('\0') != std::string::npos) {
        m_error = "控制台命令过长或包含无效字符";
        return ConsoleLineResult::Failed;
    }
    const auto wide = utf8ToWide(command);
    for (wchar_t ch : wide) {
        if (ch < 32 || ch == 127) {
            m_error = "控制台命令必须是单行文本";
            return ConsoleLineResult::Failed;
        }
    }
    std::vector<INPUT_RECORD> input;
    input.reserve((wide.size() + 1) * 2);
    for (wchar_t ch : wide + L"\r") {
        const SHORT mapping = VkKeyScanW(ch);
        const WORD vk = ch == L'\r' ? VK_RETURN
            : mapping == -1 ? 0 : LOBYTE(mapping);
        const BYTE modifiers = mapping == -1 ? 0 : HIBYTE(mapping);
        INPUT_RECORD event{};
        event.EventType = KEY_EVENT;
        event.Event.KeyEvent.wRepeatCount = 1;
        event.Event.KeyEvent.wVirtualKeyCode = vk;
        event.Event.KeyEvent.wVirtualScanCode = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
        event.Event.KeyEvent.uChar.UnicodeChar = ch;
        event.Event.KeyEvent.dwControlKeyState =
            ((modifiers & 1) ? SHIFT_PRESSED : 0)
            | ((modifiers & 2) ? LEFT_CTRL_PRESSED : 0)
            | ((modifiers & 4) ? LEFT_ALT_PRESSED : 0);
        event.Event.KeyEvent.bKeyDown = TRUE;
        input.push_back(event);
        event.Event.KeyEvent.bKeyDown = FALSE;
        input.push_back(event);
    }
    const HANDLE oldIn = GetStdHandle(STD_INPUT_HANDLE);
    const HANDLE oldOut = GetStdHandle(STD_OUTPUT_HANDLE);
    const HANDLE oldErr = GetStdHandle(STD_ERROR_HANDLE);
    if (!AttachConsole(static_cast<DWORD>(m_pid))) {
        return ConsoleLineResult::Unavailable;
    }
    // No allocations/throwing operations after attaching. Even a failed or
    // partial write must not replay the command via the original input pipe.
    HANDLE console = INVALID_HANDLE_VALUE;
    ConsoleLineResult result = ConsoleLineResult::Failed;
    std::array<DWORD, 16> clients{};
    const DWORD count = GetConsoleProcessList(clients.data(), static_cast<DWORD>(clients.size()));
    bool exact = count > 0 && count <= clients.size();
    bool gamePresent = false;
    for (DWORD i = 0; i < count && i < clients.size(); ++i) {
        gamePresent = gamePresent || clients[i] == static_cast<DWORD>(m_pid);
        exact = exact && (clients[i] == static_cast<DWORD>(m_pid) || clients[i] == GetCurrentProcessId());
    }
    if (exact && gamePresent && WaitForSingleObject(m_hProcess, 0) == WAIT_TIMEOUT) {
        console = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
        DWORD written = 0;
        if (console != INVALID_HANDLE_VALUE
            && WriteConsoleInputW(console, input.data(), static_cast<DWORD>(input.size()), &written)
            && written == input.size()) {
            result = ConsoleLineResult::Sent;
        }
    }
    if (console != INVALID_HANDLE_VALUE) CloseHandle(console);
    const BOOL detached = FreeConsole();
    const BOOL restoredIn = SetStdHandle(STD_INPUT_HANDLE, oldIn);
    const BOOL restoredOut = SetStdHandle(STD_OUTPUT_HANDLE, oldOut);
    const BOOL restoredErr = SetStdHandle(STD_ERROR_HANDLE, oldErr);
    if (!detached || !restoredIn || !restoredOut || !restoredErr) result = ConsoleLineResult::Failed;
    if (result == ConsoleLineResult::Failed) m_error = "无法向该服务器的控制台发送命令";
    return result;
}

std::string CCGSLConPty::readOutput()
{
    std::string result;
    if (m_closed || m_outputRead == INVALID_HANDLE_VALUE) {
        return result;
    }
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(m_outputRead, nullptr, 0, nullptr, &available, nullptr) || available == 0) {
            break;
        }
        std::string chunk(available, '\0');
        DWORD read = 0;
        if (!ReadFile(m_outputRead, chunk.data(), available, &read, nullptr) || read == 0) {
            break;
        }
        chunk.resize(read);
        result.append(chunk);
        if (result.size() > 1024 * 1024) {
            break; // starvation guard
        }
    }
    return result;
}

void CCGSLConPty::terminate()
{
    if (!m_closed && m_hProcess != INVALID_HANDLE_VALUE) {
        TerminateProcess(m_hProcess, 1);
    }
}

void CCGSLConPty::close()
{
    if (m_closed) {
        return;
    }
    if (m_hpc != INVALID_HANDLE_VALUE) {
        ClosePseudoConsole(m_hpc);
        m_hpc = INVALID_HANDLE_VALUE;
    }
    m_closed = true;
    if (m_inputWrite != INVALID_HANDLE_VALUE) {
        CloseHandle(m_inputWrite);
        m_inputWrite = INVALID_HANDLE_VALUE;
    }
    if (m_outputRead != INVALID_HANDLE_VALUE) {
        CloseHandle(m_outputRead);
        m_outputRead = INVALID_HANDLE_VALUE;
    }
    if (m_hProcess != INVALID_HANDLE_VALUE) {
        CloseHandle(m_hProcess);
        m_hProcess = INVALID_HANDLE_VALUE;
    }
}

} // namespace ccgsl
