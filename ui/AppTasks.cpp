#include "pch.h"
#include "AppTasks.h"

#include "AppBus.h"

#include <algorithm>

namespace ccgsl {

AppTasks& AppTasks::instance()
{
    static AppTasks tasks;
    return tasks;
}

std::string AppTasks::beginTask(const std::string& kind, const std::string& title,
                                const std::string& serverName)
{
    std::string id;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        BackgroundTask t;
        t.id = "t" + std::to_string(m_seq++);
        t.kind = kind;
        t.title = title;
        t.serverName = serverName;
        m_tasks[t.id] = t;
        id = t.id;
    }
    fireChanged();
    return id;
}

void AppTasks::endTask(const std::string& id)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_tasks.find(id);
        if (it == m_tasks.end()) {
            return;
        }
        it->second.active = false;
    }
    fireChanged();
}

void AppTasks::removeTask(const std::string& id)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_tasks.erase(id);
    }
    fireChanged();
}

void AppTasks::updateTask(const std::string& id, double progress, const std::wstring& status)
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_tasks.find(id);
        if (it == m_tasks.end()) {
            return;
        }
        // 进度按 1% 粒度去重,避免高频 fireChanged 打爆 UI 队列。
        const int oldPct = static_cast<int>(it->second.progress);
        const int newPct = static_cast<int>(progress);
        if (newPct != oldPct || status != it->second.status) {
            it->second.progress = progress;
            it->second.status = status;
            changed = true;
        }
    }
    if (changed) {
        fireChanged();
    }
}

void AppTasks::setTaskCancel(const std::string& id, std::function<void()> cancel)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_tasks.find(id);
        if (it == m_tasks.end()) {
            return;
        }
        it->second.cancel = std::move(cancel);
    }
    fireChanged();
}

int AppTasks::taskCount() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    int n = 0;
    for (const auto& [id, t] : m_tasks) {
        if (t.active) {
            ++n;
        }
    }
    return n;
}

std::vector<AppTasks::BackgroundTask> AppTasks::taskSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<BackgroundTask> out;
    out.reserve(m_tasks.size());
    for (const auto& [id, t] : m_tasks) {
        out.push_back(t);
    }
    return out;
}

uint64_t AppTasks::addListener(VoidListener cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const uint64_t token = m_token++;
    m_listeners.push_back({ token, std::move(cb) });
    return token;
}

void AppTasks::removeListener(uint64_t token)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_listeners.erase(std::remove_if(m_listeners.begin(), m_listeners.end(),
                                     [token](const Entry& e) { return e.token == token; }),
                      m_listeners.end());
}

void AppTasks::fireChanged()
{
    AppBus::instance().dispatch([]() {
        std::vector<Entry> listeners;
        {
            std::lock_guard<std::mutex> lock(instance().m_mutex);
            listeners = instance().m_listeners;
        }
        for (const auto& e : listeners) {
            if (e.cb) {
                e.cb();
            }
        }
    });
}

} // namespace ccgsl
