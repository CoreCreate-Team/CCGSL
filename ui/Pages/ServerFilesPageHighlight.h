#pragma once

// ServerFilesPage 的 VS Code 风格语法着色工具(需在 pch.h 之后包含)。
//
// 内容理解:按扩展名选择语法(JSON/YAML/INI/XML/日志/Shell/PowerShell/
// mcfunction),扩展名不认识时按内容嗅探(JSON 对象开头、XML 声明、日志
// 时间戳+级别、key=value、key: value)。着色坐标一律基于 Document().GetText
// 返回的 UTF-16 宽字符串(与 RichEditBox GetRange 的字符坐标一一对应),
// 避免文件 CRLF 与文档内部换行表示不一致造成的偏移。
//
// 每次着色先整篇重置为默认前景色再重新扫描,保证编辑过程中颜色始终
// 与当前内容一致(实时着色由 ServerFilesPage 的 TextChanged 防抖调用)。

#include <string>
#include <vector>

#include "core/CCGSLCommon.h"

namespace winrt::CCGSL::implementation
{
    using namespace winrt;
    using namespace Microsoft::UI::Xaml;
    using namespace Microsoft::UI::Xaml::Controls;

    // 超大文件不进行实时着色(避免打字卡顿);加载时同样受此限制。
    // 全文着色的字符上限。降到 60 万:着色是**在 UI 线程上同步**跑的
    // (GetText 全文 + 整篇重置颜色 + 逐 token 上色,每次 setRangeColor 都是一次
    // COM 调用),百万级字符会让界面冻住数秒 —— 大日志本来也不需要逐 token 着色。
    constexpr size_t kMaxHighlightChars = 600000;

    struct Palette {
        Windows::UI::Color def;     // 默认前景(重置用)
        Windows::UI::Color key;     // 键名 / 标签名 / 段名
        Windows::UI::Color str;     // 字符串
        Windows::UI::Color num;     // 数字
        Windows::UI::Color kw;      // 布尔/null/关键字
        Windows::UI::Color comment; // 注释
        Windows::UI::Color ts;      // 日志时间戳
        Windows::UI::Color info;    // 日志 INFO 级
        Windows::UI::Color warn;    // 日志 WARN 级
        Windows::UI::Color err;     // 日志 ERROR 级 / 堆栈
        Windows::UI::Color dbg;     // 日志 DEBUG 级
        Windows::UI::Color var;     // 变量/属性名/锚点/选择器
    };

    Palette paletteForTheme(const RichEditBox& box)
    {
        ElementTheme theme = box.ActualTheme();
        if (theme == ElementTheme::Default) {
            theme = Application::Current().RequestedTheme() == ApplicationTheme::Light
                        ? ElementTheme::Light : ElementTheme::Dark;
        }
        if (theme == ElementTheme::Light) {
            // key #0451A5, str #A31515, num #098658, kw #0000FF, comment #008000
            return { {0xFF,0x1F,0x1F,0x1F}, {0xFF,0x04,0x51,0xA5}, {0xFF,0xA3,0x15,0x15},
                     {0xFF,0x09,0x86,0x58}, {0xFF,0x00,0x00,0xFF}, {0xFF,0x00,0x80,0x00},
                     {0xFF,0x6B,0x72,0x80}, {0xFF,0x25,0x63,0xEB}, {0xFF,0xB4,0x53,0x09},
                     {0xFF,0xDC,0x26,0x26}, {0xFF,0x9A,0x9A,0x9A}, {0xFF,0x26,0x7F,0x99} };
        }
        // key #9CDCFE, str #CE9178, num #B5CEA8, kw #C586C0, comment #6A9955
        return { {0xFF,0xD4,0xD4,0xD4}, {0xFF,0x9C,0xDC,0xFE}, {0xFF,0xCE,0x91,0x78},
                 {0xFF,0xB5,0xCE,0xA8}, {0xFF,0xC5,0x86,0xC0}, {0xFF,0x6A,0x99,0x55},
                 {0xFF,0x8B,0x94,0x9E}, {0xFF,0x58,0xA6,0xFF}, {0xFF,0xD2,0x99,0x22},
                 {0xFF,0xF8,0x51,0x49}, {0xFF,0x6E,0x76,0x81}, {0xFF,0x4E,0xC9,0xB0} };
    }

    void setRangeColor(const RichEditBox& box, int start, int end,
                       const Windows::UI::Color& c)
    {
        if (end <= start) {
            return;
        }
        auto range = box.Document().GetRange(start, end);
        Windows::UI::Color col = c;
        range.CharacterFormat().ForegroundColor(col);
    }

    bool isWordChar(wchar_t c)
    {
        return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z')
            || (c >= L'0' && c <= L'9') || c == L'_';
    }
    bool isNameChar(wchar_t c)
    {
        return isWordChar(c) || c == L'-' || c == L'.';
    }
    bool isSpace(wchar_t c)
    {
        return c == L' ' || c == L'\t';
    }
    bool isKeywordAt(const std::wstring& text, size_t k, size_t end,
                     const wchar_t* kw, size_t len)
    {
        if (k + len > end || text.compare(k, len, kw) != 0) {
            return false;
        }
        const bool before = k == 0 || !isWordChar(text[k - 1]);
        const bool after = k + len >= end || !isWordChar(text[k + len]);
        return before && after;
    }
    // 大小写不敏感的关键字匹配(bat 的 REM、日志级别等)。
    bool isKeywordIAt(const std::wstring& text, size_t k, size_t end,
                      const wchar_t* kw, size_t len)
    {
        if (k + len > end) {
            return false;
        }
        for (size_t i = 0; i < len; ++i) {
            wchar_t a = text[k + i];
            wchar_t b = kw[i];
            if (a >= L'A' && a <= L'Z') a += 32;
            if (b >= L'A' && b <= L'Z') b += 32;
            if (a != b) {
                return false;
            }
        }
        const bool before = k == 0 || !isWordChar(text[k - 1]);
        const bool after = k + len >= end || !isWordChar(text[k + len]);
        return before && after;
    }

    // 数字扫描:返回结束下标;不构成数字时返回 k(负数单独成词不着色)。
    size_t matchNumber(const std::wstring& text, size_t k, size_t end)
    {
        size_t i = k;
        if (i < end && text[i] == L'-') {
            ++i;
        }
        bool digits = false;
        while (i < end && text[i] >= L'0' && text[i] <= L'9') {
            ++i;
            digits = true;
        }
        if (i < end && text[i] == L'.' && i + 1 < end
            && text[i + 1] >= L'0' && text[i + 1] <= L'9') {
            ++i;
            while (i < end && text[i] >= L'0' && text[i] <= L'9') {
                ++i;
            }
            digits = true;
        }
        if (digits && i < end && (text[i] == L'e' || text[i] == L'E')) {
            size_t j = i + 1;
            if (j < end && (text[j] == L'+' || text[j] == L'-')) {
                ++j;
            }
            if (j < end && text[j] >= L'0' && text[j] <= L'9') {
                i = j + 1;
                while (i < end && text[i] >= L'0' && text[i] <= L'9') {
                    ++i;
                }
            }
        }
        return digits ? i : k;
    }

    // 行结束辅助:识别 \n / \r / \r\n,与文档内部换行表示无关。
    size_t findLineEnd(const std::wstring& w, size_t start, size_t total)
    {
        size_t k = start;
        while (k < total && w[k] != L'\r' && w[k] != L'\n') {
            ++k;
        }
        return k;
    }
    size_t skipLineEnd(const std::wstring& w, size_t k, size_t total)
    {
        if (k < total && w[k] == L'\r') {
            ++k;
        }
        if (k < total && w[k] == L'\n') {
            ++k;
        }
        return k;
    }

    // 引号字符串扫描:q 为引号字符,支持反斜杠转义。返回结束后的下标。
    size_t skipQuoted(const std::wstring& w, size_t k, size_t end, wchar_t q)
    {
        while (k < end && w[k] != q) {
            if (w[k] == L'\\' && k + 1 < end) {
                k += 2;
            } else {
                ++k;
            }
        }
        return k < end ? k + 1 : k;
    }

    // INI/YAML/TOML 值扫描:引号字符串、数字、布尔/null、行内注释、
    // 锚点/别名/标签(&name *name !!type)。
    void highlightValue(const RichEditBox& box, const std::wstring& text,
                        size_t start, size_t end, const Palette& p)
    {
        size_t k = start;
        while (k < end) {
            const wchar_t ch = text[k];
            if (ch == L'"' || ch == L'\'') {
                const size_t s = k;
                k = skipQuoted(text, k + 1, end, ch);
                setRangeColor(box, static_cast<int>(s), static_cast<int>(k), p.str);
                continue;
            }
            if (ch == L'#' || ch == L';') {
                setRangeColor(box, static_cast<int>(k), static_cast<int>(end), p.comment);
                break;
            }
            if (ch == L'&' || ch == L'*' || ch == L'!') {
                size_t j = k + 1;
                while (j < end && isNameChar(text[j])) {
                    ++j;
                }
                if (j > k + 1) {
                    setRangeColor(box, static_cast<int>(k), static_cast<int>(j), p.var);
                    k = j;
                    continue;
                }
            }
            if (ch == L'-' || (ch >= L'0' && ch <= L'9')) {
                const size_t ne = matchNumber(text, k, end);
                if (ne > k) {
                    setRangeColor(box, static_cast<int>(k), static_cast<int>(ne), p.num);
                    k = ne;
                    continue;
                }
            }
            if (isKeywordIAt(text, k, end, L"true", 4)) {
                setRangeColor(box, static_cast<int>(k), static_cast<int>(k + 4), p.kw);
                k += 4;
                continue;
            }
            if (isKeywordIAt(text, k, end, L"false", 5)) {
                setRangeColor(box, static_cast<int>(k), static_cast<int>(k + 5), p.kw);
                k += 5;
                continue;
            }
            if (isKeywordIAt(text, k, end, L"null", 4)) {
                setRangeColor(box, static_cast<int>(k), static_cast<int>(k + 4), p.kw);
                k += 4;
                continue;
            }
            if (isKeywordIAt(text, k, end, L"none", 4)) {
                setRangeColor(box, static_cast<int>(k), static_cast<int>(k + 4), p.kw);
                k += 4;
                continue;
            }
            ++k;
        }
    }

    // 跳过从 k(不含)开始的 JSON 字符串字面量(处理反斜杠转义),
    // 返回字符串结束后的索引。
    size_t skipJsonString(const std::wstring& w, size_t k, size_t total)
    {
        while (k < total && w[k] != L'"') {
            if (w[k] == L'\\' && k + 1 < total) {
                k += 2;
            } else {
                ++k;
            }
        }
        return k < total ? k + 1 : k;
    }

    // JSON 单遍扫描着色:键/字符串按冒号归属区分。
    void highlightJson(const RichEditBox& box, const std::wstring& w, size_t total,
                       const Palette& p)
    {
        size_t k = 0;
        while (k < total) {
            const wchar_t ch = w[k];
            if (ch == L'"') {
                const size_t start = k;
                k = skipJsonString(w, k + 1, total);
                size_t nk = k;
                while (nk < total && (w[nk] == L' ' || w[nk] == L'\t'
                                      || w[nk] == L'\r' || w[nk] == L'\n')) {
                    ++nk;
                }
                const bool isKey = nk < total && w[nk] == L':';
                setRangeColor(box, static_cast<int>(start), static_cast<int>(k),
                              isKey ? p.key : p.str);
                continue;
            }
            if (ch == L'-' || (ch >= L'0' && ch <= L'9')) {
                const size_t end = matchNumber(w, k, total);
                if (end > k) {
                    setRangeColor(box, static_cast<int>(k), static_cast<int>(end), p.num);
                    k = end;
                    continue;
                }
            }
            if (isKeywordAt(w, k, total, L"true", 4)) {
                setRangeColor(box, static_cast<int>(k), static_cast<int>(k + 4), p.kw);
                k += 4;
                continue;
            }
            if (isKeywordAt(w, k, total, L"false", 5)) {
                setRangeColor(box, static_cast<int>(k), static_cast<int>(k + 5), p.kw);
                k += 5;
                continue;
            }
            if (isKeywordAt(w, k, total, L"null", 4)) {
                setRangeColor(box, static_cast<int>(k), static_cast<int>(k + 4), p.kw);
                k += 4;
                continue;
            }
            ++k;
        }
    }

    // INI / properties / conf / cfg / toml / env:段名、键、值、注释。
    void highlightIni(const RichEditBox& box, const std::wstring& w, size_t total,
                      const Palette& p)
    {
        size_t lineStart = 0;
        while (lineStart < total) {
            const size_t lineEnd = findLineEnd(w, lineStart, total);
            size_t i = lineStart;
            while (i < lineEnd && isSpace(w[i])) {
                ++i;
            }
            if (i < lineEnd && (w[i] == L'#' || w[i] == L';')) {
                setRangeColor(box, static_cast<int>(i), static_cast<int>(lineEnd), p.comment);
            } else if (i < lineEnd && w[i] == L'[') {
                const size_t close = w.find(L']', i);
                if (close != std::wstring::npos && close < lineEnd) {
                    setRangeColor(box, static_cast<int>(i), static_cast<int>(close + 1), p.key);
                }
            } else {
                size_t sep = std::wstring::npos;
                bool inQ = false;
                wchar_t q = 0;
                for (size_t j = i; j < lineEnd; ++j) {
                    const wchar_t c = w[j];
                    if (inQ) {
                        if (c == L'\\') {
                            ++j;
                            continue;
                        }
                        if (c == q) {
                            inQ = false;
                        }
                        continue;
                    }
                    if (c == L'"' || c == L'\'') {
                        inQ = true;
                        q = c;
                        continue;
                    }
                    if (c == L'#' || c == L';') {
                        break;
                    }
                    if (c == L'=' || c == L':') {
                        sep = j;
                        break;
                    }
                }
                if (sep != std::wstring::npos && sep > i) {
                    setRangeColor(box, static_cast<int>(i), static_cast<int>(sep), p.key);
                    highlightValue(box, w, sep + 1, lineEnd, p);
                } else {
                    highlightValue(box, w, i, lineEnd, p);
                }
            }
            lineStart = skipLineEnd(w, lineEnd, total);
        }
    }

    // YAML:键、值、列表项、锚点/别名、块标量(| / >)按缩进整块着色。
    void highlightYaml(const RichEditBox& box, const std::wstring& w, size_t total,
                       const Palette& p)
    {
        size_t lineStart = 0;
        size_t blockIndent = 0;
        bool inBlockScalar = false;
        while (lineStart < total) {
            const size_t lineEnd = findLineEnd(w, lineStart, total);
            size_t i = lineStart;
            size_t indent = 0;
            while (i < lineEnd && (w[i] == L' ')) {
                ++i;
                ++indent;
            }
            const bool blank = i >= lineEnd;
            if (inBlockScalar) {
                if (blank || indent > blockIndent) {
                    // 空行与更深缩进行都属于块标量字符串。
                    setRangeColor(box, static_cast<int>(i), static_cast<int>(lineEnd), p.str);
                    lineStart = skipLineEnd(w, lineEnd, total);
                    continue;
                }
                inBlockScalar = false;
            }
            if (!blank && w[i] == L'#') {
                setRangeColor(box, static_cast<int>(i), static_cast<int>(lineEnd), p.comment);
                lineStart = skipLineEnd(w, lineEnd, total);
                continue;
            }
            // 列表项 "- key: value" / "- value"
            size_t keyStart = i;
            if (!blank && w[i] == L'-' && (i + 1 >= lineEnd || isSpace(w[i + 1]))) {
                setRangeColor(box, static_cast<int>(i), static_cast<int>(i + 1), p.kw);
                keyStart = i + 1;
                while (keyStart < lineEnd && isSpace(w[keyStart])) {
                    ++keyStart;
                }
            }
            size_t j = keyStart;
            while (j < lineEnd && isNameChar(w[j])) {
                ++j;
            }
            if (j > keyStart && j < lineEnd && w[j] == L':') {
                setRangeColor(box, static_cast<int>(keyStart), static_cast<int>(j), p.key);
                size_t v = j + 1;
                while (v < lineEnd && isSpace(w[v])) {
                    ++v;
                }
                if (v < lineEnd && (w[v] == L'|' || w[v] == L'>')
                    && (v + 1 >= lineEnd || isSpace(w[v + 1]) || w[v + 1] == L'#'
                        || w[v + 1] == L'\r' || w[v + 1] == L'\n')) {
                    // 块标量指示符:后续更深缩进的行整块作为字符串。
                    inBlockScalar = true;
                    blockIndent = indent;
                    // 指示符后的行内注释照常着色。
                    highlightValue(box, w, v + 1, lineEnd, p);
                } else {
                    highlightValue(box, w, j + 1, lineEnd, p);
                }
            } else {
                highlightValue(box, w, keyStart, lineEnd, p);
            }
            lineStart = skipLineEnd(w, lineEnd, total);
        }
    }

    // XML:标签名、属性名、属性字符串、注释、CDATA。
    void highlightXml(const RichEditBox& box, const std::wstring& w, size_t total,
                      const Palette& p)
    {
        size_t k = 0;
        while (k < total) {
            if (w.compare(k, 4, L"<!--") == 0) {
                const size_t close = w.find(L"-->", k + 4);
                const size_t end2 = close == std::wstring::npos ? total : close + 3;
                setRangeColor(box, static_cast<int>(k), static_cast<int>(end2), p.comment);
                k = end2;
                continue;
            }
            if (w.compare(k, 9, L"<![CDATA[") == 0) {
                const size_t close = w.find(L"]]>", k + 9);
                const size_t end2 = close == std::wstring::npos ? total : close + 3;
                setRangeColor(box, static_cast<int>(k), static_cast<int>(end2), p.str);
                k = end2;
                continue;
            }
            if (w[k] == L'<') {
                const size_t close = w.find(L'>', k);
                if (close == std::wstring::npos) {
                    break;
                }
                size_t nameStart = k + 1;
                // 处理 <?xml ...?> 与 </tag>
                if (nameStart < close && (w[nameStart] == L'/' || w[nameStart] == L'?'
                                          || w[nameStart] == L'!')) {
                    ++nameStart;
                }
                while (nameStart < close && isSpace(w[nameStart])) {
                    ++nameStart;
                }
                size_t nameEnd = nameStart;
                while (nameEnd < close && isNameChar(w[nameEnd])) {
                    ++nameEnd;
                }
                if (nameEnd > nameStart) {
                    setRangeColor(box, static_cast<int>(nameStart), static_cast<int>(nameEnd),
                                  p.key);
                }
                // 属性名(用变量色)与属性值字符串。
                size_t a = nameEnd;
                while (a < close) {
                    if (w[a] == L'"' || w[a] == L'\'') {
                        const wchar_t q = w[a];
                        const size_t s = a;
                        ++a;
                        while (a < close && w[a] != q) {
                            ++a;
                        }
                        if (a < close) {
                            ++a;
                        }
                        setRangeColor(box, static_cast<int>(s), static_cast<int>(a), p.str);
                        continue;
                    }
                    if (isNameChar(w[a])) {
                        size_t an = a;
                        while (an < close && isNameChar(w[an])) {
                            ++an;
                        }
                        // 属性名 = 后跟 '=' 的名称(等号前允许空白)。
                        size_t eq = an;
                        while (eq < close && isSpace(w[eq])) {
                            ++eq;
                        }
                        if (eq < close && w[eq] == L'=') {
                            setRangeColor(box, static_cast<int>(a), static_cast<int>(an), p.var);
                        }
                        a = an;
                        continue;
                    }
                    ++a;
                }
                k = close + 1;
                continue;
            }
            ++k;
        }
    }

    // 日志级别识别。返回共享枚举 ccgsl::LogLevel(F-546:原先这里与
    // levelColor、core 的 logLevelForLine 各用一套裸 int 0/1/2/3/4,
    // 级别表与取色隐式耦合);*len 为令牌长度。
    ccgsl::LogLevel matchLogLevel(const std::wstring& w, size_t k, size_t end, size_t* len)
    {
        struct Lv { const wchar_t* name; size_t n; ccgsl::LogLevel level; };
        static const Lv levels[] = {
            { L"INFORMATION", 11, ccgsl::LogLevel::Info },
            { L"CRITICAL", 8, ccgsl::LogLevel::Error },
            { L"EXCEPTION", 9, ccgsl::LogLevel::Error },
            { L"WARNING", 7, ccgsl::LogLevel::Warn },
            { L"NOTICE", 6, ccgsl::LogLevel::Info },
            { L"SEVERE", 6, ccgsl::LogLevel::Error },
            { L"FATAL", 5, ccgsl::LogLevel::Error },
            { L"ERROR", 5, ccgsl::LogLevel::Error },
            { L"TRACE", 5, ccgsl::LogLevel::Debug },
            { L"DEBUG", 5, ccgsl::LogLevel::Debug },
            { L"INFO", 4, ccgsl::LogLevel::Info },
            { L"WARN", 4, ccgsl::LogLevel::Warn },
            { L"FINE", 4, ccgsl::LogLevel::Debug },
            { L"ERR", 3, ccgsl::LogLevel::Error },
        };
        for (const auto& lv : levels) {
            if (isKeywordIAt(w, k, end, lv.name, lv.n)) {
                *len = lv.n;
                return lv.level;
            }
        }
        return ccgsl::LogLevel::None;
    }
    const Windows::UI::Color* levelColor(const Palette& p, ccgsl::LogLevel level)
    {
        switch (level) {
        case ccgsl::LogLevel::Info: return &p.info;
        case ccgsl::LogLevel::Warn: return &p.warn;
        case ccgsl::LogLevel::Error: return &p.err;
        case ccgsl::LogLevel::Debug: return &p.dbg;
        default: return nullptr;
        }
    }

    // 时间戳 HH:MM:SS(.mmm)? 匹配;命中返回长度,否则 0。
    size_t matchTime(const std::wstring& w, size_t k, size_t end)
    {
        auto dig = [&](size_t i, int n) {
            for (int t = 0; t < n; ++t) {
                if (i + t >= end || w[i + t] < L'0' || w[i + t] > L'9') {
                    return false;
                }
            }
            return true;
        };
        if (!dig(k, 2) || k + 2 >= end || w[k + 2] != L':') return 0;
        if (!dig(k + 3, 2) || k + 5 >= end || w[k + 5] != L':') return 0;
        if (!dig(k + 6, 2)) return 0;
        size_t len = 8;
        if (k + 8 < end && w[k + 8] == L'.') {
            size_t f = k + 9;
            while (f < end && w[f] >= L'0' && w[f] <= L'9') {
                ++f;
            }
            if (f > k + 9) {
                len = f - k;
            }
        }
        return len;
    }

    // 日志着色:Minecraft/BDS 风格 [时间] [线程/级别] 与通用 级别: 前缀、
    // 时间戳、异常堆栈行。
    void highlightLog(const RichEditBox& box, const std::wstring& w, size_t total,
                      const Palette& p)
    {
        size_t lineStart = 0;
        while (lineStart < total) {
            const size_t lineEnd = findLineEnd(w, lineStart, total);
            size_t i = lineStart;
            while (i < lineEnd && isSpace(w[i])) {
                ++i;
            }
            if (i >= lineEnd) {
                lineStart = skipLineEnd(w, lineEnd, total);
                continue;
            }
            // 堆栈行 "at xxx.yyy(...)" 与 "Caused by:"
            if (isKeywordAt(w, i, lineEnd, L"at", 2) && (i + 2 >= lineEnd || isSpace(w[i + 2]))) {
                size_t s = i + 3;
                while (s < lineEnd && isSpace(w[s])) {
                    ++s;
                }
                size_t e = s;
                while (e < lineEnd && !isSpace(w[e]) && w[e] != L'(' && w[e] != L'\r'
                       && w[e] != L'\n') {
                    ++e;
                }
                if (e > s) {
                    setRangeColor(box, static_cast<int>(s), static_cast<int>(e), p.err);
                }
                lineStart = skipLineEnd(w, lineEnd, total);
                continue;
            }
            if (isKeywordIAt(w, i, lineEnd, L"Caused", 6)) {
                size_t e = i + 6;
                while (e < lineEnd && isNameChar(w[e])) {
                    ++e;
                }
                setRangeColor(box, static_cast<int>(i), static_cast<int>(e), p.err);
                lineStart = skipLineEnd(w, lineEnd, total);
                continue;
            }
            if (isKeywordIAt(w, i, lineEnd, L"Stacktrace", 10)
                || isKeywordIAt(w, i, lineEnd, L"Exception", 9)) {
                setRangeColor(box, static_cast<int>(i), static_cast<int>(lineEnd), p.err);
                lineStart = skipLineEnd(w, lineEnd, total);
                continue;
            }
            // 扫描行内时间戳与级别令牌(可能位于 [..] 内)。
            size_t k = i;
            while (k < lineEnd) {
                const size_t tl = matchTime(w, k, lineEnd);
                if (tl > 0) {
                    setRangeColor(box, static_cast<int>(k),
                                  static_cast<int>(k + tl), p.ts);
                    k += tl;
                    continue;
                }
                size_t ll = 0;
                const ccgsl::LogLevel lc = matchLogLevel(w, k, lineEnd, &ll);
                if (lc != ccgsl::LogLevel::None) {
                    if (const auto* c = levelColor(p, lc)) {
                        setRangeColor(box, static_cast<int>(k),
                                      static_cast<int>(k + ll), *c);
                    }
                    k += ll;
                    continue;
                }
                ++k;
            }
            lineStart = skipLineEnd(w, lineEnd, total);
        }
    }

    // Shell(bat/cmd):REM/:: 注释、字符串、%VAR% 变量、数字。
    void highlightShell(const RichEditBox& box, const std::wstring& w, size_t total,
                        const Palette& p, bool bat)
    {
        size_t lineStart = 0;
        while (lineStart < total) {
            const size_t lineEnd = findLineEnd(w, lineStart, total);
            size_t i = lineStart;
            while (i < lineEnd && isSpace(w[i])) {
                ++i;
            }
            if (bat && isKeywordIAt(w, i, lineEnd, L"REM", 3)
                && (i + 3 >= lineEnd || isSpace(w[i + 3]))) {
                setRangeColor(box, static_cast<int>(i), static_cast<int>(lineEnd), p.comment);
                lineStart = skipLineEnd(w, lineEnd, total);
                continue;
            }
            if (bat && i + 1 < lineEnd && w[i] == L':' && w[i + 1] == L':') {
                setRangeColor(box, static_cast<int>(i), static_cast<int>(lineEnd), p.comment);
                lineStart = skipLineEnd(w, lineEnd, total);
                continue;
            }
            size_t k = i;
            while (k < lineEnd) {
                const wchar_t ch = w[k];
                if (ch == L'"' || ch == L'\'') {
                    const size_t s = k;
                    k = skipQuoted(w, k + 1, lineEnd, ch);
                    setRangeColor(box, static_cast<int>(s), static_cast<int>(k), p.str);
                    continue;
                }
                if (ch == L'$') {
                    size_t j = k + 1;
                    if (j < lineEnd && w[j] == L'{') {
                        ++j;
                    }
                    while (j < lineEnd && isWordChar(w[j])) {
                        ++j;
                    }
                    if (j < lineEnd && w[j] == L'}') {
                        ++j;
                    }
                    if (j > k + 1) {
                        setRangeColor(box, static_cast<int>(k), static_cast<int>(j), p.var);
                        k = j;
                        continue;
                    }
                }
                if (!bat && ch == L'#') {
                    setRangeColor(box, static_cast<int>(k), static_cast<int>(lineEnd), p.comment);
                    break;
                }
                if (bat && ch == L'%') {
                    const size_t close = w.find(L'%', k + 1);
                    if (close != std::wstring::npos && close < lineEnd && close > k + 1) {
                        setRangeColor(box, static_cast<int>(k),
                                      static_cast<int>(close + 1), p.var);
                        k = close + 1;
                        continue;
                    }
                }
                if (ch == L'-' || (ch >= L'0' && ch <= L'9')) {
                    const size_t ne = matchNumber(w, k, lineEnd);
                    if (ne > k) {
                        setRangeColor(box, static_cast<int>(k), static_cast<int>(ne), p.num);
                        k = ne;
                        continue;
                    }
                }
                ++k;
            }
            lineStart = skipLineEnd(w, lineEnd, total);
        }
    }

    // PowerShell:# 注释、<# #> 块注释、字符串、$var 变量、关键字、数字。
    void highlightPowerShell(const RichEditBox& box, const std::wstring& w, size_t total,
                             const Palette& p)
    {
        static const wchar_t* kws[] = {
            L"function", L"param", L"if", L"elseif", L"else", L"foreach", L"for",
            L"while", L"do", L"switch", L"return", L"try", L"catch", L"finally",
            L"throw", L"break", L"continue", L"in", L"begin", L"process", L"end",
        };
        size_t k = 0;
        while (k < total) {
            if (w.compare(k, 2, L"<#") == 0) {
                const size_t close = w.find(L"#>", k + 2);
                const size_t end2 = close == std::wstring::npos ? total : close + 2;
                setRangeColor(box, static_cast<int>(k), static_cast<int>(end2), p.comment);
                k = end2;
                continue;
            }
            if (w[k] == L'#') {
                const size_t end2 = findLineEnd(w, k, total);
                setRangeColor(box, static_cast<int>(k), static_cast<int>(end2), p.comment);
                k = end2;
                continue;
            }
            if (w[k] == L'"' || w[k] == L'\'') {
                const wchar_t q = w[k];
                const size_t s = k;
                k = skipQuoted(w, k + 1, total, q);
                setRangeColor(box, static_cast<int>(s), static_cast<int>(k), p.str);
                continue;
            }
            if (w[k] == L'$') {
                size_t j = k + 1;
                if (j < total && w[j] == L'{') {
                    ++j;
                }
                while (j < total && isWordChar(w[j])) {
                    ++j;
                }
                if (j < total && w[j] == L'}') {
                    ++j;
                }
                if (j > k + 1) {
                    setRangeColor(box, static_cast<int>(k), static_cast<int>(j), p.var);
                    k = j;
                    continue;
                }
            }
            if (w[k] == L'-' || (w[k] >= L'0' && w[k] <= L'9')) {
                const size_t ne = matchNumber(w, k, total);
                if (ne > k) {
                    setRangeColor(box, static_cast<int>(k), static_cast<int>(ne), p.num);
                    k = ne;
                    continue;
                }
            }
            bool matched = false;
            for (const auto* kw : kws) {
                const size_t n = wcslen(kw);
                if (isKeywordIAt(w, k, total, kw, n)) {
                    setRangeColor(box, static_cast<int>(k), static_cast<int>(k + n), p.kw);
                    k += n;
                    matched = true;
                    break;
                }
            }
            if (matched) {
                continue;
            }
            ++k;
        }
    }

    // mcfunction:# 注释、字符串、选择器 @a/@e/...、关键字、~^ 相对坐标。
    void highlightMcFunction(const RichEditBox& box, const std::wstring& w, size_t total,
                             const Palette& p)
    {
        static const wchar_t* kws[] = {
            L"execute", L"run", L"if", L"unless", L"as", L"at", L"positioned",
            L"align", L"anchored", L"facing", L"in", L"rotated", L"summon",
            L"give", L"tp", L"teleport", L"say", L"tellraw", L"title",
            L"playsound", L"scoreboard", L"tag", L"effect", L"particle",
            L"setblock", L"fill", L"clone", L"function", L"schedule",
            L"return", L"data", L"kill", L"spawnpoint", L"setworldspawn",
        };
        size_t lineStart = 0;
        while (lineStart < total) {
            const size_t lineEnd = findLineEnd(w, lineStart, total);
            size_t k = lineStart;
            while (k < lineEnd) {
                const wchar_t ch = w[k];
                if (ch == L'#') {
                    setRangeColor(box, static_cast<int>(k), static_cast<int>(lineEnd), p.comment);
                    break;
                }
                if (ch == L'"' || ch == L'\'') {
                    const size_t s = k;
                    k = skipQuoted(w, k + 1, lineEnd, ch);
                    setRangeColor(box, static_cast<int>(s), static_cast<int>(k), p.str);
                    continue;
                }
                if (ch == L'@') {
                    // @a @e @p @r @s,可选 [..] 选择器参数整体着色。
                    size_t j = k + 1;
                    if (j < lineEnd && (w[j] == L'a' || w[j] == L'e' || w[j] == L'p'
                                        || w[j] == L'r' || w[j] == L's')) {
                        ++j;
                        if (j < lineEnd && w[j] == L'[') {
                            while (j < lineEnd && w[j] != L']') {
                                ++j;
                            }
                            if (j < lineEnd) {
                                ++j;
                            }
                        }
                        setRangeColor(box, static_cast<int>(k), static_cast<int>(j), p.var);
                        k = j;
                        continue;
                    }
                }
                if (ch == L'~' || ch == L'^') {
                    size_t ne = matchNumber(w, k + 1, lineEnd);
                    if (ne > k + 1) {
                        setRangeColor(box, static_cast<int>(k), static_cast<int>(ne), p.num);
                        k = ne;
                        continue;
                    }
                }
                if (ch == L'-' || (ch >= L'0' && ch <= L'9')) {
                    const size_t ne = matchNumber(w, k, lineEnd);
                    if (ne > k) {
                        setRangeColor(box, static_cast<int>(k), static_cast<int>(ne), p.num);
                        k = ne;
                        continue;
                    }
                }
                bool matched = false;
                for (const auto* kw : kws) {
                    const size_t n = wcslen(kw);
                    if (isKeywordIAt(w, k, lineEnd, kw, n)) {
                        setRangeColor(box, static_cast<int>(k), static_cast<int>(k + n), p.kw);
                        k += n;
                        matched = true;
                        break;
                    }
                }
                if (matched) {
                    continue;
                }
                ++k;
            }
            lineStart = skipLineEnd(w, lineEnd, total);
        }
    }

    // 内容嗅探:扩展名不认识时根据内容猜测语法。
    char sniffMode(const std::wstring& w, size_t total)
    {
        size_t k = 0;
        if (k + 3 <= total && w[k] == 0xFEFF) { // BOM
            ++k;
        }
        while (k < total && isSpace(w[k])) {
            ++k;
        }
        if (k >= total) {
            return 0;
        }
        if (w[k] == L'{' || w[k] == L'[') {
            return 'j';
        }
        if (w.compare(k, 5, L"<?xml") == 0 || (w[k] == L'<' && k + 1 < total
            && ((w[k + 1] >= L'a' && w[k + 1] <= L'z')
                || (w[k + 1] >= L'A' && w[k + 1] <= L'Z')))) {
            return 'x';
        }
        if (w.compare(k, 2, L"#!") == 0) {
            return 's';
        }
        // 前 40 行统计:日志时间戳/级别、key=value、key: value。
        int ini = 0, yaml = 0, log = 0, lines = 0;
        size_t ls = k;
        while (ls < total && lines < 40) {
            const size_t le = findLineEnd(w, ls, total);
            size_t i = ls;
            while (i < le && isSpace(w[i])) {
                ++i;
            }
            if (i < le && w[i] == L'[') {
                size_t j = i + 1;
                bool hasTime = false;
                while (j < le && w[j] != L']') {
                    if (!hasTime && matchTime(w, j, le) > 0) {
                        hasTime = true;
                    }
                    ++j;
                }
                if (hasTime) {
                    ++log;
                }
            } else {
                size_t eq = std::wstring::npos, colon = std::wstring::npos;
                for (size_t j = i; j < le; ++j) {
                    if (w[j] == L'=' && eq == std::wstring::npos) {
                        eq = j;
                    } else if (w[j] == L':' && colon == std::wstring::npos) {
                        colon = j;
                    }
                }
                if (eq != std::wstring::npos && (colon == std::wstring::npos || eq < colon)) {
                    ++ini;
                } else if (colon != std::wstring::npos && i < colon) {
                    ++yaml;
                }
            }
            ++lines;
            ls = skipLineEnd(w, le, total);
        }
        if (log > 0 && log >= ini && log >= yaml) {
            return 'L';
        }
        if (ini > 0 && ini >= yaml) {
            return 'i';
        }
        if (yaml > 0) {
            return 'y';
        }
        return 0;
    }

    // 统一入口:从文档取当前文本(坐标与 GetRange 一致),整篇重置默认色,
    // 再按 mode 分发着色。mode==0 时尝试内容嗅探。
    void highlightText(const RichEditBox& box, char mode)
    {
        try {
            winrt::hstring text;
            box.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, text);
            const std::wstring w(text.c_str(), text.size());
            const size_t total = w.size();
            const Palette p = paletteForTheme(box);
            if (total == 0) {
                return;
            }
            if (total > kMaxHighlightChars) {
                setRangeColor(box, 0, static_cast<int>(total), p.def);
                return;
            }
            if (mode == 0) {
                mode = sniffMode(w, total);
            }
            if (mode != 'j' && mode != 'y' && mode != 'i' && mode != 'x'
                && mode != 'L' && mode != 's' && mode != 'b' && mode != 'p'
                && mode != 'f') {
                setRangeColor(box, 0, static_cast<int>(total), p.def);
                return;
            }
            // 先整篇重置,再着色,保证编辑后颜色与实际内容一致。
            setRangeColor(box, 0, static_cast<int>(total), p.def);
            switch (mode) {
            case 'j': highlightJson(box, w, total, p); break;
            case 'y': highlightYaml(box, w, total, p); break;
            case 'i': highlightIni(box, w, total, p); break;
            case 'x': highlightXml(box, w, total, p); break;
            case 'L': highlightLog(box, w, total, p); break;
            case 's': highlightShell(box, w, total, p, false); break;
            case 'b': highlightShell(box, w, total, p, true); break;
            case 'p': highlightPowerShell(box, w, total, p); break;
            case 'f': highlightMcFunction(box, w, total, p); break;
            default: break;
            }
        } catch (...) {
        }
    }
}
