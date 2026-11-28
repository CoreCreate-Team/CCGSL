#pragma once

#include "CCGSLTextUtils.h"
#include "CCGSLOwnedProcessTree.h"

// 子进程 + 管道样板的单一实现(smell-check F-122 / B1)。
//
// 为什么收敛:同一套「CreatePipe → SetHandleInformation → CreateProcessW
// (STARTF_USESTDHANDLES,stdout+stderr 合并)→ PeekNamedPipe/ReadFile 轮询 →
// 退出后排空管道 → 关句柄」在 7 处各抄了一遍(FabricInstaller::install、
// ModpackConvert 的 Fabric 安装、ForgeInstaller::runJava、SteamCMD 自更新、
// SteamCMD 部署的预检与主运行、JavaDetector::probeVersion)。抄写的代价不是
// 行数,是**每处语义都不一样**:
//   - cwd:有的传目录,有的 nullptr(继承父进程当前目录);
//   - 超时:5s(JavaDetector)/ 90s(SteamCMD 预检)/ 120s(自更新)/
//     10min(Fabric)/ 12min(整合包 Fabric)/ 无(Forge、SteamCMD 部署主循环);
//   - 取消源:std::atomic<bool>(整合包)、成员标志(Forge/Steam)、无(Fabric);
//   - 超时/取消后的收尾:TerminateProcess、killProcessTree、或**什么都不做**
//     (JavaDetector 只是不再读,放任 java -version 自己结束);
//   - 行变换:trim 顺序、ANSI 转义解码、GBK→UTF-8、进度解析、心跳;
//   - 句柄所有权:谁把 hProcess 借给别的线程做取消、什么时候置空。
// 漏改其中任一处 = 句柄泄漏 / 子进程残留 / 取消失效。
//
// 本文件只收敛**样板**(管道读写、行拆分、轮询骨架、句柄生命周期),
// 上面那些差异全部留在调用点:它们各自是**业务决策**,不能在这里被"统一"掉。
// 特别地,红线相关的东西一个都没动:
//   - 判据看结果文件/输出内容而不是退出码;
//   - SteamCMD 的 force_install_dir/login 参数顺序、更新器进程树终止;
//   - JavaDetector 的 5s 有界读取(超时不杀进程,因为 java -version 卡住也
//     不该留一个被腰斩的 JVM 探测记录)。
//
// 依赖:pch.h 已引入 <windows.h>;本文件还需 <algorithm>/<chrono>/<functional>/<string>,
// 以及 core/CCGSLCommon.h 的 trim()(trimLines=true 时才会用到)。
// 用法:在 .cpp 顶层以 #include "core/CCGSLChildProcess.h" 引入(它自带
// namespace ccgsl,不要把它放进别人的 namespace 里再 include)。

namespace ccgsl {

// ---------------------------------------------------------------------------
// 管道读取
// ---------------------------------------------------------------------------

// 读一块子进程输出。
//   blocking=false(默认):先 PeekNamedPipe,当前没有数据立即返回 0(不阻塞);
//   blocking=true:直接 ReadFile,用于进程退出后排空管道。
// 返回本次读到的字节数;0 表示无数据(或管道已关闭/已读完)。
inline DWORD readChildPipeChunk(HANDLE readPipe, char* buffer, DWORD bufferSize,
                               bool blocking = false)
{
    if (readPipe == nullptr || readPipe == INVALID_HANDLE_VALUE || buffer == nullptr
        || bufferSize == 0) {
        return 0;
    }
    DWORD toRead = bufferSize;
    if (!blocking) {
        DWORD available = 0;
        if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) || available == 0) {
            return 0;
        }
        toRead = (std::min)(available, bufferSize);
    }
    DWORD got = 0;
    if (!ReadFile(readPipe, buffer, toRead, &got, nullptr)) {
        return 0;
    }
    return got;
}

// ---------------------------------------------------------------------------
// 行拆分
// ---------------------------------------------------------------------------

// 按 '\n' 切行;每行去掉行尾 '\r',可选再 trim;去完为空的行走不到回调
// (收敛前 6 处的空行过滤都是这个口径)。
class ChildLineSplitter {
public:
    void setTrim(bool on) { m_trim = on; }

    void feed(const char* data, size_t size,
              const std::function<void(const std::string&)>& onLine)
    {
        if (data == nullptr || size == 0) {
            return;
        }
        m_pending.append(data, size);
        size_t idx = 0;
        while ((idx = m_pending.find('\n')) != std::string::npos) {
            std::string line = m_pending.substr(0, idx);
            m_pending.erase(0, idx + 1);
            emitOne(std::move(line), onLine);
        }
    }

    // 把残余(没有换行结尾的最后一段)当一行交出。
    void flush(const std::function<void(const std::string&)>& onLine)
    {
        if (m_pending.empty()) {
            return;
        }
        std::string line = std::move(m_pending);
        m_pending.clear();
        emitOne(std::move(line), onLine);
    }

    bool empty() const { return m_pending.empty(); }
    const std::string& pending() const { return m_pending; }

private:
    void emitOne(std::string line, const std::function<void(const std::string&)>& onLine)
    {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (m_trim) {
            line = trim(line);
        }
        if (!line.empty() && onLine) {
            onLine(line);
        }
    }

    std::string m_pending;
    bool m_trim = false;
};

// ---------------------------------------------------------------------------
// 子进程句柄(RAII)
// ---------------------------------------------------------------------------

// 管道 + 进程/线程句柄的持有者。析构时关闭仍然持有的句柄;
// 调用点仍可逐个提前关闭(有些地方必须在特定时刻置空"借出去的" hProcess)。
class ChildProcess {
public:
    ChildProcess() = default;
    ~ChildProcess() { closeAll(); }
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    // 创建匿名管道(stdout+stderr 合并,读端不继承)并启动子进程。
    // cwd == nullptr 表示继承父进程当前目录。
    // 返回 WinError(0 = 成功)。原三参启动行为不变；owned 启动必须先
    // 加入 Job 再恢复线程，失败的挂起根由 owner 保留至确认退出。
    // 对现有活动组的拒绝不会关闭本对象原有句柄。
    DWORD start(const std::wstring& cmdline, const wchar_t* cwd = nullptr,
                DWORD creationFlags = CREATE_NO_WINDOW, OwnedProcessTree* owner = nullptr)
    {
        if (owner && (creationFlags & CREATE_BREAKAWAY_FROM_JOB)) return ERROR_INVALID_PARAMETER;
        std::wstring mutableCmd = cmdline;
        if (owner) {
            const DWORD error = owner->beginLaunch();
            if (error) return error;
        }
        closeAll();
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE writePipe = INVALID_HANDLE_VALUE;
        if (!CreatePipe(&m_readPipe, &writePipe, &sa, 0)) {
            const DWORD err = GetLastError();
            m_readPipe = INVALID_HANDLE_VALUE;
            if (owner) owner->creationFailed();
            return err;
        }
        SetHandleInformation(m_readPipe, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdError = writePipe;
        si.hStdOutput = writePipe;
        const bool started = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                                            creationFlags | (owner ? CREATE_SUSPENDED : 0),
                                            nullptr, cwd, &si, &m_pi) != FALSE;
        const DWORD err = started ? 0 : GetLastError();
        CloseHandle(writePipe);
        if (!started) {
            if (owner) owner->creationFailed();
            closeAll();
            return err;
        }
        if (owner) {
            const DWORD ownedError = owner->attachAndResume(m_pi);
            if (ownedError) { closeAll(); return ownedError; }
        }
        return 0;
    }

    bool started() const { return m_pi.hProcess != nullptr; }
    DWORD processId() const { return m_pi.dwProcessId; }
    HANDLE processHandle() const { return m_pi.hProcess; }
    HANDLE readPipe() const { return m_readPipe; }
    PROCESS_INFORMATION& processInfo() { return m_pi; }

    DWORD readChunk(char* buffer, DWORD bufferSize, bool blocking = false)
    {
        return readChildPipeChunk(m_readPipe, buffer, bufferSize, blocking);
    }

    // 未启动返回 false；持有句柄时只有内核已 signal 才认为结束。
    // WAIT_FAILED/未知等待状态仍是 alive-or-unknown，不能据此释放写入占用。
    bool running() const
    {
        if (m_pi.hProcess == nullptr) {
            return false;
        }
        return WaitForSingleObject(m_pi.hProcess, 0) != WAIT_OBJECT_0;
    }

    // 只有同一 retained primary handle 已 signal 且退出码查询成功才写 code。
    // exited 区分「已退出但查询失败」与「仍在运行/完成未证实」。
    bool tryExitCode(int& code, bool* exited = nullptr) const
    {
        if (exited) *exited = false;
        if (m_pi.hProcess == nullptr
            || WaitForSingleObject(m_pi.hProcess, 0) != WAIT_OBJECT_0) {
            return false;
        }
        if (exited) *exited = true;
        DWORD value = 0;
        if (!GetExitCodeProcess(m_pi.hProcess, &value)) {
            return false;
        }
        code = static_cast<int>(value);
        return true;
    }

    int exitCode() const
    {
        if (m_pi.hProcess == nullptr) {
            return 0; // 原未启动契约；不表示已执行/成功完成。
        }
        int code = -1;
        tryExitCode(code);
        return code;
    }

    // 终止进程并等待其退出。需要终止整组进程时由 OwnedProcessTree 管理。
    void terminate(DWORD code = 1, DWORD waitMs = 5000)
    {
        if (m_pi.hProcess == nullptr) {
            return;
        }
        TerminateProcess(m_pi.hProcess, code);
        WaitForSingleObject(m_pi.hProcess, waitMs);
    }

    void closeReadPipe()
    {
        if (m_readPipe != INVALID_HANDLE_VALUE) {
            CloseHandle(m_readPipe);
            m_readPipe = INVALID_HANDLE_VALUE;
        }
    }

    void closeThread()
    {
        if (m_pi.hThread != nullptr) {
            CloseHandle(m_pi.hThread);
            m_pi.hThread = nullptr;
        }
    }

    void closeProcessHandle()
    {
        if (m_pi.hProcess != nullptr) {
            CloseHandle(m_pi.hProcess);
            m_pi.hProcess = nullptr;
        }
    }

    void closeProcess()
    {
        closeThread();
        closeProcessHandle();
    }

    void closeAll()
    {
        closeReadPipe();
        closeProcess();
    }

private:
    PROCESS_INFORMATION m_pi{};
    HANDLE m_readPipe = INVALID_HANDLE_VALUE;
};

// ---------------------------------------------------------------------------
// 轮询等待
// ---------------------------------------------------------------------------

struct ChildWaitResult {
    // 进程退出码;timedOut/cancelled 时为 -1(收敛前 Fabric/Forge 就是用 -1
    // 表示"超时或取消",调用点靠它早退)。
    int exitCode = 0;
    bool timedOut = false;
    bool cancelled = false;
    // 静默超时:连续无输出触发了判定(只在 spec.idleTimeoutMs > 0 时可能为真)。
    // timedOut 此时同样为真 —— 本字段只用来区分"总墙钟上限到了"和"没有进展"。
    bool idleTimedOut = false;
    // 已 signal，但退出状态查询失败；不能伪装成成功、超时或取消。
    bool exitStatusUnknown = false;
    bool ownedTreeQuiescent = false;
    DWORD ownedTreeError = 0;
    bool ownedTailTruncated = false;
};

// 一次子进程等待的全部可调项。默认值 = "最常见的那个口径"
// (100ms 轮询、无超时、超时/取消都终止进程、不 trim、排空管道)。
struct ChildWaitSpec {
    int timeoutMs = 0;               // 0 = 不设总超时(墙钟上限)
    // 静默超时:连续 idleTimeoutMs 没有从管道读到**任何字节**才判超时(0 = 不看静默)。
    // 与 timeoutMs 的分工:timeoutMs 是"总墙钟上限"(兜底),idleTimeoutMs 是
    // "没有进展"的判定。为什么需要它(实测,不是推演):SteamCMD 引导器首次自更新
    // 要下 ~28MB,实测慢网一次 718 秒(引导器输出 "[----] 正在下载更新
    // (已下载 7,346/27,505 KB)"),而固定 120 秒墙钟会在下载中途
    // killProcessTree —— 慢网下**永远装不完**。按"还在输出就不算超时"判定,
    // 既不误杀慢下载,又能把真正卡死的运行限制在有界时间内。
    int idleTimeoutMs = 0;
    int pollIntervalMs = 100;        // 每拍 Sleep 的毫秒数(<=0 则不睡)
    bool sleepOnlyWhenIdle = false;  // true = 只在没读到数据时 Sleep(SteamCMD 预检的 50ms 语义)
    bool terminateOnTimeout = true;  // false = 只报告超时,收尾交给调用点(如 killProcessTree / 不杀)
    bool terminateOnCancel = true;   // 同上,作用于 isCancelled
    bool trimLines = false;          // 完整行是否 trim(行尾 '\r' 一律先去掉)
    bool drainTail = true;           // 退出/中断后读空管道
    // 排空是否阻塞到管道 EOF。
    //   true (默认) = 读到 EOF:子进程的**孙进程**若继承了写端,EOF 要等它退出才来;
    //   false       = 只收走当前已缓冲的残余(PeekNamedPipe 判空即停,不等待)。
    // 为什么要有这个开关(实测,不是推演):SteamCMD 自更新那处用默认的阻塞排空,
    // 引导器会把写端交给子进程并等它结束 —— 主进程早退了,EOF 却要 10 分钟才来。
    // 120 秒的截止时间因此形同虚设:实测一次自更新 `ms=718417`(约 12 分钟)后才
    // 返回"自更新检查超时",而更新其实已经成功。收敛前那处的收尾用的是
    // PeekNamedPipe 判空的**非阻塞**排空,所以这是迁移引入的行为差异。
    //
    // 注意(共享规则,见 waitChildProcess):**超时/取消之后的排空一律不阻塞**,
    // 与本标志无关 —— 截止时间是承诺,不能被收尾拖长。
    bool drainBlocking = true;
    bool splitTail = false;          // 排空的数据是否按行交给 onLine(false = 只给 onChunk)
    bool flushTailLine = false;      // 排空后残余(无换行结尾)是否当最后一行交给 onLine

    std::function<bool()> isCancelled;                     // 取消源:true = 尽快结束
    std::function<void(const char*, size_t)> onChunk;      // 原始字节(滚动缓冲/整段捕获用)
    std::function<void(const std::string&)> onLine;        // 完整行(已去 '\r',可选 trim,非空)
    std::function<void()> tick;                            // 每拍回调(心跳/进度)
    int tickEveryMs = 0;                                   // tick 的最小间隔
};

// 轮询等待子进程结束,期间流式转发输出。返回退出码 + 超时/取消标志;
// 句柄的关闭交给调用点(有的地方要在关闭前把 hProcess 借出去解登记)。
inline ChildWaitResult waitChildProcess(ChildProcess& proc, const ChildWaitSpec& spec)
{
    ChildWaitResult result;
    if (!proc.started()) {
        return result;
    }
    ChildLineSplitter splitter;
    splitter.setTrim(spec.trimLines);
    char buffer[4096];
    const auto startTime = std::chrono::steady_clock::now();
    auto lastTick = startTime;
    // 最近一次**从管道读到字节**的时刻(静默超时的基准)。
    auto lastDataAt = startTime;
    for (;;) {
        int code = -1;
        bool exited = false;
        if (proc.tryExitCode(code, &exited)) {
            result.exitCode = code;
            break;
        }
        if (exited) {
            result.exitCode = -1;
            result.exitStatusUnknown = true;
            // 状态未知直接失败，不进入可能等待后代持有管道的阻塞排空。
            return result;
        }
        // 未 signal（含 WAIT_FAILED）继续原取消/超时策略，不当作 inactive。
        if (spec.isCancelled && spec.isCancelled()) {
            result.cancelled = true;
            result.exitCode = -1;
            if (spec.terminateOnCancel) {
                proc.terminate(1, 5000);
            }
            break;
        }
        const DWORD got = proc.readChunk(buffer, sizeof(buffer), false);
        if (got > 0) {
            lastDataAt = std::chrono::steady_clock::now();
            if (spec.onChunk) {
                spec.onChunk(buffer, static_cast<size_t>(got));
            }
            splitter.feed(buffer, static_cast<size_t>(got), spec.onLine);
        }
        const auto now = std::chrono::steady_clock::now();
        if (spec.tick && spec.tickEveryMs > 0) {
            if (now - lastTick >= std::chrono::milliseconds(spec.tickEveryMs)) {
                lastTick = now;
                spec.tick();
            }
        }
        if (spec.timeoutMs > 0
            && now - startTime > std::chrono::milliseconds(spec.timeoutMs)) {
            result.timedOut = true;
            result.exitCode = -1;
            if (spec.terminateOnTimeout) {
                proc.terminate(1, 5000);
            }
            break;
        }
        if (spec.idleTimeoutMs > 0
            && now - lastDataAt > std::chrono::milliseconds(spec.idleTimeoutMs)) {
            result.timedOut = true;
            result.idleTimedOut = true;
            result.exitCode = -1;
            if (spec.terminateOnTimeout) {
                proc.terminate(1, 5000);
            }
            break;
        }
        if (!spec.sleepOnlyWhenIdle || got == 0) {
            if (spec.pollIntervalMs > 0) {
                Sleep(static_cast<DWORD>(spec.pollIntervalMs));
            }
        }
    }
    if (spec.drainTail) {
        // 共享规则:已经判过超时/取消之后,排空**不得**阻塞。
        // 为什么:排空排在循环之外,阻塞排空要等管道 EOF;若子进程的后代仍持有
        // 写端(SteamCMD 引导器如此),EOF 要等后代退出 —— 于是"12 分钟超时"实际
        // 8 秒后仍不返回(夹具实测:截止 1000ms + 孙进程持仓 8000ms →
        // 站点原样返回 8031ms)。收敛前那几处在超时/取消分支里是**直接关管道**
        // (不排空),所以这里只收走已缓冲的残余,与收敛前一致或更保守。
        const bool stopped = result.timedOut || result.cancelled;
        const bool blocking = spec.drainBlocking && !stopped;
        for (;;) {
            const DWORD got = proc.readChunk(buffer, sizeof(buffer), blocking);
            if (got == 0) {
                break;
            }
            if (spec.onChunk) {
                spec.onChunk(buffer, static_cast<size_t>(got));
            }
            if (spec.splitTail) {
                splitter.feed(buffer, static_cast<size_t>(got), spec.onLine);
            }
        }
    }
    if (spec.splitTail && spec.flushTailLine) {
        splitter.flush(spec.onLine);
    }
    return result;
}

// Steam download opt-in: wait for the owned Job, including descendants after
// the original bootstrap process exits. An unknown query is a real failure;
// cancellation/timeout requests tree termination but never infers it from a
// root wait. Callers retain the group and reservation if confirmation fails.
// This opt-in always requests group stop on cancellation/timeout; the legacy
// terminateOnCancel/terminateOnTimeout flags apply only to waitChildProcess.
inline ChildWaitResult waitOwnedChildProcess(ChildProcess& proc, OwnedProcessTree& tree,
                                              const ChildWaitSpec& spec)
{
    ChildWaitResult result;
    if (!proc.started()) {
        result.exitCode = -1;
        result.ownedTreeError = ERROR_INVALID_HANDLE;
        return result;
    }
    ChildLineSplitter splitter;
    splitter.setTrim(spec.trimLines);
    char buffer[4096];
    const auto began = std::chrono::steady_clock::now();
    auto lastTick = began;
    auto lastDataAt = began;
    const auto stopAndConfirm = [&] {
        const DWORD stopError = tree.requestStop();
        DWORD confirmationError = 0;
        result.ownedTreeQuiescent = tree.waitQuiescent(5000, confirmationError);
        result.ownedTreeError = confirmationError ? confirmationError : stopError;
    };
    for (;;) {
        DWORD queryError = 0;
        if (tree.quiescent(queryError)) {
            result.ownedTreeQuiescent = true;
            DWORD code = 0;
            if (WaitForSingleObject(proc.processHandle(), 0) != WAIT_OBJECT_0
                || !GetExitCodeProcess(proc.processHandle(), &code)) {
                result.exitCode = -1;
                result.ownedTreeError = ERROR_GEN_FAILURE;
            } else {
                result.exitCode = static_cast<int>(code);
            }
            break;
        }
        if (queryError) {
            result.exitCode = -1;
            result.ownedTreeError = queryError;
            break;
        }
        if (spec.isCancelled && spec.isCancelled()) {
            result.cancelled = true;
            result.exitCode = -1;
            stopAndConfirm();
            break;
        }
        const DWORD got = proc.readChunk(buffer, sizeof(buffer), false);
        if (got) {
            lastDataAt = std::chrono::steady_clock::now();
            if (spec.onChunk) spec.onChunk(buffer, static_cast<size_t>(got));
            if (spec.onLine) splitter.feed(buffer, static_cast<size_t>(got), spec.onLine);
        }
        const auto now = std::chrono::steady_clock::now();
        if (spec.tick && spec.tickEveryMs > 0
            && now - lastTick >= std::chrono::milliseconds(spec.tickEveryMs)) {
            lastTick = now;
            spec.tick();
        }
        if (spec.timeoutMs > 0 && now - began > std::chrono::milliseconds(spec.timeoutMs)) {
            result.timedOut = true;
            result.exitCode = -1;
            stopAndConfirm();
            break;
        }
        if (spec.idleTimeoutMs > 0
            && now - lastDataAt > std::chrono::milliseconds(spec.idleTimeoutMs)) {
            result.timedOut = true;
            result.idleTimedOut = true;
            result.exitCode = -1;
            stopAndConfirm();
            break;
        }
        if ((!spec.sleepOnlyWhenIdle || !got) && spec.pollIntervalMs > 0)
            Sleep(static_cast<DWORD>(spec.pollIntervalMs));
    }
    if (spec.drainTail) {
        // A pipe EOF is not process-tree evidence. Never block this final drain,
        // even if an unrelated inherited/duplicated pipe handle remains open.
        unsigned reads = 0;
        for (; reads < 64; ++reads) {
            const DWORD got = proc.readChunk(buffer, sizeof(buffer), false);
            if (!got) break;
            if (spec.onChunk) spec.onChunk(buffer, static_cast<size_t>(got));
            if (spec.splitTail) splitter.feed(buffer, static_cast<size_t>(got), spec.onLine);
        }
        if (reads == 64) {
            DWORD available = 0;
            const BOOL peeked = PeekNamedPipe(proc.readPipe(), nullptr, 0, nullptr, &available, nullptr);
            const DWORD error = peeked ? 0 : GetLastError();
            if ((peeked && available > 0)
                || (!peeked && error != ERROR_BROKEN_PIPE && error != ERROR_PIPE_NOT_CONNECTED)) {
                result.ownedTailTruncated = true;
                result.exitCode = -1;
                if (!result.ownedTreeError)
                    result.ownedTreeError = peeked ? ERROR_MORE_DATA : (error ? error : ERROR_GEN_FAILURE);
            }
        }
    }
    if (spec.splitTail && spec.flushTailLine) splitter.flush(spec.onLine);
    return result;
}

} // namespace ccgsl
