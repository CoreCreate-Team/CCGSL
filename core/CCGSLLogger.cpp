#include "pch.h"
#include "CCGSLLogger.h"
#include "CCGSLCommon.h"
#include "CCGSLSystemInfo.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>

namespace ccgsl {

namespace {
std::string nowText(const char* fmt)
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[64];
    std::strftime(buf, sizeof(buf), fmt, &tm);
    return std::string(buf);
}

// 日志文件名规则的唯一来源:保留期清理、主写入、BYPASS 原始句柄三处必须
// 完全一致 —— 只要有一处的格式串写法不同,BYPASS 就会写出**第二个**日志
// 文件(排查时同一小时出现两份日志,清理也对不上其中一份)。
constexpr auto kLogNamePrefix = "CCGSL_";
constexpr auto kLogTimeFormat = "%Y-%m-%d_%H";

std::string logFileNameFor(const std::string& hour)
{
    return std::string(kLogNamePrefix) + hour + ".log";
}

// 名字是否本软件的日志文件(保留期清理用)。判定口径与原实现逐字一致:
// 前缀 CCGSL_ 且名字里含 ".log"(不是严格后缀匹配,历史行为保持不变)。
bool isLogFileName(const std::string& name)
{
    return name.rfind(kLogNamePrefix, 0) == 0 && name.find(".log") != std::string::npos;
}
} // namespace

CCGSLLogger& CCGSLLogger::instance()
{
    static CCGSLLogger logger;
    return logger;
}

void CCGSLLogger::init(const std::string& logDir)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_logDir = logDir;
    std::error_code ec;
    // 日志目录是 UTF-8:转宽 path 再建/遍历(直接传 std::string 会按 CP_ACP
    // 解释;应用装在中文目录时日志目录建错位置、留存的旧日志也清理不到)。
    std::filesystem::create_directories(fsPath(m_logDir), ec);

    // Retention: remove logs older than 14 days.
    const auto cutoff = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 14);
    for (const auto& entry : std::filesystem::directory_iterator(fsPath(m_logDir), ec)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string name = fsFileNameUtf8(entry.path());
        if (isLogFileName(name) && entry.last_write_time() < cutoff) {
            std::filesystem::remove(entry.path(), ec);
        }
    }
    m_inited = true;
    if (!m_enabled) {
        return; // 开发模式关闭:不建文件、不写启动头。
    }
    // log header: startup time + system report at the top of each
    // session's log file.
    ensureOpen();
    if (m_fileHandle) {
        auto* f = static_cast<std::ofstream*>(m_fileHandle);
        *f << "CCGSL - 日志\n本次启动时间: " << nowText("%Y-%m-%d %H:%M:%S") << "\n"
           << systemReport() << "\n\n";
        f->flush();
    }
}

void CCGSLLogger::setEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const bool wasEnabled = m_enabled;
    m_enabled = enabled;
    if (enabled && !wasEnabled && m_inited) {
        // 开发模式刚打开:补写一次启动头,便于区分日志来源。
        ensureOpen();
        if (m_fileHandle) {
            auto* f = static_cast<std::ofstream*>(m_fileHandle);
            *f << "CCGSL - 日志(开发模式已开启)\n开启时间: " << nowText("%Y-%m-%d %H:%M:%S") << "\n\n";
            f->flush();
        }
    }
}

bool CCGSLLogger::enabled() const
{
    return m_enabled;
}

void CCGSLLogger::ensureOpen()
{
    const std::string hour = nowText(kLogTimeFormat);
    if (m_fileHandle && hour == m_currentHour) {
        return;
    }
    if (m_fileHandle) {
        delete static_cast<std::ofstream*>(m_fileHandle);
        m_fileHandle = nullptr;
    }
    m_currentHour = hour;
    // Wide path: the app may live under a non-ASCII (e.g. Chinese) directory;
    // the narrow ofstream/fopen variants silently fail there.
    const std::filesystem::path path =
        std::filesystem::path(utf8ToWide(m_logDir)) / utf8ToWide(logFileNameFor(hour));
    auto* f = new std::ofstream(path, std::ios::out | std::ios::app);
    if (!f->is_open()) {
        delete f;
        return;
    }
    m_fileHandle = f;
}

void CCGSLLogger::write(const std::string& level, const std::string& msg)
{
    // 日志必须永远不抛异常:日志调用常位于 XAML 事件处理器里,
    // 任何异常逃逸都会 fail-fast 整个应用。
    try {
        if (!m_enabled) {
            // 开发模式关闭:完全静默,不写文件、不镜像 stdout。
            return;
        }
        if (!m_inited) {
        std::fprintf(stderr, "%s | %s\n", level.c_str(), msg.c_str());
        return;
    }
    const std::string line = nowText("%Y-%m-%d %H:%M:%S") + " | " + level + " | " + msg + "\n";
    std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
    if (lock.owns_lock()) {
        ensureOpen();
        if (m_fileHandle) {
            auto* f = static_cast<std::ofstream*>(m_fileHandle);
            *f << line;
            f->flush();
        }
    } else {
        // A previous writer is stuck holding the mutex (e.g. a hung thread
        // mid-write): append through a separate raw handle so logging can
        // never die with it.
        // BYPASS 分支必须与主写入走**同一份**文件名规则(logFileNameFor),
        // 否则这里会写出第二个日志文件,清理也认不出它。
        FILE* f = nullptr;
        const std::filesystem::path path =
            std::filesystem::path(utf8ToWide(m_logDir))
            / utf8ToWide(logFileNameFor(nowText(kLogTimeFormat)));
        _wfopen_s(&f, path.c_str(), L"ab");
        if (f) {
            const std::string bypass = nowText("%Y-%m-%d %H:%M:%S")
                                     + " | [BYPASS] | " + level + " | " + msg + "\n";
            fwrite(bypass.data(), 1, bypass.size(), f);
            fclose(f);
        }
    }
    // Mirror to stdout only when it is a real console. When stdout is a pipe
    // (e.g. launched under a capturing harness), a filled pipe buffer would
    // block fwrite forever while holding the logger mutex and kill all
    // logging for the session.
    static const DWORD stdoutType = GetFileType(GetStdHandle(STD_OUTPUT_HANDLE));
    if (stdoutType == FILE_TYPE_CHAR) {
        std::fwrite(line.data(), 1, line.size(), stdout);
        std::fflush(stdout);
    }
    } catch (...) {
        try {
            std::fprintf(stderr, "log failure (swallowed): %s | %s\n", level.c_str(), msg.c_str());
        } catch (...) {
        }
    }
}

void CCGSLLogger::debug(const std::string& msg) { write("DEBUG", msg); }
void CCGSLLogger::info(const std::string& msg) { write("INFO", msg); }
void CCGSLLogger::warning(const std::string& msg) { write("WARNING", msg); }
void CCGSLLogger::error(const std::string& msg) { write("ERROR", msg); }
void CCGSLLogger::critical(const std::string& msg) { write("CRITICAL", msg); }

} // namespace ccgsl
