#include "pch.h"

#include "CCGSLWin32Shell.h"

#include <cstdio>
#include <string>

namespace ccgsl {
std::string lastErrorText(const char* what)
{
    const DWORD code = GetLastError();
    return std::string(what) + " (WinError " + std::to_string(code) + ")";
}

namespace {

std::wstring quoteCrtArgument(const std::wstring& arg)
{
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) {
        return arg;
    }

    std::wstring out(1, L'"');
    size_t slashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++slashes;
            continue;
        }
        if (ch == L'"') {
            out.append(slashes * 2 + 1, L'\\');
        } else {
            out.append(slashes, L'\\');
        }
        out.push_back(ch);
        slashes = 0;
    }
    // Closing quotes consume an escape backslash unless trailing slashes are doubled.
    out.append(slashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

} // namespace

std::wstring buildWindowsCmdline(const std::vector<std::wstring>& args)
{
    std::wstring out;
    for (const auto& arg : args) {
        if (!out.empty()) {
            out.push_back(L' ');
        }
        out += quoteCrtArgument(arg);
    }
    return out;
}

std::wstring stripAnsi(const std::wstring& s)
{
    // 手写扫描,剥离全部 ANSI 转义:
    //   CSI: ESC [ 参数(0x30-0x3F)* 中间(0x20-0x2F)* 终止(0x40-0x7E)
    //        —— 覆盖 [29;120H / [K / [?2004l / [1;31m 等;
    //   OSC: ESC ] ... (BEL 或 ESC \),覆盖窗口标题序列;
    //   单独 ESC:丢弃。
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] != L'\x1b') {
            out += s[i++];
            continue;
        }
        if (i + 1 < s.size() && s[i + 1] == L'[') {
            size_t j = i + 2;
            while (j < s.size() && s[j] >= 0x30 && s[j] <= 0x3F) {
                ++j;
            }
            while (j < s.size() && s[j] >= 0x20 && s[j] <= 0x2F) {
                ++j;
            }
            if (j < s.size() && s[j] >= 0x40 && s[j] <= 0x7E) {
                i = j + 1;
            } else {
                i = j; // 不完整序列,整体丢弃。
            }
            continue;
        }
        if (i + 1 < s.size() && s[i + 1] == L']') {
            size_t j = i + 2;
            while (j < s.size()) {
                if (s[j] == L'\x07') {
                    ++j;
                    break;
                }
                if (s[j] == L'\x1b' && j + 1 < s.size() && s[j + 1] == L'\\') {
                    j += 2;
                    break;
                }
                ++j;
            }
            i = j;
            continue;
        }
        ++i; // 单个 ESC 丢弃。
    }
    return out;
}

// (原 fileUriFromPath 已删除)
// 本地图片不再经过 file:// URI:URI 层解百分号编码用的是系统 ANSI 码页,
// 目录名含非 ASCII 字符时解出乱码路径 —— 图片静默不显示、且不报错
// (实测:纯 ASCII 目录含空格正常,中文目录下核心卡片/标题栏图标全空)。
// 本地图片一律走 ccgsl::ui::bitmapFromLocalFile(宽路径读字节 + 内存流解码),
// 路径里有什么字符都不影响。这里刻意**不保留**这个助手,免得被再次误用。

} // namespace ccgsl
