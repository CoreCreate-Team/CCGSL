#pragma once

#include <mutex>

namespace ccgsl {

class UpdateStaging
{
public:
    bool tryBegin()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_updateActive) {
            return false;
        }
        m_updateActive = true;
        m_canCleanPreviousUpdate = false;
        return true;
    }

    void failed()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_updateActive = false;
    }

    // The decision and removal share a lock with tryBegin. Once a new update
    // claims staging, the startup cleaner stays disarmed, even after a failure.
    template <typename Remove>
    bool finishPreviousUpdateCleanup(Remove remove)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return !m_canCleanPreviousUpdate || remove();
    }

private:
    std::mutex m_mutex;
    bool m_updateActive = false;
    bool m_canCleanPreviousUpdate = true;
};

} // namespace ccgsl
