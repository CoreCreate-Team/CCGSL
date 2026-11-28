#pragma once

#include "CCGSLCloudProvisionPolicy.h"
#include <atomic>
#include <functional>
#include <memory>

namespace ccgsl::java_install {

// One GUI installation across page instances. The lease stays alive through
// resolution, download, extraction, verification and final registration.
class Operation {
public:
    static std::shared_ptr<Operation> begin()
    {
        bool expected = false;
        if (!busy().compare_exchange_strong(expected, true)) return {};
        try { return std::shared_ptr<Operation>(new Operation); }
        catch (...) { busy() = false; throw; }
    }
    ~Operation() { finish(); }
    bool requestCancel()
    {
        int expected = Running;
        return m_stage.compare_exchange_strong(expected, Canceled);
    }
    bool canceled() const { return m_stage.load() == Canceled; }
    bool committing() const { return m_stage.load() == Committing; }
    bool beginCommit()
    {
        int expected = Running;
        return m_stage.compare_exchange_strong(expected, Committing);
    }
    void finish()
    {
        if (m_owned.exchange(false)) { m_stage = Finished; busy() = false; }
    }
private:
    enum { Running, Canceled, Committing, Finished };
    Operation() = default;
    static std::atomic<bool>& busy() { static std::atomic<bool> value{false}; return value; }
    std::atomic<int> m_stage{Running};
    std::atomic<bool> m_owned{true};
};

enum class FinalizeResult { Ready, Canceled, WrongMajor, RegistrationFailed, EnvironmentFailed };

inline FinalizeResult finalize(Operation& operation, int requestedMajor, int actualMajor,
                               const std::function<bool()>& registerRuntime,
                               const std::function<bool()>& configureEnvironment)
{
    if (operation.canceled()) return FinalizeResult::Canceled;
    if (!cloud::provisionJavaMajorMatches(requestedMajor, actualMajor)) return FinalizeResult::WrongMajor;
    // Cancellation wins before this short commit, or commit wins and the
    // cancel button no longer claims that registration/configuration stopped.
    if (!operation.beginCommit()) return FinalizeResult::Canceled;
    if (!registerRuntime()) return FinalizeResult::RegistrationFailed;
    return configureEnvironment() ? FinalizeResult::Ready : FinalizeResult::EnvironmentFailed;
}

} // namespace ccgsl::java_install
