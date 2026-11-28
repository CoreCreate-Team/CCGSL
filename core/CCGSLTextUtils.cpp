#include "pch.h"

#include "CCGSLTextUtils.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <sstream>
#include <string>

namespace ccgsl {
std::string toLower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(::tolower(c)); });
    return s;
}

bool iequals(const std::string& a, const std::string& b)
{
    return toLower(a) == toLower(b);
}

std::string trim(const std::string& s)
{
    size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return std::string();
    }
    size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

std::vector<std::string> splitLines(const std::string& s)
{
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        const size_t nl = s.find('\n', start);
        if (nl == std::string::npos) {
            std::string rest = s.substr(start);
            if (!rest.empty()) {
                out.push_back(rest);
            }
            break;
        }
        std::string line = s.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        out.push_back(line);
        start = nl + 1;
    }
    return out;
}

bool startsWith(const std::string& s, const std::string& prefix)
{
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool endsWith(const std::string& s, const std::string& suffix)
{
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string humanBytes(double bytes)
{
    if (bytes <= 0) {
        return std::string();
    }
    static const char* kUnits[] = {"B", "KB", "MB", "GB", "TB", "PB"};
    double v = bytes;
    int u = 0;
    while (v >= 1024.0 && u < 5) {
        v /= 1024.0;
        ++u;
    }
    char buf[40];
    snprintf(buf, sizeof(buf), "%.1f %s", v, kUnits[u]);
    return buf;
}

std::string urlEncode(const std::string& s)
{
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += kHex[(c >> 4) & 0xF];
            out += kHex[c & 0xF];
        }
    }
    return out;
}

// 按 UTF-8 字符边界截断:返回不超过 maxBytes 字节、且不以续字节结尾的前缀。
// 单一实现(原先 McSearch/LocalAgent/Skills/sanitizeFileName 各写一遍同样的
// 回退循环):字节级 substr 会把多字节字符切半产生非法序列,下游 nlohmann
// dump 抛 type_error.316、XAML 显示乱码、文件名变成非法字节序列。
// 不追加任何省略号/后缀:要不要加提示由调用方按自己的文案决定。
std::string utf8Truncate(const std::string& s, size_t maxBytes)
{
    if (s.size() <= maxBytes) {
        return s;
    }
    size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
        --cut; // 回退越过 UTF-8 续字节
    }
    return s.substr(0, cut);
}

// 任意字节序列 → 合法 UTF-8:非法序列整体替换为 U+FFFD。
// 单一实现:Agent 边界(工具结果/历史消息)与 MCP 工具结果共用——第三方
// 网页混入的 GBK 字节直接塞进 JSON 会让 nlohmann dump 抛 type_error.316。
std::string sanitizeUtf8(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = p[i];
        size_t need = 0;
        if (c < 0x80) {
            need = 0;
        } else if ((c & 0xE0) == 0xC0) {
            need = 1;
        } else if ((c & 0xF0) == 0xE0) {
            need = 2;
        } else if ((c & 0xF8) == 0xF0) {
            need = 3;
        } else {
            out += "\xEF\xBF\xBD";
            ++i;
            continue;
        }
        if (i + need >= n) {
            out += "\xEF\xBF\xBD";
            ++i;
            continue;
        }
        bool ok = true;
        for (size_t j = 1; j <= need; ++j) {
            if ((p[i + j] & 0xC0) != 0x80) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            out += "\xEF\xBF\xBD";
            ++i;
            continue;
        }
        out.append(s, i, need + 1);
        i += need + 1;
    }
    return out;
}

// 镜像/接口文本 → 可安全进入 UI 的文本(详见头文件声明)。
std::string sanitizeUiText(const std::string& s, size_t maxChars)
{
    const std::string clean = sanitizeUtf8(s);
    std::string out;
    out.reserve(clean.size());
    size_t chars = 0;
    size_t i = 0;
    while (i < clean.size()) {
        const unsigned char c = static_cast<unsigned char>(clean[i]);
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
        }
        if (i + len > clean.size()) {
            break; // 残缺序列:sanitizeUtf8 已处理,这里只做保守收尾
        }
        // 独立代理区码位(U+D800–U+DFFF)在 UTF-8 里是 ED A0..BF ..:
        // Windows 侧按「非法 UTF-16」处理,统一替换为 U+FFFD。
        if (len == 3 && c == 0xED
            && (static_cast<unsigned char>(clean[i + 1]) & 0xE0) == 0xA0) {
            out += "\xEF\xBF\xBD";
            i += 3;
            ++chars;
            if (chars >= maxChars) {
                break;
            }
            continue;
        }
        if (chars >= maxChars) {
            break;
        }
        out.append(clean, i, len);
        i += len;
        ++chars;
    }
    if (i < clean.size() && chars > 0) {
        out += "…";
    }
    return out;
}

// 日志行 → 级别(单一实现:控制台着色等共用级别分类;子串关键字匹配)。
LogLevel logLevelForLine(const std::wstring& line)
{
    std::wstring lower;
    lower.reserve(line.size());
    for (const wchar_t c : line) {
        lower.push_back(static_cast<wchar_t>(std::towlower(c)));
    }
    if (lower.find(L"severe") != std::wstring::npos
        || lower.find(L"error") != std::wstring::npos) {
        return LogLevel::Error;
    }
    if (lower.find(L"warn") != std::wstring::npos) {
        return LogLevel::Warn;
    }
    if (lower.find(L"info") != std::wstring::npos) {
        return LogLevel::Info;
    }
    if (lower.find(L"debug") != std::wstring::npos) {
        return LogLevel::Debug;
    }
    return LogLevel::None;
}

// 服务器/文件名净化(单一实现):剔除控制字符,Windows 非法文件名字符
// <>"|?*:/\ 替换为 '_',去尾随空格/点,结果为空用 fallback,超 maxLen 截断。
std::string sanitizeFileName(const std::string& name, size_t maxLen,
                             const std::string& fallback)
{
    std::string out;
    out.reserve(name.size());
    for (const char c : name) {
        if (static_cast<unsigned char>(c) < 0x20) {
            continue;
        }
        if (c == '<' || c == '>' || c == ':' || c == '"' || c == '/'
            || c == '\\' || c == '|' || c == '?' || c == '*') {
            out += '_';
        } else {
            out += c;
        }
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
        out.pop_back();
    }
    if (out.empty()) {
        out = fallback;
    }
    if (out.size() > maxLen) {
        // 按 UTF-8 字符边界截断:避免把多字节字符切半(文件名为非法字节序列)。
        out = utf8Truncate(out, maxLen);
    }
    return out;
}

bool hasIllegalFileNameChars(const std::string& name)
{
    return name.find_first_of("\\/:*?\"<>|") != std::string::npos;
}

std::string javaDisplayLabel(const std::string& path, const std::string& version)
{
    std::string label = path;
    if (!version.empty()) {
        label += "  (Java " + version + ")";
    }
    return label;
}

// server.properties 风格 key=value 解析(单一实现):# 注释与空行跳过,
// key/value 去空白,重复 key 后者覆盖。按行解析的实体在这里,map 视图由
// parseKeyValueLines 建在它之上 —— 这样"哪些行算条目"只有一份规则。
std::vector<std::pair<std::string, std::string>> parseKeyValueLinesOrdered(
    const std::string& content)
{
    std::vector<std::pair<std::string, std::string>> out;
    std::istringstream ss(content);
    std::string line;
    while (std::getline(ss, line)) {
        const std::string t = trim(line);
        if (t.empty() || t[0] == '#') {
            continue;
        }
        const size_t eq = t.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = trim(t.substr(0, eq));
        if (!key.empty()) {
            out.emplace_back(key, trim(t.substr(eq + 1)));
        }
    }
    return out;
}

std::map<std::string, std::string> parseKeyValueLines(const std::string& content)
{
    std::map<std::string, std::string> out;
    for (auto& kv : parseKeyValueLinesOrdered(content)) {
        // 后者覆盖(与收敛前逐字相同:同一 key 出现多次时最后一次生效)。
        out[kv.first] = kv.second;
    }
    return out;
}

} // namespace ccgsl
