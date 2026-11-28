#include "pch.h"

#include "CCGSLEncoding.h"
#include "CCGSLWin32Shell.h"   // decodeServerOutput 收尾要 stripAnsi

#include <string>
#include <utility>

namespace ccgsl {
namespace {

// 最近一次编码转换失败的中文诊断(线程局部,见 lastEncodingError)。
thread_local std::string t_lastEncodingError;

// 核心转换:失败返回 false,out 不会被半成品污染。
bool convertMbToWide(UINT codePage, DWORD flags, const std::string& s, std::wstring& out)
{
    out.clear();
    if (s.empty()) {
        return true;
    }
    const int size = MultiByteToWideChar(codePage, flags, s.data(),
                                         static_cast<int>(s.size()), nullptr, 0);
    if (size <= 0) {
        return false;
    }
    std::wstring wide(static_cast<size_t>(size), L'\0');
    const int written = MultiByteToWideChar(codePage, flags, s.data(),
                                            static_cast<int>(s.size()), wide.data(), size);
    if (written <= 0) {
        return false;
    }
    wide.resize(static_cast<size_t>(written));
    out = std::move(wide);
    return true;
}

bool convertWideToMb(UINT codePage, DWORD flags, const std::wstring& s, std::string& out)
{
    out.clear();
    if (s.empty()) {
        return true;
    }
    const int size = WideCharToMultiByte(codePage, flags, s.data(),
                                         static_cast<int>(s.size()), nullptr, 0,
                                         nullptr, nullptr);
    if (size <= 0) {
        return false;
    }
    std::string narrow(static_cast<size_t>(size), '\0');
    const int written = WideCharToMultiByte(codePage, flags, s.data(),
                                             static_cast<int>(s.size()), narrow.data(), size,
                                             nullptr, nullptr);
    if (written <= 0) {
        return false;
    }
    narrow.resize(static_cast<size_t>(written));
    out = std::move(narrow);
    return true;
}

} // namespace

const std::string& lastEncodingError()
{
    return t_lastEncodingError;
}

void clearEncodingError()
{
    t_lastEncodingError.clear();
}

bool utf8ToWideChecked(const std::string& s, std::wstring& out, std::string& error)
{
    if (convertMbToWide(CP_UTF8, MB_ERR_INVALID_CHARS, s, out)) {
        error.clear();
        return true;
    }
    error = "UTF-8 → 宽字符转换失败:输入含非法 UTF-8 字节序列,Win32 错误码 "
            + std::to_string(GetLastError());
    return false;
}

bool wideToUtf8Checked(const std::wstring& s, std::string& out, std::string& error)
{
    if (convertWideToMb(CP_UTF8, WC_ERR_INVALID_CHARS, s, out)) {
        error.clear();
        return true;
    }
    error = "宽字符 → UTF-8 转换失败:含未配对的代理项(无效 UTF-16),Win32 错误码 "
            + std::to_string(GetLastError());
    return false;
}

std::wstring utf8ToWide(const std::string& s)
{
    if (s.empty()) {
        return std::wstring();
    }
    std::wstring wide;
    std::string error;
    if (utf8ToWideChecked(s, wide, error)) {
        t_lastEncodingError.clear();
        return wide;
    }
    // 兼容回退:旧配置或第三方工具可能写入 GBK 窄路径。按 CP_ACP 再解释
    // 一次,并把诊断留下(不静默、不返回空串)。
    if (convertMbToWide(CP_ACP, 0, s, wide)) {
        t_lastEncodingError = error + ";已回退按系统 ANSI(CP_ACP)解释";
        return wide;
    }
    t_lastEncodingError = error + ";回退 CP_ACP 亦失败,已按字节逐一扩展(可能乱码)";
    return std::wstring(s.begin(), s.end());
}

std::string wideToUtf8(const std::wstring& s)
{
    if (s.empty()) {
        return std::string();
    }
    std::string out;
    std::string error;
    if (wideToUtf8Checked(s, out, error)) {
        t_lastEncodingError.clear();
        return out;
    }
    if (convertWideToMb(CP_ACP, 0, s, out)) {
        t_lastEncodingError = error + ";已回退按系统 ANSI(CP_ACP)窄化";
        return out;
    }
    t_lastEncodingError = error + ";回退 CP_ACP 亦失败,已按字节逐一截断(可能乱码)";
    out.clear();
    out.reserve(s.size());
    for (const wchar_t ch : s) {
        out.push_back(static_cast<char>(ch & 0xFF));
    }
    return out;
}

std::filesystem::path fsPath(const std::string& utf8Path)
{
    // 绝不使用 path(std::string):那会按 CP_ACP(中文系统 = GBK)解释
    // UTF-8 字节,生成乱码路径。
    return std::filesystem::path(utf8ToWide(utf8Path));
}

std::string fsPathUtf8(const std::filesystem::path& p)
{
    // 绝不使用 path::string()/generic_string():那会按 CP_ACP 窄化。
    return wideToUtf8(p.wstring());
}

std::string fsFileNameUtf8(const std::filesystem::path& p)
{
    return fsPathUtf8(p.filename());
}

std::wstring decodeServerOutput(const std::string& data, const std::string& encoding)
{
    UINT codePage = CP_ACP;
    if (encoding == "utf-8") {
        codePage = CP_UTF8;
    } else if (encoding == "GB18030") {
        codePage = 54936; // GB18030
    } else if (encoding == "ansi") {
        codePage = CP_ACP;
    } else if (encoding == "utf-16le" || encoding == "utf-16") {
        // UTF-16LE(Windows 控制台程序默认宽字符流):直接按 wchar_t 解析。
        const auto* p = reinterpret_cast<const wchar_t*>(data.data());
        const size_t n = data.size() / sizeof(wchar_t);
        if (n == 0) {
            return std::wstring();
        }
        const size_t off = (n > 0 && p[0] == 0xFEFF) ? 1 : 0;
        return stripAnsi(std::wstring(p + off, n - off));
    } else if (encoding == "utf-16be") {
        // UTF-16BE:按字节序翻转后同 UTF-16LE 处理。
        std::wstring wide;
        wide.reserve(data.size() / 2);
        for (size_t i = 0; i + 1 < data.size(); i += 2) {
            wide.push_back(static_cast<wchar_t>(
                (static_cast<unsigned char>(data[i]) << 8)
                | static_cast<unsigned char>(data[i + 1])));
        }
        if (!wide.empty() && wide[0] == 0xFEFF) {
            wide.erase(wide.begin());
        }
        return stripAnsi(wide);
    }
    if (data.empty()) {
        return std::wstring();
    }
    std::wstring wide;
    // 长路径/长输出:不再静默按字节扩展,先按配置代码页解,失败再回退
    // CP_ACP,仍失败才逐字节扩展,并把中文诊断留在 lastEncodingError()。
    if (convertMbToWide(codePage, 0, data, wide)) {
        // 服务端(Forge/Arclight/ModernFix 等)控制台流带 ANSI 转义序列(光标
        // 定位/清行/颜色/窗口标题等),与编码无关都必须剥离,否则快捷终端乱码。
        return stripAnsi(wide);
    }
    if (codePage != CP_ACP && convertMbToWide(CP_ACP, 0, data, wide)) {
        t_lastEncodingError = "服务端输出按配置编码解码失败,已回退按系统 ANSI(CP_ACP)解释"
                              "(输出可能乱码,可在「服务器设置 → 输出解码」改为 GB18030/utf-8)";
        return stripAnsi(wide);
    }
    t_lastEncodingError = "服务端输出无法按任何代码页解码(输出可能乱码),"
                          "Win32 错误码 " + std::to_string(GetLastError());
    return stripAnsi(std::wstring(data.begin(), data.end()));
}

} // namespace ccgsl
