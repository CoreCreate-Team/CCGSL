/*
 * CCGSL - CoreCreateGameServerLauncher
 * 服务器事件扇出(输出/错误/状态/服务器列表变更):从 AppBus 拆出的独立
 * 职责——监听器注册与触发。fire* 经 AppBus::dispatch 派发到 UI 线程,
 * 回调在锁外调用(监听器内部可能再走 dispatch/fire*,持锁会死锁)。
 */
#pragma once

#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace ccgsl {

class AppEvents
{
public:
    static AppEvents& instance();

    using OutputListener = std::function<void(const std::string& name, const std::wstring& text)>;
    using ErrorListener = std::function<void(const std::string& name, const std::wstring& text)>;
    using StateListener = std::function<void(const std::string& name, bool running)>;
    using CrashListener = std::function<void(const std::string& name, const std::string& detail)>;
    using VoidListener = std::function<void()>;

    uint64_t addOutputListener(OutputListener cb);
    void removeOutputListener(uint64_t token);
    uint64_t addErrorListener(ErrorListener cb);
    void removeErrorListener(uint64_t token);
    uint64_t addStateListener(StateListener cb);
    void removeStateListener(uint64_t token);
    uint64_t addCrashListener(CrashListener cb);
    void removeCrashListener(uint64_t token);
    uint64_t addServersChangedListener(VoidListener cb);
    void removeServersChangedListener(uint64_t token);

    void fireServerOutput(const std::string& name, const std::wstring& text);
    void fireServerError(const std::string& name, const std::wstring& text);
    void fireServerState(const std::string& name, bool running);
    void fireServerCrash(const std::string& name, const std::string& detail);
    void fireServersChanged();

private:
    AppEvents() = default;

    mutable std::mutex m_mutex;
    struct OutputEntry { uint64_t token; OutputListener cb; };
    struct ErrorEntry { uint64_t token; ErrorListener cb; };
    struct StateEntry { uint64_t token; StateListener cb; };
    struct CrashEntry { uint64_t token; CrashListener cb; };
    struct VoidEntry { uint64_t token; VoidListener cb; };
    std::vector<OutputEntry> m_outputListeners;
    std::vector<ErrorEntry> m_errorListeners;
    std::vector<StateEntry> m_stateListeners;
    std::vector<CrashEntry> m_crashListeners;
    std::vector<VoidEntry> m_voidListeners;
    uint64_t m_nextToken = 1;
};

} // namespace ccgsl
