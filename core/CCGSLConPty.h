/*
 * CCGSL - CoreCreateGameServerLauncher
 * Windows ConPTY wrapper: pseudo console + inherited pipes + STARTUPINFOEX
 * attribute list, Win32 input mode preferred with VT fallback.
 */
#pragma once

#include <string>
#include <vector>

#include <windows.h>

namespace ccgsl {

class CCGSLConPty
{
public:
    enum class Mode {
        ConPty,     // pseudo terminal (default; full console semantics)
        PlainPipe,  // classic pipe redirection fallback
    };

    CCGSLConPty() = default;
    ~CCGSLConPty();
    CCGSLConPty(const CCGSLConPty&) = delete;
    CCGSLConPty& operator=(const CCGSLConPty&) = delete;

    // Start child process; false => error() has the reason.
    // 伪控制台尺寸:无任何调用方传过别的值(恒 120x30),因此不再是参数 ——
    // 留着形参只会让人以为可以调。
    static constexpr int kPtyCols = 120;
    static constexpr int kPtyRows = 30;
    bool start(const std::vector<std::wstring>& command, const std::wstring& cwd,
               Mode mode = Mode::ConPty);

    bool isRunning() const;
    // Final code is available only after the retained process handle signals.
    // A wait/query failure is unknown, never a successful exit-0 result.
    bool tryExitCode(DWORD& code) const;
    // Compatibility accessor: STILL_ACTIVE while running or unknown.
    DWORD exitCode() const;
    const std::string& error() const { return m_error; }
    int64_t pid() const { return m_pid; }
    // 当前启动模式(ConPty 控制台语义 / PlainPipe 原始管道)。
    Mode mode() const { return m_mode; }

    // Write input to the pseudo terminal (caller appends newline).
    bool writeInput(const std::string& data);

    enum class ConsoleLineResult { Unavailable, Sent, Failed };
    // SvenDS reads Win32 key events from its own console rather than the
    // redirected input stream. Only its exact retained process is eligible.
    ConsoleLineResult writeSvenConsoleLine(const std::string& command);

    // Non-blocking output read; empty = no data available.
    std::string readOutput();

    void terminate();
    void close();

    static bool isSupported();

private:
    bool startConPty(const std::vector<std::wstring>& command, const std::wstring& cwd);
    bool startPlainPipe(const std::vector<std::wstring>& command, const std::wstring& cwd);

    HANDLE m_inputWrite = INVALID_HANDLE_VALUE; // parent write end
    HANDLE m_outputRead = INVALID_HANDLE_VALUE; // parent read end
    HANDLE m_hpc = INVALID_HANDLE_VALUE;        // pseudo console handle
    HANDLE m_hProcess = INVALID_HANDLE_VALUE;
    int64_t m_pid = 0;
    std::string m_error;
    Mode m_mode = Mode::ConPty;
    bool m_closed = false;
};

} // namespace ccgsl
