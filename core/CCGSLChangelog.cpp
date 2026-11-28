#include "pch.h"
#include "CCGSLChangelog.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLSystemInfo.h"
#include "CCGSLVersion.h"

#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace ccgsl {

namespace {

// 落盘正文上限:更新说明是给用户看的摘要,几 KB 足够;不设上限时
// 整篇超长说明会把 JSON、配置文件与日志一起撑大。
constexpr size_t kMaxStoredChars = 4000;

// 读取保护:待展示文件是我们自己写的(几百字节到几 KB)。明显超大的文件
// 只可能是被别的东西覆盖/塞满了,当作损坏跳过,不去解析。
constexpr size_t kMaxFileBytes = 1024 * 1024;

// 码位 → UTF-8(实体还原用;不依赖任何第三方转码)。
void appendUtf8(std::string& out, unsigned int cp)
{
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// HTML 实体还原(命名 + 十进制 + 十六进制)。未识别的实体原样保留 ——
// 宁可让用户看到一个 "&foo;",也不要把正文吃掉。
std::string decodeEntities(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] != '&') {
            out.push_back(s[i++]);
            continue;
        }
        const size_t semi = s.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 12) {
            out.push_back(s[i++]);
            continue;
        }
        const std::string ent = s.substr(i + 1, semi - i - 1);
        if (ent.empty()) {
            out.push_back(s[i++]);
            continue;
        }
        if (ent[0] == '#') {
            unsigned int cp = 0;
            bool ok = ent.size() > 1;
            if (ok && (ent[1] == 'x' || ent[1] == 'X')) {
                ok = ent.size() > 2;
                for (size_t k = 2; ok && k < ent.size(); ++k) {
                    const char c = ent[k];
                    if (c >= '0' && c <= '9') {
                        cp = cp * 16 + static_cast<unsigned int>(c - '0');
                    } else if (c >= 'a' && c <= 'f') {
                        cp = cp * 16 + static_cast<unsigned int>(c - 'a' + 10);
                    } else if (c >= 'A' && c <= 'F') {
                        cp = cp * 16 + static_cast<unsigned int>(c - 'A' + 10);
                    } else {
                        ok = false;
                    }
                }
            } else {
                for (size_t k = 1; ok && k < ent.size(); ++k) {
                    const char c = ent[k];
                    if (c >= '0' && c <= '9') {
                        cp = cp * 10 + static_cast<unsigned int>(c - '0');
                    } else {
                        ok = false;
                    }
                }
            }
            if (ok && cp > 0 && cp <= 0x10FFFF) {
                appendUtf8(out, cp);
                i = semi + 1;
                continue;
            }
            out.push_back(s[i++]);
            continue;
        }
        static const std::pair<const char*, const char*> kNamed[] = {
            {"amp", "&"},   {"lt", "<"},     {"gt", ">"},     {"quot", "\""},
            {"apos", "'"},  {"nbsp", " "},   {"ensp", " "},   {"emsp", " "},
            {"middot", "·"}, {"mdash", "—"}, {"ndash", "–"},  {"hellip", "…"},
            {"ldquo", "“"}, {"rdquo", "”"},  {"lsquo", "‘"},  {"rsquo", "’"},
            {"times", "×"}, {"laquo", "«"},  {"raquo", "»"},  {"copy", "©"},
        };
        bool hit = false;
        for (const auto& [name, text] : kNamed) {
            if (ent == name) {
                out += text;
                hit = true;
                break;
            }
        }
        if (!hit) {
            out.push_back(s[i++]);
            continue;
        }
        i = semi + 1;
    }
    return out;
}

// 块级标签:开/闭标签都当换行,避免 "<p>a</p><p>b</p>" 在纯文本里粘成一行。
bool isBlockTag(const std::string& name)
{
    static const char* kBlocks[] = {
        "br",   "p",     "div",  "li",   "ul",     "ol",   "tr",   "table",
        "h1",   "h2",    "h3",   "h4",   "h5",     "h6",   "hr",   "pre",
        "blockquote", "section", "article", "header", "footer", "figure",
    };
    for (const char* b : kBlocks) {
        if (name == b) {
            return true;
        }
    }
    return false;
}

// Markdown 装饰符清理:纯文本展示时 ** __ `` ~~ 与链接语法都是噪声。
// 只处理成对的强调符与完整链接,单个 '_'/'*'(文件名、通配符)原样保留。
std::string stripMarkdown(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const char c = s[i];
        const bool image = (c == '!' && i + 1 < s.size() && s[i + 1] == '[');
        if (image || c == '[') {
            const size_t labelStart = image ? i + 2 : i + 1;
            const size_t close = s.find(']', labelStart);
            if (close != std::string::npos && close + 1 < s.size() && s[close + 1] == '(') {
                const size_t end = s.find(')', close + 2);
                if (end != std::string::npos) {
                    const std::string label = trim(s.substr(labelStart, close - labelStart));
                    const std::string url = trim(s.substr(close + 2, end - close - 2));
                    if (image) {
                        out += label; // 图片只留替代文字,URL 没有展示价值
                    } else if (label.empty() || label == url) {
                        out += url;
                    } else {
                        out += label + " (" + url + ")";
                    }
                    i = end + 1;
                    continue;
                }
            }
            out.push_back(c);
            ++i;
            continue;
        }
        // 成对的强调/删除线/行内代码标记(**、__、~~、`):丢掉标记本身。
        if (c == '`' || c == '~') {
            ++i;
            continue;
        }
        if ((c == '*' || c == '_') && i + 1 < s.size() && s[i + 1] == c) {
            ++i;
            while (i < s.size() && s[i] == c) {
                ++i;
            }
            continue;
        }
        out.push_back(c);
        ++i;
    }
    return out;
}

// 逐行去空白 + 压缩连续空行(HTML 转换会留下成串空行)。
std::string collapseLines(const std::string& text)
{
    std::vector<std::string> lines;
    for (const auto& rawLine : splitLines(text)) {
        lines.push_back(trim(rawLine));
    }
    std::string out;
    int blanks = 0;
    for (const auto& line : lines) {
        if (line.empty()) {
            ++blanks;
            continue;
        }
        // 标题井号(## 更新内容)在纯文本里只留文字。
        std::string lineText = line;
        size_t hashes = 0;
        while (hashes < lineText.size() && lineText[hashes] == '#') {
            ++hashes;
        }
        if (hashes > 0 && hashes < lineText.size() && lineText[hashes] == ' ') {
            lineText = trim(lineText.substr(hashes));
        }
        if (!out.empty()) {
            out += blanks > 0 ? "\n\n" : "\n";
        }
        out += lineText;
        blanks = 0;
    }
    return out;
}

std::string nowStamp()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth,
                  st.wDay, st.wHour, st.wMinute, st.wSecond);
    return std::string(buf);
}

} // namespace

std::string htmlToPlainText(const std::string& html)
{
    const std::string lower = toLower(html);
    std::string out;
    out.reserve(html.size());
    size_t i = 0;
    while (i < html.size()) {
        if (html[i] != '<') {
            out.push_back(html[i++]);
            continue;
        }
        const size_t end = html.find('>', i);
        if (end == std::string::npos) {
            break; // 未闭合的标签:尾部是裸的 "<...",丢掉
        }
        std::string name = lower.substr(i + 1, end - i - 1);
        const size_t cut = name.find_first_of(" \t\r\n/");
        if (cut != std::string::npos) {
            name.resize(cut);
        }
        i = end + 1;
        if (name == "script" || name == "style") {
            const size_t close = lower.find("</" + name, i);
            i = close == std::string::npos ? html.size() : close;
            continue;
        }
        if (name == "!--") {
            continue; // 注释开标签,内容已在上面的分支里被跳过
        }
        if (isBlockTag(name)) {
            out.push_back('\n');
        }
    }
    return decodeEntities(out);
}

std::string normalizeChangelog(const std::string& raw, size_t maxChars)
{
    std::string text = raw;
    // 正文里出现成对尖括号时按 HTML 处理:接口的 body_html 就是这种情况;
    // 纯 Markdown 正文出现 "<" 的概率极低,而误判的代价只是少几个字符。
    if (text.find('<') != std::string::npos && text.find('>') != std::string::npos) {
        text = htmlToPlainText(text);
    }
    text = collapseLines(stripMarkdown(text));
    return sanitizeUiText(text, maxChars);
}

std::string clampChangelogForDisplay(const std::string& text, size_t maxChars, bool* truncated)
{
    const std::string shown = sanitizeUiText(text, maxChars);
    if (truncated) {
        // sanitizeUiText 超长时会追加省略号,长度对比即可判断是否被裁掉内容。
        const std::string full = sanitizeUiText(text, static_cast<size_t>(-1));
        *truncated = shown.size() < full.size();
    }
    return shown;
}

std::string changelogFromReleaseJson(const nlohmann::json& release)
{
    if (!release.is_object()) {
        return std::string();
    }
    std::string text = jsonString(release, "body");
    if (trim(text).empty()) {
        text = jsonString(release, "body_html");
    }
    if (trim(text).empty()) {
        return std::string();
    }
    return normalizeChangelog(text, kMaxStoredChars);
}

std::string pendingChangelogPath()
{
    return dataPath("CCGSL/pending-changelog.json");
}

bool writePendingChangelog(const std::string& version, const std::string& changelog)
{
    try {
        if (trim(version).empty() || trim(changelog).empty()) {
            CCGSL_LOG_INFO("changelog: 没有可展示的更新说明,不写待展示文件");
            return false;
        }
        const json doc{{"version", version},
                       {"changelog", changelog},
                       {"fetchedAt", nowStamp()}};
        const std::string path = pendingChangelogPath();
        if (!writeFile(path, doc.dump(2))) {
            CCGSL_LOG_WARNING("changelog: 待展示文件写入失败 " + path);
            return false;
        }
        CCGSL_LOG_INFO("changelog: 已记录待展示日志 " + version + "("
                       + std::to_string(changelog.size()) + " 字节)");
        return true;
    } catch (const std::exception& e) {
        CCGSL_LOG_WARNING(std::string("changelog: 写入异常 ") + e.what());
        return false;
    } catch (...) {
        CCGSL_LOG_WARNING("changelog: 写入异常(未知)");
        return false;
    }
}

PendingChangelog readPendingChangelog()
{
    PendingChangelog out;
    try {
        const std::string path = pendingChangelogPath();
        if (!fileExists(path)) {
            return out; // 常规启动:没有这个文件,连日志都不写
        }
        const std::string content = readFile(path);
        if (content.empty()) {
            out.error = "待展示文件为空";
            return out;
        }
        if (content.size() > kMaxFileBytes) {
            out.error = "待展示文件异常过大";
            return out;
        }
        json doc;
        try {
            doc = json::parse(content);
        } catch (const std::exception& e) {
            out.error = std::string("待展示文件损坏: ") + e.what();
            return out;
        }
        if (!doc.is_object()) {
            out.error = "待展示文件格式不是对象";
            return out;
        }
        out.found = true;
        out.version = trim(jget(doc, "version", std::string()));
        // 从磁盘读回的内容只做字符清理:它已经净化过一次,再跑一遍
        // Markdown/HTML 转换会把正文里合法的 '<'、'>' 当成标签吃掉。
        // 顺手 trim:只有空白的手改文件等于没有正文,不该弹出空白弹窗。
        out.changelog =
            trim(sanitizeUiText(jget(doc, "changelog", std::string()), kMaxStoredChars));
        const std::string current = appVersion();
        out.forCurrentVersion =
            !out.version.empty()
            && (out.version == current || compareVersion(out.version, current) == 0);
        return out;
    } catch (const std::exception& e) {
        out.found = false;
        out.error = std::string("读取待展示文件异常: ") + e.what();
        return out;
    } catch (...) {
        out.found = false;
        out.error = "读取待展示文件异常(未知)";
        return out;
    }
}

void clearPendingChangelog()
{
    try {
        const std::string path = pendingChangelogPath();
        if (!fileExists(path)) {
            return;
        }
        if (!removePath(path)) {
            CCGSL_LOG_WARNING("changelog: 待展示文件删除失败 " + path);
        }
    } catch (...) {
    }
}

std::string lastShownChangelogVersion()
{
    try {
        return CCGSLConfigManager::instance().value("Other", "lastShownChangelogVersion", "");
    } catch (...) {
        return std::string();
    }
}

void markChangelogShown(const std::string& version)
{
    try {
        if (!version.empty()) {
            CCGSLConfigManager::instance().setString("Other", "lastShownChangelogVersion", version);
        }
    } catch (const std::exception& e) {
        CCGSL_LOG_WARNING(std::string("changelog: 记录已展示版本失败 ") + e.what());
    } catch (...) {
    }
    clearPendingChangelog();
}

const char* changelogDecisionName(ChangelogDecision decision)
{
    switch (decision) {
    case ChangelogDecision::Show:            return "show";
    case ChangelogDecision::NoRecord:        return "no-record";
    case ChangelogDecision::Corrupt:         return "corrupt";
    case ChangelogDecision::Empty:           return "empty";
    case ChangelogDecision::VersionMismatch: return "version-mismatch";
    case ChangelogDecision::AlreadyShown:    return "already-shown";
    }
    return "unknown";
}

ChangelogDisplay takePendingChangelogForDisplay(size_t maxChars)
{
    ChangelogDisplay out;
    try {
        const PendingChangelog pending = readPendingChangelog();
        if (!pending.found) {
            if (pending.error.empty()) {
                return out; // NoRecord:常规启动
            }
            out.decision = ChangelogDecision::Corrupt;
            out.detail = pending.error;
            clearPendingChangelog();
            return out;
        }
        if (pending.changelog.empty()) {
            out.decision = ChangelogDecision::Empty;
            out.detail = pending.version;
            clearPendingChangelog();
            return out;
        }
        if (!pending.forCurrentVersion) {
            // 更新失败/回退:待展示版本与当前程序不一致。清掉记录 ——
            // 它对应的那次更新没装成功,留着只会每次启动都报同一句警告。
            out.decision = ChangelogDecision::VersionMismatch;
            out.detail = "待展示 " + pending.version + ",当前 " + appVersion();
            clearPendingChangelog();
            return out;
        }
        if (lastShownChangelogVersion() == pending.version) {
            out.decision = ChangelogDecision::AlreadyShown;
            out.detail = pending.version;
            clearPendingChangelog();
            return out;
        }
        bool truncated = false;
        const std::string shown = clampChangelogForDisplay(pending.changelog, maxChars, &truncated);
        if (shown.empty()) {
            out.decision = ChangelogDecision::Empty;
            out.detail = pending.version;
            clearPendingChangelog();
            return out;
        }
        out.decision = ChangelogDecision::Show;
        out.version = pending.version;
        out.text = shown;
        out.truncated = truncated;
        return out;
    } catch (const std::exception& e) {
        out.decision = ChangelogDecision::Corrupt;
        out.detail = std::string("决策异常: ") + e.what();
        return out;
    } catch (...) {
        out.decision = ChangelogDecision::Corrupt;
        out.detail = "决策异常(未知)";
        return out;
    }
}

} // namespace ccgsl
