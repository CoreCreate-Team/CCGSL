/*
 * CCGSL - CoreCreateGameServerLauncher
 * Logger. "{time} | {level} | {message}", hourly rotation, 14-day retention,
 * level DEBUG, utf-8, stdout mirror.
 */
#pragma once

#include <mutex>
#include <string>

namespace ccgsl {

class CCGSLLogger
{
public:
    static CCGSLLogger& instance();

    void init(const std::string& logDir);

    // 开发模式开关:关闭时不写任何日志文件/不镜像 stdout(仅当
    // 未初始化时保留 stderr 兜底)。由设置页「开发模式」控制。
    void setEnabled(bool enabled);
    bool enabled() const;

    void debug(const std::string& msg);
    void info(const std::string& msg);
    void warning(const std::string& msg);
    void error(const std::string& msg);
    void critical(const std::string& msg);

private:
    CCGSLLogger() = default;
    void ensureOpen();
    void write(const std::string& level, const std::string& msg);

    std::mutex m_mutex;
    std::string m_logDir;
    std::string m_currentHour;
    bool m_inited = false;
    bool m_enabled = false;
    void* m_fileHandle = nullptr; // std::ofstream*
};

#define CCGSL_LOG_DEBUG(msg)   ::ccgsl::CCGSLLogger::instance().debug(msg)
#define CCGSL_LOG_INFO(msg)    ::ccgsl::CCGSLLogger::instance().info(msg)
#define CCGSL_LOG_WARNING(msg) ::ccgsl::CCGSLLogger::instance().warning(msg)
#define CCGSL_LOG_ERROR(msg)   ::ccgsl::CCGSLLogger::instance().error(msg)
#define CCGSL_LOG_CRITICAL(msg) ::ccgsl::CCGSLLogger::instance().critical(msg)

} // namespace ccgsl
