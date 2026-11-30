#include "pch.h"
#include "CCGSLSystemInfo.h"

#include "CCGSLCommon.h"
#include "CCGSLVersionGenerated.h"
#include "CCGSLFileUtils.h"  // appRootDir/readFile:安装完整性自检要读安装根目录

#include <psapi.h>

#include <cstdio>
#include <vector>

// GetFileVersionInfo / VerQueryValue 在 version.lib 里。
#pragma comment(lib, "version.lib")

namespace ccgsl {

namespace {

constexpr auto kCcgslVersion = CCGSL_VERSION_TEXT;

} // namespace

// 实际使用的 Windows App SDK 版本:从**已加载的 Microsoft.ui.xaml.dll** 读文件
// 版本,而不是写死在源码里。
// 硬编码的版本号在升级 SDK 之后不会跟着变,系统报告会与实际不符、误导排查;
// 读真实 DLL 永远不会过期。
std::string winAppSdkVersion()
{
    try {
        std::wstring path;
        if (HMODULE mod = GetModuleHandleW(L"Microsoft.ui.xaml.dll")) {
            wchar_t buf[MAX_PATH] = {};
            if (GetModuleFileNameW(mod, buf, MAX_PATH)) {
                path = buf;
            }
        }
        if (path.empty()) {
            return "未知";
        }
        DWORD dummy = 0;
        const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &dummy);
        if (size == 0) {
            return "未知";
        }
        std::vector<unsigned char> data(size);
        if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data())) {
            return "未知";
        }
        VS_FIXEDFILEINFO* info = nullptr;
        UINT len = 0;
        if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) || info == nullptr) {
            return "未知";
        }
        char text[64] = {};
        std::snprintf(text, sizeof(text), "%u.%u.%u.%u",
                      HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
                      HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
        return std::string(text);
    } catch (...) {
        return "未知";
    }
}

std::string appVersion()
{
    return kCcgslVersion;
}

std::string osDisplayName()
{
    RTL_OSVERSIONINFOW oi{};
    oi.dwOSVersionInfoSize = sizeof(oi);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) {
        return "Windows";
    }
    using RtlGetVersionFn = LONG(NTAPI*)(PRTL_OSVERSIONINFOW);
    const auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
    if (!fn || fn(&oi) != 0) {
        return "Windows";
    }
    // "Windows 11 <build>" when the build >= 22000, else "Windows 10".
    const char* flavor = oi.dwBuildNumber >= 22000 ? "Windows 11" : "Windows 10";
    return std::string(flavor) + " " + std::to_string(oi.dwBuildNumber);
}

std::string cpuName()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                      0, KEY_READ, &key) != ERROR_SUCCESS) {
        return std::string();
    }
    wchar_t buf[256] = {};
    DWORD size = sizeof(buf);
    const LONG rc = RegQueryValueExW(key, L"ProcessorNameString", nullptr, nullptr,
                                     reinterpret_cast<LPBYTE>(buf), &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS) {
        return std::string();
    }
    std::string name = wideToUtf8(buf);
    // Trim trailing spaces from the registry value.
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) {
        name.pop_back();
    }
    return name;
}

std::string systemArchitecture()
{
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    switch (si.wProcessorArchitecture) {
    case PROCESSOR_ARCHITECTURE_AMD64: return "x64";
    case PROCESSOR_ARCHITECTURE_ARM64: return "ARM64";
    case PROCESSOR_ARCHITECTURE_INTEL: return "x86";
    case PROCESSOR_ARCHITECTURE_ARM:   return "ARM";
    default:                           return "Unknown";
    }
}

uint64_t processMemoryMB()
{
    PROCESS_MEMORY_COUNTERS pmc{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return 0;
    }
    return static_cast<uint64_t>(pmc.WorkingSetSize) / (1024 * 1024);
}

namespace {

// 从 "key=value" 清单里取值(忽略空行与 # 注释)。
std::string stampValue(const std::string& text, const std::string& key)
{
    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t eol = text.find('\n', pos);
        std::string line =
            text.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty() && line[0] != '#') {
            const size_t eq = line.find('=');
            if (eq != std::string::npos && line.substr(0, eq) == key) {
                return line.substr(eq + 1);
            }
        }
        if (eol == std::string::npos) {
            break;
        }
        pos = eol + 1;
    }
    return std::string();
}

std::string fileSizeText(const std::string& utf8Path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    const std::wstring w = utf8ToWide(utf8Path);
    if (w.empty() || !GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &fad)) {
        return std::string();
    }
    const unsigned long long size =
        (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    return std::to_string(size);
}

// 只取开头的四段数字版本(如 "3.2.0.2511 (D98F...)" -> "3.2.0.2511")。
// 打包脚本与本程序读的可能是不同的版本字段(字符串版本 vs 固定版本),
// 归一化后再比,避免把"干净安装"误判成"安装不完整"。
std::string leadingVersion(const std::string& s)
{
    std::string out;
    int dots = 0;
    for (const char c : s) {
        if (c >= '0' && c <= '9') {
            out.push_back(c);
        } else if (c == '.' && !out.empty() && out.back() != '.' && dots < 3) {
            out.push_back(c);
            ++dots;
        } else {
            break;
        }
    }
    return out;
}

} // namespace

std::string installIntegrityIssue()
{
    const std::string root = appRootDir();
    if (root.empty()) {
        return std::string();
    }
    const std::string stamp = readFile(root + "\\runtime-stamp.txt");
    if (stamp.empty()) {
        return std::string(); // 包里没有这份清单:不做判断,免得误报
    }
    const std::string wantApp = stampValue(stamp, "app");
    if (!wantApp.empty() && wantApp != appVersion()) {
        return "安装目录里残留的是 " + wantApp + " 的清单,当前程序是 " + appVersion()
            + "(上次替换没有完成)";
    }
    const std::string wantUi = stampValue(stamp, "ui_xaml");
    const std::string actualUi = winAppSdkVersion();
    if (!wantUi.empty() && !leadingVersion(actualUi).empty()
        && leadingVersion(actualUi) != leadingVersion(wantUi)) {
        return "运行时与安装包不一致: 安装包要求 " + wantUi + ", 实际在用 " + actualUi;
    }
    // PRI 是 WinUI 的资源索引,程序运行期间被映射、无法覆盖 —— 正好用来识别
    // "新 exe + 旧资源"的半新半旧安装。实际文件名是 CCGSL.pri。
    const std::string wantPri = stampValue(stamp, "pri_size");
    const std::string actualPri = fileSizeText(root + "\\CCGSL.pri");
    if (!wantPri.empty() && wantPri != "0" && !actualPri.empty() && wantPri != actualPri) {
        return "界面资源文件 CCGSL.pri 与当前安装包不匹配。";
    }
    return std::string();
}

std::string systemReport()
{
    std::string report;
    report += "CCGSL 版本: " + std::string(kCcgslVersion) + "\n";
    report += "C++ 版本: C++20 (MSVC)\n";
    report += "Windows App SDK 版本: " + winAppSdkVersion() + "\n";
    const std::string integrity = installIntegrityIssue();
    report += "安装完整性: "
        + (integrity.empty() ? std::string("正常") : ("异常 —— " + integrity)) + "\n";
    report += "操作系统: " + osDisplayName() + "\n";
    const std::string cpu = cpuName();
    report += "CPU: " + (cpu.empty() ? std::string("Unknown") : cpu) + "\n";
    report += "架构: " + systemArchitecture() + "\n";
    report += "内存占用: " + std::to_string(processMemoryMB()) + " MB";
    return report;
}

} // namespace ccgsl
