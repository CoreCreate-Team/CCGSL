/*
 * CCGSL - CoreCreateGameServerLauncher
 * MCP 本地 HTTP 传输的请求准入(Origin / Host 校验,单一实现)。
 *
 * 为什么需要(2026-09-20 复核):
 *   - HTTP 传输只监听 127.0.0.1(`CCGSLMcpServerTransports.cpp` 的 bind),
 *     默认**开机即启**(`MCP.enabled` 缺省 true,端口 8700);
 *   - 但回应里带着 `Access-Control-Allow-Origin: *`,于是**用户浏览器里任意
 *     一个网页**都能跨源 POST 到 http://127.0.0.1:8700/mcp 并读回结果;
 *   - 而写操作门禁(`ccgsl::mcptools::isWriteTool`)只在本地 AI 助手
 *     (CCGSLMcpServer → CCGSLLocalAgent)那条路径上生效,MCP 的
 *     `tools/call` 派发路径**不看**它 ⇒ 网页可以直接调 create_server /
 *     装插件这类写工具。等于"打开一个网页"就能在本机落文件。
 *
 * 本文件只做纯字符串判定(不依赖 Winsock/WinRT),所以可以用真实报文在
 * 任意平台回归(见验收记录:正常/攻击/边界用例 + 负数对照)。
 *
 * 准入规则(对**非浏览器**客户端零影响):
 *   1) 没有 Origin 头 ⇒ 放行(Claude Desktop、Cursor、DSH 这类 CLI/进程内
 *      客户端都不发 Origin);
 *   2) 有 Origin ⇒ 其主机必须是回环(127.0.0.0/8、localhost、[::1]);
 *      `Origin: null`(沙箱 iframe / data: 页面)一律拒绝;
 *   3) 有 Host 头 ⇒ 其主机也必须是回环(挡 DNS rebinding:攻击者域名解析到
 *      127.0.0.1 时 Host 是攻击者域名,而 Origin 也会是它,两条都拦)。
 */
#pragma once

#include <cctype>
#include <string>

namespace ccgsl {
namespace mcphttp {

namespace guard_detail {

inline std::string lowerCopy(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

inline std::string trimCopy(const std::string& s)
{
    size_t b = 0;
    size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) {
        ++b;
    }
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) {
        --e;
    }
    return s.substr(b, e - b);
}

} // namespace guard_detail

// 取一个请求头的值(名字大小写不敏感);取不到返回空串。
// headerBlock 是请求头部分(不含请求行也行,逐行扫描)。
inline std::string headerValue(const std::string& headerBlock, const char* name)
{
    using namespace guard_detail;
    const std::string want = lowerCopy(name);
    size_t pos = 0;
    while (pos <= headerBlock.size()) {
        size_t end = headerBlock.find('\n', pos);
        if (end == std::string::npos) {
            end = headerBlock.size();
        }
        std::string line = headerBlock.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const size_t colon = line.find(':');
        if (colon != std::string::npos && lowerCopy(trimCopy(line.substr(0, colon))) == want) {
            return trimCopy(line.substr(colon + 1));
        }
        if (end >= headerBlock.size()) {
            break;
        }
        pos = end + 1;
    }
    return std::string();
}

// host 是不是本机回环:127.0.0.0/8、localhost、[::1] / ::1;端口部分忽略。
inline bool isLoopbackHost(const std::string& rawHost)
{
    using namespace guard_detail;
    std::string host = lowerCopy(trimCopy(rawHost));
    if (host.empty()) {
        return false;
    }
    if (host.front() == '[') { // IPv6 字面量:[::1]:8700
        const size_t close = host.find(']');
        if (close == std::string::npos) {
            return false;
        }
        host = host.substr(1, close - 1);
    } else {
        // 裸 IPv6(::1)本来就带多个冒号 ⇒ 整串都是主机;
        // 只有一个冒号时它才是 主机:端口 的分隔符。
        const size_t first = host.find(':');
        if (first != std::string::npos && host.find(':', first + 1) == std::string::npos) {
            host = host.substr(0, first);
        }
    }
    if (host == "localhost" || host == "::1" || host == "0:0:0:0:0:0:0:1") {
        return true;
    }
    if (host.rfind("127.", 0) != 0) {
        return false;
    }
    // 逐段校验:必须是 127. + 纯数字标签(挡掉 127.0.0.1.evil.com)。
    for (size_t i = 4; i < host.size(); ++i) {
        const char c = host[i];
        if (c != '.' && (c < '0' || c > '9')) {
            return false;
        }
    }
    return true;
}

// 从 Origin 里取出主机:必须带 scheme;取不到(含 "null")返回空串。
inline std::string originHost(const std::string& rawOrigin)
{
    using namespace guard_detail;
    const std::string origin = trimCopy(rawOrigin);
    const size_t scheme = origin.find("://");
    if (scheme == std::string::npos) {
        return std::string(); // 含 "null" / 空 / 畸形值
    }
    std::string rest = origin.substr(scheme + 3);
    const size_t cut = rest.find_first_of("/?#");
    if (cut != std::string::npos) {
        rest = rest.substr(0, cut);
    }
    if (rest.empty()) {
        return std::string();
    }
    if (rest.front() == '[') {
        const size_t close = rest.find(']');
        return close == std::string::npos ? std::string() : rest.substr(1, close - 1);
    }
    const size_t colon = rest.find(':');
    return colon == std::string::npos ? rest : rest.substr(0, colon);
}

struct Verdict
{
    bool allowed = true;
    const char* reason = "";
};

// 准入判定(见文件头规则 1~3)。
inline Verdict checkRequest(const std::string& headerBlock)
{
    const std::string origin = headerValue(headerBlock, "Origin");
    if (!origin.empty()) {
        const std::string host = originHost(origin);
        if (host.empty() || !isLoopbackHost(host)) {
            return Verdict{ false, "Origin 不是本机页面" };
        }
    }
    const std::string hostHeader = headerValue(headerBlock, "Host");
    if (!hostHeader.empty() && !isLoopbackHost(hostHeader)) {
        return Verdict{ false, "Host 不是本机" };
    }
    return Verdict{ true, "" };
}

} // namespace mcphttp
} // namespace ccgsl
