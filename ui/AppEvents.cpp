#include "pch.h"
#include "AppEvents.h"

#include "AppBus.h"

#include <algorithm>

namespace ccgsl {

AppEvents& AppEvents::instance()
{
    static AppEvents events;
    return events;
}

uint64_t AppEvents::addOutputListener(OutputListener cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const uint64_t token = m_nextToken++;
    m_outputListeners.push_back({token, std::move(cb)});
    return token;
}

void AppEvents::removeOutputListener(uint64_t token)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::erase_if(m_outputListeners, [token](const OutputEntry& e) { return e.token == token; });
}

uint64_t AppEvents::addErrorListener(ErrorListener cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const uint64_t token = m_nextToken++;
    m_errorListeners.push_back({token, std::move(cb)});
    return token;
}

void AppEvents::removeErrorListener(uint64_t token)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::erase_if(m_errorListeners, [token](const ErrorEntry& e) { return e.token == token; });
}

uint64_t AppEvents::addStateListener(StateListener cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const uint64_t token = m_nextToken++;
    m_stateListeners.push_back({token, std::move(cb)});
    return token;
}

void AppEvents::removeStateListener(uint64_t token)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::erase_if(m_stateListeners, [token](const StateEntry& e) { return e.token == token; });
}

uint64_t AppEvents::addCrashListener(CrashListener cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const uint64_t token = m_nextToken++;
    m_crashListeners.push_back({token, std::move(cb)});
    return token;
}

void AppEvents::removeCrashListener(uint64_t token)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::erase_if(m_crashListeners, [token](const CrashEntry& e) { return e.token == token; });
}

uint64_t AppEvents::addServersChangedListener(VoidListener cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const uint64_t token = m_nextToken++;
    m_voidListeners.push_back({token, std::move(cb)});
    return token;
}

void AppEvents::removeServersChangedListener(uint64_t token)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::erase_if(m_voidListeners, [token](const VoidEntry& e) { return e.token == token; });
}

void AppEvents::fireServerOutput(const std::string& name, const std::wstring& text)
{
    if (AppBus::instance().dispatchSaturated()) {
        // UI thread saturated: drop this batch. The console page
        // backfills from the server's rolling output buffer when opened.
        return;
    }
    AppBus::instance().dispatch([name, text]() {
        // 回调必须在锁外调用:监听器内部可能再走 dispatch/fire*,
        // 持锁调用会导致同线程重复加锁(resource deadlock)。
        std::vector<OutputEntry> listeners;
        {
            std::lock_guard<std::mutex> lock(instance().m_mutex);
            listeners = instance().m_outputListeners;
        }
        for (const auto& e : listeners) {
            if (e.cb) {
                e.cb(name, text);
            }
        }
    });
}

void AppEvents::fireServerError(const std::string& name, const std::wstring& text)
{
    AppBus::instance().dispatch([name, text]() {
        std::vector<ErrorEntry> listeners;
        {
            std::lock_guard<std::mutex> lock(instance().m_mutex);
            listeners = instance().m_errorListeners;
        }
        for (const auto& e : listeners) {
            if (e.cb) {
                e.cb(name, text);
            }
        }
    });
}

void AppEvents::fireServerState(const std::string& name, bool running)
{
    AppBus::instance().dispatch([name, running]() {
        std::vector<StateEntry> listeners;
        {
            std::lock_guard<std::mutex> lock(instance().m_mutex);
            listeners = instance().m_stateListeners;
        }
        for (const auto& e : listeners) {
            if (e.cb) {
                e.cb(name, running);
            }
        }
    });
}

void AppEvents::fireServerCrash(const std::string& name, const std::string& detail)
{
    AppBus::instance().dispatch([name, detail]() {
        std::vector<CrashEntry> listeners;
        {
            std::lock_guard<std::mutex> lock(instance().m_mutex);
            listeners = instance().m_crashListeners;
        }
        for (const auto& e : listeners) {
            if (e.cb) {
                e.cb(name, detail);
            }
        }
    });
}

void AppEvents::fireServersChanged()
{
    AppBus::instance().dispatch([]() {
        std::vector<VoidEntry> listeners;
        {
            std::lock_guard<std::mutex> lock(instance().m_mutex);
            listeners = instance().m_voidListeners;
        }
        for (const auto& e : listeners) {
            if (e.cb) {
                e.cb();
            }
        }
    });
}

} // namespace ccgsl
