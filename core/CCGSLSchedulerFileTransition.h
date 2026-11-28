#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
#include "nlohmann/json.hpp"
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/stdio.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

namespace ccgsl::scheduler_files {
namespace fs = std::filesystem;
struct Roots { fs::path canonical; fs::path legacy; fs::path servers; };

// Caller owns Manager's lifecycle/list transaction. This class has no hidden
// destructor IO: every failed outer transaction explicitly calls rollback.
class SchedulerFileTransition {
public:
    explicit SchedulerFileTransition(Roots roots) : m_roots(std::move(roots)) {}
    bool retire(const fs::path& name, std::string& error)
    {
        if (!begin(name, error)) return false;
        for (const auto& path : paths(name)) if (!archive(path, name, error)) return failed(error);
        return true;
    }
    bool migrate(const fs::path& oldName, const fs::path& newName, std::string& error)
    {
        if (!begin(oldName, error) || !validName(newName)) return reject(error, "任务归档名称无效，未修改任务。");
        if (!checkAll(newName, error)) return false;
        // Preserve readTasks priority exactly: empty raw content falls through;
        // the first nonempty file never falls through merely because JSON is bad.
        std::string effective;
        for (const auto& path : paths(oldName)) {
            bool exists = false;
            if (!inspect(path, exists, error)) return false;
            if (!exists) continue;
            std::string raw;
            if (!read(path, raw, error)) return false;
            if (raw.empty()) continue;
            const auto parsed = nlohmann::json::parse(raw, nullptr, false);
            if (!parsed.is_object() || !parsed.contains("tasks") || !parsed["tasks"].is_array())
                return reject(error, "优先任务配置无效，未改名；原文件已保留，请先修复任务配置。");
            effective = std::move(raw);
            break;
        }
        for (const auto& path : paths(newName)) if (!archive(path, newName, error)) return failed(error);
        for (const auto& path : paths(oldName)) if (!archive(path, oldName, error)) return failed(error);
        if (!effective.empty() && !publish(newName, effective, error)) return failed(error);
        return true;
    }
    bool rollback(std::string& error)
    {
        if (m_committed) return reject(error, "任务归档已经提交，不能自动回退。");
        if (!m_pending.empty()) {
            if (!archiveArtifact(m_pending, m_newName, error)) return false;
            m_pending.clear();
        }
        if (!m_published.empty()) {
            bool exists = false;
            if (!inspect(m_published, exists, error)) return false;
            if (exists) {
                std::string current;
                if (!read(m_published, current, error)) return false;
                if (current != m_publishedBytes)
                    return reject(error, "新任务文件已被其他操作修改，未覆盖；原始归档已保留。");
                if (!archiveArtifact(m_published, m_newName, error)) return false;
            }
            m_published.clear();
        }
        while (!m_moves.empty()) {
            const auto move = m_moves.back();
            bool exists = false;
            if (!inspect(move.archive, exists, error) || !exists)
                return reject(error, "任务归档不可安全读取，回退未完成；归档已保留。");
            if (!safeParents(move.original, error)) return false;
            std::error_code ec;
            fs::create_directories(move.original.parent_path(), ec);
            if (ec || !safeParents(move.original, error)) return reject(error, "无法恢复任务目录，归档已保留。");
            if (!renameNoReplace(move.archive, move.original, ec))
                return reject(error, "原任务位置已存在或无法恢复，未覆盖；归档已保留。");
            m_moves.pop_back();
        }
        return true;
    }
    void commit() noexcept { m_committed = true; m_moves.clear(); m_pending.clear(); m_published.clear(); }
    ~SchedulerFileTransition() = default;
    SchedulerFileTransition(const SchedulerFileTransition&) = delete;
    SchedulerFileTransition& operator=(const SchedulerFileTransition&) = delete;

private:
    struct Move { fs::path original, archive; };
    static constexpr std::uintmax_t kMaxTaskBytes = 4 * 1024 * 1024;
    Roots m_roots;
    std::vector<Move> m_moves;
    fs::path m_pending, m_published, m_newName;
    std::string m_publishedBytes;
    bool m_used = false, m_committed = false;
    static bool reject(std::string& error, const char* message) { error = message; return false; }
    static std::string bytes(const fs::path& p)
    {
        const auto raw = p.u8string();
        return {reinterpret_cast<const char*>(raw.data()), raw.size()};
    }
    static bool validName(const fs::path& name)
    {
        if (name.empty() || name.is_absolute() || name.has_parent_path()) return false;
        auto s = bytes(name);
        if (s.empty() || s == "." || s == ".." || s.back() == '.' || s.back() == ' ') return false;
        for (unsigned char c : s) if (c < 32 || c == 127 || std::string("<>:\"/\\|?*").find(static_cast<char>(c)) != std::string::npos) return false;
        for (auto& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        s = s.substr(0, s.find('.'));
        if (s == "con" || s == "prn" || s == "aux" || s == "nul") return false;
        return !(s.size() == 4 && (s.substr(0, 3) == "com" || s.substr(0, 3) == "lpt") && s[3] >= '1' && s[3] <= '9');
    }
    static bool safeParents(const fs::path& value, std::string& error)
    {
        std::error_code ec;
        auto p = fs::absolute(value, ec).lexically_normal();
        if (ec) return reject(error, "任务路径无法解析，未修改任务。");
        while (!p.empty()) {
#ifdef _WIN32
            const auto attributes = GetFileAttributesW(p.c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
                return reject(error, "任务路径包含链接或重解析点，未修改任务。");
#endif
            const auto status = fs::symlink_status(p, ec);
            if (ec && ec != std::errc::no_such_file_or_directory) return reject(error, "任务路径无法检查，未修改任务。");
            ec.clear();
            if (fs::is_symlink(status)) return reject(error, "任务路径包含链接，未修改任务。");
            const auto parent = p.parent_path();
            if (parent == p) break;
            p = parent;
        }
        return true;
    }
    static bool inspect(const fs::path& path, bool& exists, std::string& error)
    {
        exists = false;
        if (!safeParents(path, error)) return false;
        std::error_code ec;
        const auto status = fs::symlink_status(path, ec);
        if (ec == std::errc::no_such_file_or_directory || status.type() == fs::file_type::not_found) return true;
        if (ec || !fs::is_regular_file(status)) return reject(error, "任务配置不是可安全归档的普通文件，未修改任务。");
        exists = true;
        return true;
    }
    std::array<fs::path, 3> paths(const fs::path& name) const
    {
        return {m_roots.canonical / name / "scheduler_config.json", m_roots.legacy / name / "scheduler_config.json", m_roots.servers / name / "scheduler_config.json"};
    }
    bool checkAll(const fs::path& name, std::string& error) const
    {
        for (const auto& path : paths(name)) { bool exists = false; if (!inspect(path, exists, error)) return false; }
        return true;
    }
    bool begin(const fs::path& name, std::string& error)
    {
        error.clear();
        if (m_used || m_committed || !validName(name)) return reject(error, "任务归档名称或事务状态无效，未修改任务。");
        m_used = true;
        std::error_code ec;
        for (auto* root : {&m_roots.canonical, &m_roots.legacy, &m_roots.servers}) {
            if (root->empty()) return reject(error, "任务归档根目录无效，未修改任务。");
            *root = fs::absolute(*root, ec).lexically_normal();
            if (ec) return reject(error, "任务归档根目录无法解析，未修改任务。");
            if (!safeParents(*root, error)) return false;
        }
        return checkAll(name, error);
    }
    static std::string nonce()
    {
        static std::atomic<unsigned long long> seq{0};
        return std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(++seq);
    }
    static bool renameNoReplace(const fs::path& from, const fs::path& to, std::error_code& ec)
    {
#ifdef _WIN32
        if (MoveFileExW(from.c_str(), to.c_str(), 0)) { ec.clear(); return true; }
        ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
#elif defined(__APPLE__)
        if (::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0) { ec.clear(); return true; }
        ec = std::error_code(errno, std::generic_category());
#elif defined(__linux__) && defined(SYS_renameat2)
        if (::syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), 1U) == 0) { ec.clear(); return true; }
        ec = std::error_code(errno, std::generic_category());
#else
        (void)from; (void)to; ec = std::make_error_code(std::errc::operation_not_supported);
#endif
        return false;
    }
    static bool read(const fs::path& path, std::string& raw, std::string& error)
    {
        std::error_code ec; const auto size = fs::file_size(path, ec);
        if (ec || size > kMaxTaskBytes) return reject(error, "任务配置无法读取或超过大小限制，未修改任务。");
        std::ifstream stream(path, std::ios::binary);
        if (!stream) return reject(error, "任务配置无法读取，未修改任务。");
        raw.assign(static_cast<size_t>(size), '\0');
        if (size) stream.read(raw.data(), static_cast<std::streamsize>(size));
        if (!stream || stream.peek() != std::char_traits<char>::eof()) return reject(error, "任务配置读取期间发生变化，未修改任务。");
        return true;
    }
    fs::path archiveName(const fs::path& root, const fs::path& name) const
    {
        auto leaf = name; leaf += ".scheduler-archive-" + nonce() + ".json"; return root / leaf;
    }
    bool moveToArchive(const fs::path& from, const fs::path& name, fs::path& destination, std::string& error)
    {
        for (int attempt = 0; attempt < 32; ++attempt) {
            const auto target = archiveName(from.parent_path().parent_path(), name);
            if (!safeParents(target, error)) return false;
            std::error_code ec;
            if (renameNoReplace(from, target, ec)) { destination = target; return true; }
            bool exists = false;
            if (!inspect(target, exists, error)) return false;
            if (!exists) return reject(error, "任务文件无法安全归档，未覆盖其他文件。");
        }
        return reject(error, "无法分配独立任务归档名称，未覆盖已有文件。");
    }
    bool archive(const fs::path& path, const fs::path& name, std::string& error)
    {
        bool exists = false; if (!inspect(path, exists, error)) return false;
        if (!exists) return true;
        fs::path destination;
        if (!moveToArchive(path, name, destination, error)) return false;
        m_moves.push_back({path, destination}); return true;
    }
    bool archiveArtifact(const fs::path& path, const fs::path& name, std::string& error)
    {
        bool exists = false; if (!inspect(path, exists, error)) return false;
        if (!exists) return true;
        fs::path destination; return moveToArchive(path, name, destination, error);
    }
    static bool writeNew(const fs::path& path, const std::string& raw, bool& created)
    {
        created = false;
#ifdef _WIN32
        const auto handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return false;
        created = true; DWORD written = 0;
        const bool ok = WriteFile(handle, raw.data(), static_cast<DWORD>(raw.size()), &written, nullptr) && written == raw.size() && FlushFileBuffers(handle);
        CloseHandle(handle); return ok;
#else
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd < 0) return false;
        created = true; size_t offset = 0;
        while (offset < raw.size()) { const auto n = ::write(fd, raw.data() + offset, raw.size() - offset); if (n < 0 && errno == EINTR) continue; if (n <= 0) break; offset += static_cast<size_t>(n); }
        const bool ok = offset == raw.size() && ::fsync(fd) == 0;
        ::close(fd); return ok;
#endif
    }
    bool publish(const fs::path& name, const std::string& raw, std::string& error)
    {
        m_newName = name;
        const auto destination = m_roots.canonical / name / "scheduler_config.json";
        if (!safeParents(destination, error)) return false;
        std::error_code ec; fs::create_directories(destination.parent_path(), ec);
        if (ec || !safeParents(destination, error)) return reject(error, "无法创建新任务目录，任务归档已保留。");
        for (int attempt = 0; attempt < 32; ++attempt) {
            const auto temp = destination.parent_path() / (".scheduler-pending-" + nonce() + ".json");
            bool created = false;
            if (!writeNew(temp, raw, created)) {
                if (created) { m_pending = temp; return reject(error, "无法完整写入新任务文件，任务归档已保留。"); }
                continue;
            }
            m_pending = temp;
            std::string checked;
            if (!read(temp, checked, error) || checked != raw) return reject(error, "新任务文件字节校验失败，任务归档已保留。");
            if (!renameNoReplace(temp, destination, ec)) return reject(error, "新任务位置已存在或无法发布，未覆盖已有文件。");
            m_pending.clear(); m_published = destination; m_publishedBytes = raw; return true;
        }
        return reject(error, "无法创建独立任务临时文件，任务归档已保留。");
    }
    bool failed(std::string& error)
    {
        const auto original = error; std::string rollbackError;
        if (!rollback(rollbackError)) error = original + " 回退未完成，任务归档已保留，请人工检查。";
        return false;
    }
};
} // namespace ccgsl::scheduler_files
