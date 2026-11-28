#include "pch.h"
#include "ApplyCore.h"

// 界面文案表(只含本工具自己的文案;日志不经它,见 ApplyStrings.h 的口径说明)。
#include "ApplyStrings.h"

// 受保护目录清单(与更新器共用一份,见该头文件开头的说明)。
#include "../UpdateProtectedPaths.h"
#include "../UpdateTrust.h"

#include <shellapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <thread>

namespace fs = std::filesystem;

namespace ccgslapply {

// 口径:本文件里**面向用户**的串(Progress::detail / Progress::error)走 tr()/trf();
// logLine(...) 一律保持中文(日志不跟界面语言,见 ApplyStrings.h 的口径说明)。
// tr/trf 就声明在本命名空间里(ApplyStrings.h),不需要 using。

namespace {

// 单次等待上限与总上限:关闭慢(有 Java 服务器在关、有弹窗挡着)时宁可报错,
// 也绝不在主程序还活着的时候开始覆盖 —— 那正是"静默跳过 → 混合安装"的入口。
constexpr DWORD kWaitOneMs = 60000;
constexpr DWORD kWaitTotalMs = 150000;

fs::path g_logPath;
bool g_logReady = false;

std::string toUtf8(const std::wstring& w)
{
    if (w.empty()) {
        return std::string();
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr,
                                      0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr,
                        nullptr);
    return out;
}

std::wstring toLower(std::wstring s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) {
        return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
    });
    return s;
}

void logLine(const std::wstring& line)
{
    if (!g_logReady) {
        return;
    }
    std::ofstream f(g_logPath, std::ios::binary | std::ios::app);
    if (!f) {
        return;
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char stamp[32]{};
    std::snprintf(stamp, sizeof(stamp), "%04d-%02d-%02d %02d:%02d:%02d ", st.wYear, st.wMonth,
                  st.wDay, st.wHour, st.wMinute, st.wSecond);
    f << stamp << toUtf8(line) << "\r\n";
    f.flush();
}

void initLog(const fs::path& target)
{
    std::error_code ec;
    const fs::path dir = target / L"CCGSL" / L"Logs";
    fs::create_directories(dir, ec);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t name[64]{};
    std::swprintf(name, 64, L"update-%04d%02d%02d-%02d%02d%02d.log", st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond);
    g_logPath = dir / name;
    std::ofstream f(g_logPath, std::ios::binary | std::ios::trunc);
    g_logReady = f.good();
}

// 受保护目录:更新与清理都绝不触碰用户数据。
// 清单与判定本体都在 updater/UpdateProtectedPaths.h(与更新器**同一份**)——
// 原来这里抄了一份,漏改任一份都会删用户数据(smell-check B6/F-631)。
// 调用点仍传已小写的相对路径;判定函数内部也会小写化,结果逐条不变。


DWORD pidOfImage(const std::wstring& exePath)
{
    const std::wstring want = toLower(exePath);
    DWORD found = 0;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return 0;
    }
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (!h) {
                continue;
            }
            wchar_t buf[32768]{};
            DWORD n = static_cast<DWORD>(std::size(buf));
            if (QueryFullProcessImageNameW(h, 0, buf, &n) && toLower(buf) == want) {
                found = pe.th32ProcessID;
                CloseHandle(h);
                break;
            }
            CloseHandle(h);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

bool waitPid(DWORD pid, DWORD timeoutMs)
{
    const HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) {
        return true; // 进程已经不存在
    }
    const DWORD r = WaitForSingleObject(h, timeoutMs);
    CloseHandle(h);
    return r == WAIT_OBJECT_0;
}

bool waitAllGone(const fs::path& target, const std::vector<DWORD>& pids, const ProgressFn& report)
{
    for (const DWORD pid : pids) {
        if (pid == 0) {
            continue;
        }
        logLine(L"等待进程退出 pid=" + std::to_wstring(pid));
        report({ Phase::Waiting, 1, tr(L"正在等待 CCGSL 退出…"), L"" });
        if (!waitPid(pid, kWaitOneMs)) {
            logLine(L"超时: pid=" + std::to_wstring(pid) + L" 仍未退出");
            return false;
        }
    }
    const std::wstring app = (target / L"CCGSL.exe").wstring();
    const std::wstring upd = (target / L"CCGSLUpdater.exe").wstring();
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        const DWORD a = pidOfImage(app);
        const DWORD u = pidOfImage(upd);
        if (a == 0 && u == 0) {
            return true;
        }
        if (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                                                  - start)
                .count()
            > kWaitTotalMs) {
            logLine(L"超时: 仍有进程占用安装目录 app=" + std::to_wstring(a) + L" updater="
                    + std::to_wstring(u));
            return false;
        }
        report({ Phase::Waiting, 2, tr(L"正在等待 CCGSL 退出…(请关闭程序与托盘图标)"),
                 L"" });
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
}

struct Staged {
    std::vector<std::wstring> dirs;
    std::vector<std::wstring> files;
    std::set<std::wstring> fileSet;
};

Staged scanStaging(const fs::path& newDir)
{
    Staged s;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(newDir, ec), end; it != end; it.increment(ec)) {
        if (ec) {
            break;
        }
        const fs::path rel = fs::relative(it->path(), newDir, ec);
        if (ec) {
            break;
        }
        const std::wstring relW = rel.wstring();
        if (ccgsl_update::isProtectedTop(toLower(relW))) {
            it.disable_recursion_pending();
            continue;
        }
        std::error_code ec2;
        if (it->is_directory(ec2)) {
            s.dirs.push_back(relW);
        } else {
            s.files.push_back(relW);
            s.fileSet.insert(toLower(relW));
        }
    }
    return s;
}

bool copyAll(const fs::path& staging, const fs::path& target, const Staged& staged,
             const ProgressFn& report, std::vector<std::wstring>* failed)
{
    for (const auto& d : staged.dirs) {
        std::error_code ec;
        fs::create_directories(target / d, ec);
    }
    const fs::path newDir = staging / L"new";
    const size_t total = staged.files.size();
    size_t done = 0;
    for (const auto& f : staged.files) {
        const fs::path from = newDir / f;
        const fs::path to = target / f;
        std::error_code ec;
        fs::create_directories(to.parent_path(), ec);
        bool ok = false;
        DWORD lastError = 0;
        for (int attempt = 0; attempt < 3 && !ok; ++attempt) {
            if (CopyFileW(from.c_str(), to.c_str(), FALSE)) {
                ok = true;
                break;
            }
            lastError = GetLastError();
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        if (!ok) {
            wchar_t msg[64]{};
            std::swprintf(msg, 64, L"(err=%lu)", lastError);
            failed->push_back(f + L" " + msg);
            logLine(L"复制失败: " + f + L" " + msg);
        }
        ++done;
        const int pct = total ? static_cast<int>(done * 100 / total) : 100;
        report({ Phase::Copying, pct,
                 trf(L"正在替换程序文件 {0} / {1}", std::to_wstring(done),
                     std::to_wstring(total)),
                 L"" });
    }
    logLine(L"复制完成 " + std::to_wstring(total - failed->size()) + L"/" + std::to_wstring(total));
    return failed->empty();
}

size_t pruneStale(const fs::path& target, const Staged& staged, const fs::path& selfPath)
{
    static const std::set<std::wstring> kAppExt = {
        L".dll", L".exe",  L".winmd", L".pri",  L".mui", L".xbf",
        L".pdb", L".lib",  L".exp",   L".obj",  L".iobj", L".ipdb",
    };
    const std::wstring selfLower = toLower(selfPath.wstring());
    size_t removed = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(target, ec), end; it != end; it.increment(ec)) {
        if (ec) {
            break;
        }
        const fs::path rel = fs::relative(it->path(), target, ec);
        if (ec) {
            break;
        }
        const std::wstring relW = rel.wstring();
        if (ccgsl_update::isProtectedTop(toLower(relW))) {
            it.disable_recursion_pending();
            continue;
        }
        std::error_code ec2;
        if (it->is_directory(ec2)) {
            continue;
        }
        const std::wstring lower = toLower(relW);
        if (staged.fileSet.count(lower) > 0) {
            continue;
        }
        if (kAppExt.count(toLower(it->path().extension().wstring())) == 0) {
            continue; // 不是程序产物,一律不动(用户文件安全)
        }
        if (toLower(it->path().wstring()) == selfLower) {
            continue; // 正在运行的自己
        }
        if (DeleteFileW(it->path().c_str())) {
            ++removed;
            logLine(L"清理旧文件: " + relW);
        } else {
            logLine(L"清理失败(可忽略): " + relW + L" (err=" + std::to_wstring(GetLastError())
                    + L")");
        }
    }
    logLine(L"清理旧文件 " + std::to_wstring(removed) + L" 个");
    return removed;
}

bool verifyCritical(const fs::path& staging, const fs::path& target, std::wstring* detail)
{
    const wchar_t* kCritical[] = { L"CCGSL.exe", L"Microsoft.ui.xaml.dll", L"CCGSL.pri",
                                   L"CCGSLUpdater.exe", L"CCGSLApply.exe" };
    for (const wchar_t* name : kCritical) {
        const fs::path src = staging / L"new" / name;
        std::error_code ec;
        if (!fs::exists(src, ec)) {
            logLine(std::wstring(L"校验: 新包不含 ") + name + L"(跳过)");
            continue;
        }
        const fs::path dst = target / name;
        if (!fs::exists(dst, ec)) {
            *detail = trf(L"缺少 {0}", name);
            return false;
        }
        if (fs::file_size(src, ec) != fs::file_size(dst, ec)) {
            *detail = trf(L"文件大小不符 {0}", name);
            return false;
        }
    }
    return true;
}

bool removeStaging(const fs::path& staging)
{
    for (int i = 0; i < 6; ++i) {
        std::error_code ec;
        fs::remove_all(staging, ec);
        if (!fs::exists(staging, ec)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return false;
}

bool launchApp(const fs::path& target)
{
    const std::wstring exe = (target / L"CCGSL.exe").wstring();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpFile = exe.c_str();
    sei.lpDirectory = target.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
        return false;
    }
    if (sei.hProcess) {
        CloseHandle(sei.hProcess);
    }
    return true;
}

} // namespace

int readThemeMode(const std::wstring& target)
{
    std::ifstream f(fs::path(target) / L"CCGSL" / L"CCGSL_Config.json", std::ios::binary);
    if (!f) {
        return 2;
    }
    const std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const size_t p = s.find("\"ThemeMode\"");
    if (p == std::string::npos) {
        return 2;
    }
    size_t i = p + 11;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == ':' || s[i] == '\r'
                            || s[i] == '\n')) {
        ++i;
    }
    if (i < s.size() && s[i] >= '0' && s[i] <= '2') {
        return s[i] - '0';
    }
    return 2;
}

UINT runApply(const Options& options, const ProgressFn& onProgress)
{
    const ProgressFn report = [&onProgress](const Progress& p) {
        if (onProgress) {
            onProgress(p);
        }
    };
    const fs::path staging = options.staging;
    const fs::path target = options.target;
    initLog(target);
    logLine(L"=== CCGSLApply 开始 ===");
    logLine(L"staging=" + staging.wstring());
    logLine(L"target=" + target.wstring());
    if (options.runningFromTarget) {
        logLine(L"注意: 从安装目录直接运行 —— 个别正被占用的文件可能无法替换");
    }

    std::error_code ec;
    if (!fs::exists(staging / L"new" / L"CCGSL.exe", ec)) {
        logLine(L"错误: staging 缺少 new\\CCGSL.exe");
        report({ Phase::Failed, 0, tr(L"更新包不完整"),
                 tr(L"更新包缺少 CCGSL.exe,请重新下载完整安装包。") });
        return ccgsl_update::kExitCopyFailed;
    }
    if (!fs::exists(target, ec)) {
        logLine(L"错误: 目标目录不存在");
        report({ Phase::Failed, 0, tr(L"找不到安装目录"),
                 tr(L"找不到安装目录,请重新下载完整安装包解压到空目录。") });
        return ccgsl_update::kExitCopyFailed;
    }

    if (!waitAllGone(target, options.waitPids, report)) {
        report({ Phase::Failed, 0, tr(L"更新已中止"),
                 tr(L"CCGSL 或更新程序仍在运行。请完全退出 CCGSL(含托盘图标)后重试。") });
        return ccgsl_update::kExitWaitTimeout;
    }
    logLine(L"所有相关进程已退出,开始替换文件");

    ccgsl_update::UpdateTrustLease trustedPayload;
    ccgsl_update::UpdateTrustFailure trustFailure;
    if (!trustedPayload.validate((staging / L"new").wstring(), &trustFailure)) {
        logLine(L"更新包签章校验失败: " + trustFailure.describe());
        report({ Phase::Failed, 0, tr(L"更新包安全校验失败"),
                 tr(L"请重新下载官方安装包,本次未替换程序文件。") });
        return ccgsl_update::kExitVerifyFailed;
    }

    // 必须扫 new\ 子目录(包内容在那里):传 staging 会把相对路径算成 "new\xxx",
    // 源路径变成 staging\new\new\xxx,整批失败。
    const Staged staged = scanStaging(staging / L"new");
    logLine(L"新包文件 " + std::to_wstring(staged.files.size()) + L" 个,目录 "
            + std::to_wstring(staged.dirs.size()) + L" 个");

    std::vector<std::wstring> failed;
    const bool copied = copyAll(staging, target, staged, report, &failed);
    trustedPayload.reset(); // Allow the later staging cleanup after copying.
    if (!copied) {
        std::wstring list;
        for (size_t i = 0; i < failed.size() && i < 6; ++i) {
            list += L"  " + failed[i] + L"\n";
        }
        // 整句模板:表里存的是"以下文件替换失败:\n{0}\n{1}" —— 中文下拼出来与
        // 改前逐字节相同(改前是 L"以下文件替换失败:\n" + 逐条 + L"\n请关闭杀毒软件…")。
        const std::wstring msg = trf(
            L"以下文件替换失败:\n{0}\n{1}", list,
            tr(L"请关闭杀毒软件后重试;若仍失败,请重新下载完整安装包解压到空目录。"));
        report({ Phase::Failed, 0, tr(L"更新未完成"), msg });
        return ccgsl_update::kExitCopyFailed;
    }

    report({ Phase::Pruning, 100, tr(L"正在清理旧版本文件…"), L"" });
    pruneStale(target, staged, fs::path(options.target) / L"CCGSLApply.exe");

    report({ Phase::Verifying, 100, tr(L"正在校验…"), L"" });
    std::wstring detail;
    if (!verifyCritical(staging, target, &detail)) {
        logLine(L"校验失败: " + detail);
        report({ Phase::Failed, 0, tr(L"更新校验失败"),
                 trf(L"校验失败({0})。请重新下载完整安装包,解压到空目录使用。", detail) });
        return ccgsl_update::kExitVerifyFailed;
    }
    logLine(L"校验通过");

    report({ Phase::Launching, 100, tr(L"正在启动 CCGSL…"), L"" });
    if (!launchApp(target)) {
        logLine(L"启动新版本失败");
        report({ Phase::Failed, 0, tr(L"启动失败"),
                 tr(L"更新已完成,但启动新版本失败。请手动运行安装目录里的 CCGSL.exe。") });
        return ccgsl_update::kExitLaunchFailed;
    }
    logLine(L"已启动新版本");

    report({ Phase::Done, 100, tr(L"更新完成"), L"" });
    if (!removeStaging(staging)) {
        logLine(L"暂存目录清理失败(下次启动会重试)");
    }
    logLine(L"=== CCGSLApply 结束(成功) ===");
    return ccgsl_update::kExitOk;
}

} // namespace ccgslapply
