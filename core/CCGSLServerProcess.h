/*
 * CCGSL - CoreCreateGameServerLauncher
 * Server process manager.
 */
#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

struct ServerInstanceIdentity;
using ServerInstanceToken = std::shared_ptr<const ServerInstanceIdentity>;

class CCGSLConPty;
class CCGSLServerErrorHandler;

struct RunningServer {
    // A retained identity distinguishes same-name restarts from this run.
    std::shared_ptr<const char> instanceIdentity = std::make_shared<const char>();
    ServerInstanceToken entityToken; // Manager entity captured before reading launch config.
    std::string name;
    std::unique_ptr<CCGSLConPty> conpty;
    std::string outputEncoding;
    std::unique_ptr<CCGSLServerErrorHandler> errorHandler;
    std::string pendingLine; // output line buffer
    bool stopTimerFired = false;

    bool bedrock = false;

    // Steam extensions
    bool steam = false;
    std::string appid;
    std::vector<std::string> stopCommands;
    std::string stopMethod; // stdin | ctrl_c
    // 每服务器「关闭命令」(服务器设置页可配,存 serverconfig/<name>/;
    // 空 = 未配置,由 stopServer 按默认 stop 或 egg 声明兜底)。
    std::string stopCommand;
    json startupDone;       // string or array of strings
    std::string rconHost = "127.0.0.1";
    int rconPort = 25575;
    std::string rconConfigFile;
    bool steamReadyLogged = false;
    bool startupNotified = false; // Java servers: "Done!" / help prompt seen
    bool expectExit = false; // user-initiated stop in progress

    // Rolling output buffer (<= 64KB) for AI analysis / log view.
    std::wstring outputBuffer;

    // Coalesced UI emission (flood throttling): pending text + last emit time.
    std::wstring pendingEmit;
    std::chrono::steady_clock::time_point lastEmit;

    // Online players parsed from the server output.
    std::set<std::wstring> players;
};

class CCGSLServerProcess
{
public:
    static CCGSLServerProcess& instance();

    bool isRunning(const std::string& name) const;
    std::string startServer(const std::string& name);
    std::string stopServer(const std::string& name);
    void killServer(const std::string& name);
    // mode: 0=自动(默认,有 RCON 配置走 RCON 否则终端),1=强制 RCON,2=传统终端输入。
    void sendCommand(const std::string& name, const std::string& command, int mode = 0);
    // RCON 结果/错误回显到对应服务器终端(RCON 后台线程回调)。
    void emitRconResult(const std::string& name, const std::wstring& text);
    std::vector<std::string> runningServers() const;
    int64_t serverPid(const std::string& name) const;
    std::wstring serverLogBuffer(const std::string& name) const;
    std::vector<std::wstring> onlinePlayers(const std::string& name) const;

    // Event callbacks (fired from the polling thread; marshal in the UI layer).
    using StateCallback = std::function<void(const std::string& name, bool running)>;
    using OutputCallback = std::function<void(const std::string& name, const std::wstring& text)>;
    using QualifiedOutputCallback = std::function<void(const std::string&, const std::wstring&, const ServerInstanceToken&)>;
    using ErrorCallback = std::function<void(const std::string& name, const std::wstring& message)>;
    // 异常崩溃(非用户停止且退出码非 0)回调:name 为服务器名,detail 为
    // 退出码与错误摘要(供 UI 弹「是否 AI 协助排查」)。
    using CrashCallback = std::function<void(const std::string& name, const std::string& detail)>;
    void setStateCallback(StateCallback cb) { m_stateCb = std::move(cb); }
    void setOutputCallback(OutputCallback cb) { m_outputCb = std::move(cb); }
    void setErrorCallback(ErrorCallback cb) { m_errorCb = std::move(cb); }
    void setCrashCallback(CrashCallback cb) { m_crashCb = std::move(cb); }
    // Multiple-listener variants (scheduler etc. can subscribe without
    // displacing the UI's callback).
    void addOutputListener(OutputCallback cb);
    // Only actual RunningServer output carries entity identity. RCON/UI hints do not.
    void addQualifiedOutputListener(QualifiedOutputCallback cb);
    void addStateListener(StateCallback cb);
    void addErrorListener(ErrorCallback cb);

private:
    CCGSLServerProcess();
    ~CCGSLServerProcess();

    void pollLoopOnce();
    // 处理单个服务器的一批输出:节流上屏、Steam/Java 启动完成探测、
    // 错误解释。
    void processServerOutput(RunningServer& rs, const std::wstring& text);
    void cleanup(const std::string& name);
    std::string startSteam(const std::string& name, const json& cfg, const ServerInstanceToken& entityToken);
    // EXE/BAT 统一开服:可执行程序直接经 ConPTY 启动。
    std::string startGenericProgram(const std::string& name, const json& cfgJson, const std::string& ext,
                                    const ServerInstanceToken& entityToken);
    // ConPTY 优先、失败回退 PlainPipe 的统一启动(三处 start* 共用);
    // 失败返回 nullptr 且 err 填原因。
    std::unique_ptr<CCGSLConPty> startConpty(const std::vector<std::wstring>& command,
                                             const std::string& cwd, std::string& err);
    bool isStopCommand(const std::string& command) const;
    void emitState(const std::string& name, bool running);
    void emitOutput(const std::string& name, const std::wstring& text);
    void emitQualifiedOutput(const std::string& name, const std::wstring& text,
                             const ServerInstanceToken& entityToken);
    void emitError(const std::string& name, const std::wstring& text);

    // Recursive: stopServer holds the lock while calling sendCommand /
    // the emit* helpers, which also lock (classic deadlock otherwise).
    mutable std::recursive_mutex m_mutex;
    std::map<std::string, RunningServer> m_servers;
    std::thread m_pollThread;
    std::atomic<bool> m_stop{ false };

    StateCallback m_stateCb;
    OutputCallback m_outputCb;
    ErrorCallback m_errorCb;
    CrashCallback m_crashCb;

    std::mutex m_listenerMutex;
    std::vector<OutputCallback> m_outputListeners;
    std::vector<QualifiedOutputCallback> m_qualifiedOutputListeners;
    std::vector<StateCallback> m_stateListeners;
    std::vector<ErrorCallback> m_errorListeners;
};

} // namespace ccgsl
