#pragma once

#ifdef _WIN32
#include <windows.h>
#endif
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace ccgsl {

class ChildProcess;

// One in-process download writer group. No breakaway flags or untracked fallback.
// A zero process count is a phase observation. Release a directory reservation
// only after local IO is finished, seal() forbids new launches, and releaseReady().
class OwnedProcessTree {
public:
    enum class Completion { AllMembers, ActiveMembers };

    explicit OwnedProcessTree(Completion completion = Completion::AllMembers)
        : m_completion(completion) {}
    OwnedProcessTree(const OwnedProcessTree&) = delete;
    OwnedProcessTree& operator=(const OwnedProcessTree&) = delete;
    ~OwnedProcessTree()
    {
        // Best-effort containment is not evidence of quiescence. Callers must
        // retain a failed/unknown reservation instead of releasing on destruction.
        if (m_failedRoot) { TerminateProcess(m_failedRoot, 1); CloseHandle(m_failedRoot); }
        for (const auto& member : m_members) if (member.handle) CloseHandle(member.handle);
        if (m_job) CloseHandle(m_job);
    }

    DWORD prepare()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return prepareLocked();
    }
    void seal()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sealed = true;
    }
    bool sealed() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_sealed;
    }
    // Sticky: a cancellation between two phases cannot launch the next root.
    DWORD requestStop(UINT code = 1)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopRequested = true;
        // Capture active descendants BEFORE requesting asynchronous termination.
        // An accounting-zero observation does not replace process-handle waits.
        DWORD error = 0;
        if (m_job) captureMembersLocked(error);
        if (m_failedRoot && WaitForSingleObject(m_failedRoot, 0) != WAIT_OBJECT_0
            && !TerminateProcess(m_failedRoot, code)) error = lastError();
        if (m_job && !TerminateJobObject(m_job, code) && !error) error = lastError();
        return error;
    }
    bool quiescent(DWORD& error) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return quiescentLocked(error);
    }
    bool releaseReady(DWORD& error) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        error = 0;
        return m_sealed && quiescentLocked(error);
    }
    bool waitQuiescent(DWORD timeoutMs, DWORD& error) const
    {
        const ULONGLONG began = GetTickCount64();
        for (;;) {
            if (quiescent(error)) return true;
            if (error) return false;
            const ULONGLONG elapsed = GetTickCount64() - began;
            if (elapsed >= timeoutMs) { error = ERROR_TIMEOUT; return false; }
            const ULONGLONG remaining = static_cast<ULONGLONG>(timeoutMs) - elapsed;
            Sleep(static_cast<DWORD>(remaining < 20 ? remaining : 20));
        }
    }

private:
    friend class ChildProcess;
    static DWORD lastError() { const DWORD e = GetLastError(); return e ? e : ERROR_GEN_FAILURE; }
    DWORD prepareLocked()
    {
        if (m_stopRequested || m_sealed) return ERROR_CANCELLED;
        if (m_job) return 0;
        try { m_members.reserve(kMaxMembers); }
        catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
        HANDLE job = CreateJobObjectW(nullptr, nullptr); // non-inheritable, unnamed
        if (!job) return lastError();
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
            const DWORD e = lastError(); CloseHandle(job); return e;
        }
        m_job = job;
        return 0;
    }
    DWORD beginLaunch()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const DWORD setup = prepareLocked();
        if (setup) return setup;
        DWORD error = 0;
        if (m_pendingLaunch || !quiescentLocked(error)) return error ? error : ERROR_BUSY;
        if (m_failedRoot) { CloseHandle(m_failedRoot); m_failedRoot = nullptr; }
        m_pendingLaunch = true;
        return 0;
    }
    void creationFailed()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pendingLaunch = false;
    }
    DWORD attachAndResume(PROCESS_INFORMATION& pi)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!AssignProcessToJobObject(m_job, pi.hProcess)) {
            const DWORD e = lastError();
            // Assignment may fail in an incompatible outer job. The root has
            // never run. Retain its handle even if termination cannot confirm.
            m_failedRoot = pi.hProcess;
            pi.hProcess = nullptr;
            TerminateProcess(m_failedRoot, 1);
            m_pendingLaunch = false;
            return e;
        }
        DWORD memberError = 0;
        HANDLE retained = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), pi.hProcess, GetCurrentProcess(),
                             &retained, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                             FALSE, 0) || !retainMemberLocked(retained, pi.dwProcessId, memberError)) {
            const DWORD e = memberError ? memberError : lastError();
            if (retained) CloseHandle(retained);
            m_stopRequested = true;
            TerminateJobObject(m_job, 1);
            m_pendingLaunch = false;
            return e;
        }
        m_pendingLaunch = false;
        if (m_stopRequested || m_sealed) {
            TerminateJobObject(m_job, 1);
            return ERROR_CANCELLED;
        }
        if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
            const DWORD e = lastError();
            TerminateJobObject(m_job, 1);
            return e;
        }
        return 0;
    }
    struct Member {
        HANDLE handle;
        DWORD pid;
        std::uint64_t created;
        bool signaled;
    };
    static constexpr DWORD kMaxMembers = 1024;
    bool retainMemberLocked(HANDLE handle, DWORD pid, DWORD& error) const
    {
        error = 0;
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!GetProcessTimes(handle, &created, &exited, &kernel, &user)) {
            error = lastError(); return false;
        }
        const std::uint64_t birth = (static_cast<std::uint64_t>(created.dwHighDateTime) << 32)
                                  | created.dwLowDateTime;
        if (!birth || !pid) { error = ERROR_INVALID_DATA; return false; }
        for (const auto& member : m_members) {
            if (member.pid == pid && member.created == birth) {
                CloseHandle(handle); return true;
            }
        }
        if (m_members.size() >= kMaxMembers) { error = ERROR_NOT_ENOUGH_MEMORY; return false; }
        BOOL belongs = FALSE;
        if (!IsProcessInJob(handle, m_job, &belongs)) { error = lastError(); return false; }
        if (!belongs) { error = ERROR_PARTIAL_COPY; return false; }
        m_members.push_back({handle, pid, birth, false});
        return true;
    }
    bool captureMembersLocked(DWORD& error) const
    {
        error = 0;
        if (!m_job) return true;
        // Bounded complete snapshot. NumberOfAssignedProcesses can grow while
        // queried; truncation is unknown, never a partial successful capture.
        struct MemberList { DWORD assigned; DWORD returned; ULONG_PTR ids[kMaxMembers]; } list{};
        static_assert(offsetof(MemberList, ids) == offsetof(JOBOBJECT_BASIC_PROCESS_ID_LIST, ProcessIdList));
        if (!QueryInformationJobObject(m_job, JobObjectBasicProcessIdList,
                                      &list, sizeof(list), nullptr)) {
            error = lastError(); return false;
        }
        if (list.assigned != list.returned || list.returned > kMaxMembers) {
            error = ERROR_MORE_DATA; return false;
        }
        for (DWORD i = 0; i < list.returned; ++i) {
            if (!list.ids[i] || list.ids[i] > MAXDWORD) { error = ERROR_INVALID_DATA; return false; }
            const DWORD pid = static_cast<DWORD>(list.ids[i]);
            bool retained = false;
            for (const auto& member : m_members) {
                if (member.pid == pid && member.handle && !member.signaled) { retained = true; break; }
            }
            if (retained) continue; // Stable live object handle already retained.
            HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!process) { error = lastError(); return false; }
            if (!retainMemberLocked(process, pid, error)) { CloseHandle(process); return false; }
        }
        return true;
    }
    bool quiescentLocked(DWORD& error) const
    {
        error = 0;
        if (m_pendingLaunch) return false;
        if (m_failedRoot) {
            const DWORD wait = WaitForSingleObject(m_failedRoot, 0);
            if (wait == WAIT_FAILED) { error = lastError(); return false; }
            if (wait != WAIT_OBJECT_0) return false;
            CloseHandle(m_failedRoot);
            m_failedRoot = nullptr;
        }
        if (!m_job) return true;
        if (m_completion == Completion::AllMembers && !captureMembersLocked(error)) return false;
        bool allSignaled = true;
        for (auto& member : m_members) {
            if (member.signaled) continue;
            const DWORD wait = WaitForSingleObject(member.handle, 0);
            if (wait == WAIT_FAILED) { error = lastError(); return false; }
            if (wait != WAIT_OBJECT_0) { allSignaled = false; continue; }
            member.signaled = true;
            CloseHandle(member.handle);
            member.handle = nullptr;
        }
        if (!allSignaled) return false;
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
        if (!QueryInformationJobObject(m_job, JobObjectBasicAccountingInformation,
                                      &info, sizeof(info), nullptr)) {
            error = lastError();
            return false;
        }
        // Deployment requires complete lifetime history. Standalone bootstrap
        // only needs zero active processes in its private non-breakaway Job,
        // plus a signaled handle for every process already retained above.
        if (m_completion == Completion::AllMembers && info.TotalProcesses != m_members.size()) {
            error = ERROR_PARTIAL_COPY; return false;
        }
        return info.ActiveProcesses == 0;
    }
    mutable std::mutex m_mutex;
    const Completion m_completion;
    HANDLE m_job = nullptr;
    mutable HANDLE m_failedRoot = nullptr;
    bool m_pendingLaunch = false;
    bool m_stopRequested = false;
    bool m_sealed = false;
    mutable std::vector<Member> m_members;
};

} // namespace ccgsl
