#pragma once

#include <algorithm>
#include <climits>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif

namespace ccgsl {
namespace deploymentReservationDetail {
namespace fs = std::filesystem;

inline bool canonicalPath(const fs::path& input, fs::path& result, std::string& error)
{
    if (input.empty()) { error = "无法确认部署目录，未修改服务器。"; return false; }
    try {
        std::error_code ec;
        const auto absolute = fs::absolute(input, ec);
        if (ec) { error = "无法确认部署目录，未修改服务器。"; return false; }
        auto value = fs::weakly_canonical(absolute, ec).lexically_normal();
        if (ec || value.empty() || !value.is_absolute()) {
            error = "无法确认部署目录，未修改服务器。"; return false;
        }
#ifdef _WIN32
        // Canonical keys do not distinguish ordinary and extended drive/UNC
        // spellings. Device namespaces are not filesystem install targets.
        auto native = value.native();
        if (native.rfind(L"\\\\?\\UNC\\", 0) == 0) native = L"\\\\" + native.substr(8);
        else if (native.rfind(L"\\\\?\\", 0) == 0 && native.size() > 6 && native[5] == L':') native = native.substr(4);
        else if (native.rfind(L"\\\\?\\", 0) == 0 || native.rfind(L"\\\\.\\", 0) == 0) {
            error = "无法确认部署目录，未修改服务器。"; return false;
        }
        value = fs::path(native);
#endif
        while (value.has_relative_path() && value.filename().empty()) value = value.parent_path();
        result = std::move(value);
        return true;
    } catch (...) { error = "无法确认部署目录，未修改服务器。"; return false; }
}

inline bool componentEqual(const fs::path& a, const fs::path& b)
{
#ifdef _WIN32
    const auto& x = a.native(); const auto& y = b.native();
    return x.size() <= static_cast<std::size_t>(INT_MAX) && y.size() <= static_cast<std::size_t>(INT_MAX)
        && CompareStringOrdinal(x.c_str(), static_cast<int>(x.size()),
                                y.c_str(), static_cast<int>(y.size()), TRUE) == CSTR_EQUAL;
#else
    return a == b;
#endif
}

inline bool containsPath(const fs::path& parent, const fs::path& child)
{
    auto a = parent.begin(), b = child.begin();
    for (; a != parent.end(); ++a, ++b) {
        if (b == child.end() || !componentEqual(*a, *b)) return false;
    }
    return true;
}

inline bool pathsOverlap(const fs::path& a, const fs::path& b)
{
    return containsPath(a, b) || containsPath(b, a);
}

struct Record {
    std::string name;
    std::shared_ptr<const void> entity;
    fs::path path;
};
struct State {
    std::mutex mutex;
    std::vector<std::shared_ptr<Record>> records;
};
} // namespace deploymentReservationDetail

class DeploymentWriterReservations;

// This handle holds no Manager/lifecycle lock while deployment runs. Dropping
// it without full quiescence deliberately leaves the reservation quarantined.
// No persistent UUID or filesystem state is introduced.
class DeploymentWriterReservation {
public:
    DeploymentWriterReservation() = default;
    DeploymentWriterReservation(DeploymentWriterReservation&&) = default;
    DeploymentWriterReservation& operator=(DeploymentWriterReservation&&) = default;
    DeploymentWriterReservation(const DeploymentWriterReservation&) = delete;
    DeploymentWriterReservation& operator=(const DeploymentWriterReservation&) = delete;
    explicit operator bool() const noexcept { return m_state && m_record; }

    // confirmed means ALL local writer IO has finished, future launches are
    // sealed/stopped, no launch is pending, and the entire owned child tree is
    // proven empty. Root-process exit or a momentary job count of zero alone
    // is not sufficient. Only the deployment worker may make this assertion.
    bool releaseAfterQuiescence(bool confirmed) noexcept
    {
        if (!confirmed || !m_state || !m_record) return false;
        try {
            const auto state = m_state;
            std::lock_guard<std::mutex> lock(state->mutex);
            auto& records = state->records;
            const auto it = std::find(records.begin(), records.end(), m_record);
            if (it == records.end()) return false;
            records.erase(it);
            m_record.reset();
            m_state.reset();
            return true;
        } catch (...) { return false; }
    }

private:
    friend class DeploymentWriterReservations;
    std::shared_ptr<deploymentReservationDetail::State> m_state;
    std::shared_ptr<deploymentReservationDetail::Record> m_record;
};

class DeploymentWriterReservations {
public:
    DeploymentWriterReservations() : m_state(std::make_shared<deploymentReservationDetail::State>()) {}
    DeploymentWriterReservations(const DeploymentWriterReservations&) = delete;
    DeploymentWriterReservations& operator=(const DeploymentWriterReservations&) = delete;

    // Caller must hold the short Manager lifecycle/list transaction while
    // validating the exact entity and publishing this claim. No callbacks or
    // Manager locks are taken internally; lock order ends at this mutex.
    DeploymentWriterReservation reserve(const std::string& name,
        const std::shared_ptr<const void>& entity, const std::filesystem::path& path,
        std::string& error)
    {
        error.clear();
        std::filesystem::path canonical;
        if (name.empty() || !entity) { error = "服务器登记已变化，未开始部署。"; return {}; }
        if (!deploymentReservationDetail::canonicalPath(path, canonical, error)) return {};
        std::lock_guard<std::mutex> lock(m_state->mutex);
        for (const auto& record : m_state->records) {
            if (record->name == name || record->entity == entity
                || deploymentReservationDetail::pathsOverlap(record->path, canonical)) {
                error = "服务器或目录正在部署，请等待部署完全结束后重试。"; return {};
            }
        }
        auto record = std::make_shared<deploymentReservationDetail::Record>();
        record->name = name; record->entity = entity; record->path = std::move(canonical);
        m_state->records.push_back(record);
        DeploymentWriterReservation result;
        result.m_state = m_state; result.m_record = std::move(record);
        return result;
    }

    // Same transaction discipline as reserve. Invalid/unresolvable paths fail
    // closed for this mutation only, without blocking unrelated entities.
    std::string mutationError(const std::string& name, const std::filesystem::path& path) const
    {
        std::string error;
        std::filesystem::path canonical;
        if (!deploymentReservationDetail::canonicalPath(path, canonical, error)) return error;
        std::lock_guard<std::mutex> lock(m_state->mutex);
        for (const auto& record : m_state->records) {
            if (record->name == name || deploymentReservationDetail::pathsOverlap(record->path, canonical))
                return "服务器或目录正在部署，请等待部署完全结束后重试。";
        }
        return {};
    }
private:
    std::shared_ptr<deploymentReservationDetail::State> m_state;
};
} // namespace ccgsl
