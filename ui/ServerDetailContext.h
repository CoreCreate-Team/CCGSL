#pragma once

#include "core/CCGSLServerManager.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace ccgsl::ui {

class ServerDetailContext;
using ServerDetailContextPtr = std::shared_ptr<ServerDetailContext>;

struct ServerDetailSnapshot
{
    std::string name;
    uint64_t revision = 0;
    ServerInstanceToken token;
    std::weak_ptr<ServerDetailContext> owner;

    // Validation-only is for a UI completion. For IO retain acquireLease() until
    // IO completes; checking current() and releasing it before IO is not safe.
    bool current() const;
    ServerInstanceReadLease acquireLease() const;
};

class ServerDetailContext : public std::enable_shared_from_this<ServerDetailContext>
{
public:
    ServerDetailContext(std::string name, ServerInstanceToken token)
        : m_name(std::move(name)), m_token(std::move(token)) {}

    // UI thread ONLY. Workers capture this value before dispatch and must never
    // read the mutable name or create another snapshot on a worker thread.
    ServerDetailSnapshot snapshot()
    {
        return {m_name, m_revision.load(), m_token, shared_from_this()};
    }

    bool matches(const ServerDetailSnapshot& s) const
    {
        return m_valid.load() && s.token && s.token == m_token
            && s.revision == m_revision.load();
    }

    void invalidate()
    {
        m_valid.store(false);
        m_revision.fetch_add(1);
    }

    // UI thread, invoked only by the AppBus map/title transaction after the
    // manager has successfully moved the SAME entity token to newName.
    bool commitRename(const ServerDetailSnapshot& previous, const std::string& newName)
    {
        if (!matches(previous) || newName.empty()) return false;
        if (!CCGSLServerManager::instance().serverInstanceMatches(newName, previous.token)) return false;
        m_name = newName;
        m_revision.fetch_add(1);
        return true;
    }

private:
    std::string m_name;
    ServerInstanceToken m_token;
    std::atomic<uint64_t> m_revision{1};
    std::atomic<bool> m_valid{true};
};

inline ServerInstanceReadLease ServerDetailSnapshot::acquireLease() const
{
    const auto context = owner.lock();
    if (!context || !context->matches(*this)) return {};
    auto lease = CCGSLServerManager::instance().acquireServerInstance(name, token);
    if (!lease || !context->matches(*this)) return {};
    return lease;
}

inline bool ServerDetailSnapshot::current() const
{
    const auto context = owner.lock();
    return context && context->matches(*this)
        && CCGSLServerManager::instance().serverInstanceMatches(name, token)
        && context->matches(*this);
}

inline ServerDetailContextPtr makeServerDetailContext(const std::string& name)
{
    return std::make_shared<ServerDetailContext>(
        name, CCGSLServerManager::instance().serverInstanceToken(name));
}

inline json serverDetailConfig(const ServerDetailSnapshot& s)
{
    auto lease = s.acquireLease();
    return lease ? CCGSLServerManager::instance().readServerConfig(s.name) : json();
}

inline std::string serverDetailDirectory(const ServerDetailSnapshot& s)
{
    auto lease = s.acquireLease();
    return lease ? CCGSLServerManager::instance().serverDir(s.name) : std::string();
}

} // namespace ccgsl::ui
