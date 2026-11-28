/*
 * CCGSL - CoreCreateGameServerLauncher
 * Source RCON client. Binary packet protocol, auth + command, Palworld command case
 * normalization, PalWorldSettings.ini RCON parsing/auto-enable.
 */
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace ccgsl {

// RCON 连接信息:host + port + password 三个值永远同行(只能一起从配置解析出来、
// 一起用于连接)。旧实现把它当 std::vector<std::string> 按 {host, "port", password}
// 下标传递(F-244):成功与否靠 size()==3,端口是字符串且每个调用点各自 stoi,
// 顺序就是契约。现在是一个具名值对象(端口是 int),"有没有解析出来"由
// std::optional 表达(取代"空 vector / 三元素 vector")。
struct RconEndpoint
{
    std::string host;
    int port = 0;
    std::string password;
};

class CCGSLRconClient
{
public:
    static CCGSLRconClient& instance();

    // Async send (background thread, 30x1s retry); result via callbacks.
    void sendCommand(const RconEndpoint& target, const std::string& command);

    // Blocking send; empty body + non-empty error on failure.
    static std::string sendSync(const RconEndpoint& target, const std::string& command,
                                std::string* error);

    static std::string normalizeRconCommand(const std::string& command);

    // ini 文本里 RCON 已启用 → 连接信息;否则 nullopt。
    static std::optional<RconEndpoint> parsePalworldRcon(const std::string& iniText,
                                                         const std::string& host, int defaultPort);

    // Ensures RCON is enabled in <workingDir>/<configFile>; 返回可用的连接信息。
    static std::optional<RconEndpoint> ensurePalworldRcon(const std::string& workingDir,
                                                          const std::string& configFile,
                                                          const std::string& host, int defaultPort);

    using ResultCallback = std::function<void(const std::string& command, const std::string& body)>;
    using ErrorCallback = std::function<void(const std::string& command, const std::string& error)>;
    void setResultCallback(ResultCallback cb) { m_resultCb = std::move(cb); }
    void setErrorCallback(ErrorCallback cb) { m_errorCb = std::move(cb); }

private:
    CCGSLRconClient() = default;

    ResultCallback m_resultCb;
    ErrorCallback m_errorCb;
};

} // namespace ccgsl
