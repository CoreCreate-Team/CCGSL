/*
 * CCGSL - CoreCreateGameServerLauncher
 * 浏览器登录的回环回调监听实现(裸 Winsock)。安全边界逐条见 CCGSLLoopbackAuth.h。
 *
 * 日志纪律:本文件**绝不**把完整 URL / code / state 写进日志(仓库 logger 无脱敏,
 * 只能靠调用侧)。要留痕时只记状态码与计数。
 */

#include "pch.h"
#include "CCGSLLoopbackAuth.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")

#include <algorithm> // (std::min):select 的 250ms 切片上限
#include <chrono>
#include <cstring>
#include <string>

#include "CCGSLLogger.h"

namespace ccgsl {
namespace cloud {

namespace {

constexpr SOCKET kBadSocket = INVALID_SOCKET;

SOCKET toSocket(std::uintptr_t raw)
{
    return static_cast<SOCKET>(raw);
}

std::uintptr_t toRaw(SOCKET s)
{
    return static_cast<std::uintptr_t>(s);
}

// 大小写无关的 ASCII 比较(HTTP 方法名/头名都用它)。
bool iequalsAscii(const std::string& a, const char* b)
{
    const size_t n = std::strlen(b);
    if (a.size() != n) {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'a' && ca <= 'z') {
            ca = static_cast<char>(ca - 'a' + 'A');
        }
        if (cb >= 'a' && cb <= 'z') {
            cb = static_cast<char>(cb - 'a' + 'A');
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

std::string lowerAscii(std::string s)
{
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return s;
}

std::string trimAscii(const std::string& s)
{
    const auto sp = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    size_t b = 0;
    size_t e = s.size();
    while (b < e && sp(static_cast<unsigned char>(s[b]))) {
        ++b;
    }
    while (e > b && sp(static_cast<unsigned char>(s[e - 1]))) {
        --e;
    }
    return s.substr(b, e - b);
}

int hexVal(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

// percent 解码(只解 %XX,其余原样)。查询串的正确解释方式就是它 —— 不解会把
// "%2Fcallback" 这类值当成字面量,与站点/服务端的解码结果不一致。
std::string percentDecode(const std::string& raw)
{
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2 < raw.size()) {
            const int hi = hexVal(raw[i + 1]);
            const int lo = hexVal(raw[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(raw[i]);
    }
    return out;
}

// 常数时间比较(与 authorization.go:311 的 subtle.ConstantTimeCompare 同口径):
// 长度不同直接不等,长度相同则逐字节异或累加 —— 不因第一个不同的字符提前返回。
bool constantTimeEquals(const std::string& a, const std::string& b)
{
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff = static_cast<unsigned char>(diff | (static_cast<unsigned char>(a[i])
                                                 ^ static_cast<unsigned char>(b[i])));
    }
    return diff == 0;
}

// 把拼好的响应整体发出(短超时;写不完就放弃 —— 自测/登录都不允许被一个
// 不读响应的客户端堵住)。
void sendAll(SOCKET client, const std::string& resp)
{
    size_t sent = 0;
    while (sent < resp.size()) {
        const int n = send(client, resp.data() + sent,
                           static_cast<int>(resp.size() - sent), 0);
        if (n <= 0) {
            return;
        }
        sent += static_cast<size_t>(n);
    }
}

std::string stripTrailingSlashesLocal(std::string s)
{
    while (!s.empty() && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

// 从 account 基址推 Origin 白名单(B7):scheme://host[:port]。
// 解析不出来时返回空串 ⇒ 任何带 Origin 的请求一律拒绝(回调是顶层导航,
// 正常**不带** Origin;带了就说明是页面脚本在发)。
std::string originFromBaseUrl(const std::string& baseUrl)
{
    const std::string lower = lowerAscii(baseUrl);
    size_t at = std::string::npos;
    if (lower.rfind("https://", 0) == 0) {
        at = 8;
    } else if (lower.rfind("http://", 0) == 0) {
        at = 7;
    }
    if (at == std::string::npos) {
        return std::string();
    }
    const size_t slash = baseUrl.find('/', at);
    std::string origin = baseUrl.substr(0, slash == std::string::npos ? std::string::npos : slash);
    return stripTrailingSlashesLocal(origin);
}

} // namespace

const char* loopbackOutcomeText(LoopbackOutcome outcome)
{
    switch (outcome) {
    case LoopbackOutcome::Success: return "浏览器登录已完成";
    case LoopbackOutcome::NoCode: return "浏览器没有返回登录凭据,已中止。请重新点击「浏览器登录」。";
    case LoopbackOutcome::StateMismatch:
        return "登录校验失败(state 不匹配),已中止(安全校验失败)。"
               "请重新点击「浏览器登录」。";
    case LoopbackOutcome::Timeout:
        return "等待浏览器登录超时(180 秒)。请重新点击「浏览器登录」。";
    case LoopbackOutcome::Cancelled: return "已取消浏览器登录。";
    case LoopbackOutcome::SocketError:
    default: return "本机回调监听不可用(无法在 127.0.0.1 上建立监听)。";
    }
}

// ---------------------------------------------------------------- 纯逻辑出口

bool loopbackQueryParam(const std::string& query, const std::string& key, std::string& value)
{
    size_t pos = 0;
    while (pos <= query.size()) {
        const size_t amp = query.find('&', pos);
        const std::string pair =
            query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        const size_t eq = pair.find('=');
        const std::string k = eq == std::string::npos ? pair : pair.substr(0, eq);
        if (percentDecode(k) == key) {
            value = eq == std::string::npos ? std::string() : percentDecode(pair.substr(eq + 1));
            return true;
        }
        if (amp == std::string::npos) {
            break;
        }
        pos = amp + 1;
    }
    return false;
}

bool loopbackHasOnlyKeys(const std::string& query, const std::vector<std::string>& allowed)
{
    if (query.empty()) {
        return true;
    }
    size_t pos = 0;
    while (pos <= query.size()) {
        const size_t amp = query.find('&', pos);
        const std::string pair =
            query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        const size_t eq = pair.find('=');
        const std::string k = percentDecode(eq == std::string::npos ? pair : pair.substr(0, eq));
        bool ok = false;
        for (const std::string& a : allowed) {
            if (k == a) {
                ok = true;
                break;
            }
        }
        if (!ok) {
            return false;
        }
        if (amp == std::string::npos) {
            break;
        }
        pos = amp + 1;
    }
    return true;
}

bool loopbackIsLoopbackPeer(const std::string& dottedIpv4)
{
    // 只认 127.0.0.0/8:STRICT —— 不做任何名字/DNS 解析(名字可被 hosts 改写)。
    if (dottedIpv4.rfind("127.", 0) != 0) {
        return false;
    }
    const size_t a = dottedIpv4.find('.');
    const size_t b = dottedIpv4.find('.', a + 1);
    const size_t c = dottedIpv4.find('.', b + 1);
    if (a == std::string::npos || b == std::string::npos || c == std::string::npos) {
        return false;
    }
    const std::string rest = dottedIpv4.substr(c + 1);
    if (rest.empty()) {
        return false;
    }
    for (const char ch : rest) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    return true;
}

// B9:响应头固定。不放任何图标/脚本/样式(刻意:不引入任何额外字节)。
std::string loopbackBuildResponse(int status, const std::string& body)
{
    const char* reason = (status == 200) ? "OK"
                       : (status == 400) ? "Bad Request"
                       : (status == 404) ? "Not Found"
                       : (status == 405) ? "Method Not Allowed"
                                         : "Error";
    std::string head = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n"
                       "Content-Type: text/html; charset=utf-8\r\n"
                       "Cache-Control: no-store\r\n"
                       "Referrer-Policy: no-referrer\r\n"
                       "X-Content-Type-Options: nosniff\r\n"
                       "Content-Length: " + std::to_string(body.size()) + "\r\n"
                       "Connection: close\r\n\r\n";
    return head + body;
}

std::string loopbackSuccessPage(const std::string& accountBase)
{
    // 文案照 SPEC §1.3.4(design-login-site/COMPONENT-SPEC.md §2.9 SuccessPanel.vue):
    // 明确宣告成功,并告诉用户可以关窗回应用。
    // 页尾那个链接用 <a href> 而不是自动跳转:自动跳转会在网络不通时把用户留在白屏上。
    std::string html = "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
                       "<title>登录成功</title></head><body>"
                       "<h1>登录成功</h1>"
                       "<p>登录成功,可以关闭此窗口并返回应用。</p>";
    const std::string base = stripTrailingSlashesLocal(accountBase);
    if (!base.empty()) {
        html += "<p><a href=\"" + base + "/login/done\">返回登录页</a></p>";
    }
    html += "</body></html>";
    return html;
}

std::string loopbackVerifyFailedPage()
{
    return "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
           "<title>回调校验失败</title></head><body>"
           "<h1>回调校验失败</h1><p>请返回应用重新登录。</p></body></html>";
}

std::string loopbackNotFoundPage()
{
    return "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
           "<title>无效的回调地址</title></head><body>"
           "<h1>无效的回调地址。</h1></body></html>";
}

std::string loopbackMethodNotAllowedPage()
{
    return "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
           "<title>不支持的方法</title></head><body>"
           "<h1>不支持的方法。</h1></body></html>";
}

std::string loopbackBadRequestPage()
{
    return loopbackVerifyFailedPage();
}

// ---------------------------------------------------------------- 生命周期

LoopbackAuth::~LoopbackAuth()
{
    stop();
}

void LoopbackAuth::closeListen()
{
    if (m_listen != toRaw(kBadSocket)) {
        SOCKET s = toSocket(m_listen);
        shutdown(s, SD_BOTH); // 让阻塞中的 accept/select 立刻收手
        closesocket(s);
        m_listen = toRaw(kBadSocket);
    }
}

void LoopbackAuth::stop()
{
    closeListen();
    if (m_wsa) {
        WSACleanup();
        m_wsa = false;
    }
    m_port = 0;
    // B11:结构体清零(本类不持有 verifier;state 只在返回值里,由调用方清零)。
    m_localAddr.clear();
    m_accountBase.clear();
}

bool LoopbackAuth::start(const std::string& accountBase, std::string& error)
{
    error.clear();
    if (m_listen != toRaw(kBadSocket)) {
        return true; // 已在监听(幂等)
    }
    m_accountBase = stripTrailingSlashesLocal(accountBase);
    m_allowedOrigin = originFromBaseUrl(m_accountBase);

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        error = "WSAStartup 失败";
        return false;
    }
    m_wsa = true;
    const SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv == INVALID_SOCKET) {
        error = "socket() 失败 err=" + std::to_string(WSAGetLastError());
        stop();
        return false;
    }
    m_listen = toRaw(srv);

    // B1:inet_pton 字面量 127.0.0.1 —— **绝不 INADDR_ANY / 0.0.0.0**。
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0; // B2:端口交给系统挑
    if (inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
        error = "inet_pton(127.0.0.1) 失败";
        stop();
        return false;
    }
    if (bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        error = "bind(127.0.0.1) 失败 err=" + std::to_string(WSAGetLastError());
        stop();
        return false;
    }
    if (listen(srv, 8) != 0) { // 目录条目 8,与 MCP 回环监听同口径
        error = "listen() 失败 err=" + std::to_string(WSAGetLastError());
        stop();
        return false;
    }
    // B2:取回系统挑的真实端口(不是猜的、不是固定的)。
    sockaddr_in got{};
    int gotLen = static_cast<int>(sizeof(got));
    if (getsockname(srv, reinterpret_cast<sockaddr*>(&got), &gotLen) != 0) {
        error = "getsockname() 失败 err=" + std::to_string(WSAGetLastError());
        stop();
        return false;
    }
    m_port = ntohs(got.sin_port);
    char ip[64] = {};
    if (inet_ntop(AF_INET, &got.sin_addr, ip, sizeof(ip)) != nullptr) {
        m_localAddr = ip; // L11 断言它 == "127.0.0.1"
    }
    CCGSLLogger::instance().info("cloud login: loopback listen ready port="
                                 + std::to_string(m_port) + " addr=" + m_localAddr
                                 + " origin-bound=" + (m_allowedOrigin.empty() ? "0" : "1"));
    return true;
}

std::string LoopbackAuth::redirectUri() const
{
    // 唯一合法形状:字面量 127.0.0.1(IPv4 回环)+ **显式十进制端口** + 字面量 /callback。
    // 服务端 authorization.go:155-206 的规则:http(不要求 https)/ host 恰好
    // 127.0.0.1 或 [::1](**不接受 localhost**)/ port 显式 1..65535 /
    // path 恰好 /callback / 无 userinfo·query·fragment / host 不以 '.' 结尾。
    // 且**只在一个地方拼**:这个字符串既进登录 URL 的 query(percent-encoded),
    // 又进兑换 body(原文),中间**不允许**任何重新序列化(逐字节比对)。
    return std::string("http://127.0.0.1:") + std::to_string(m_port) + kLoopbackCallbackPath;
}

LoopbackResult LoopbackAuth::waitForCallback(const std::string& expectedState, int timeoutMs,
                                             const std::atomic<bool>* cancelA,
                                             const std::atomic<bool>* cancelB)
{
    using namespace std::chrono;
    LoopbackResult out;
    out.port = m_port;
    if (m_listen == toRaw(kBadSocket)) {
        out.outcome = LoopbackOutcome::SocketError;
        out.error = loopbackOutcomeText(LoopbackOutcome::SocketError);
        return out;
    }
    const SOCKET srv = toSocket(m_listen);
    const auto deadline = steady_clock::now() + milliseconds(timeoutMs);
    const auto cancelled = [&]() {
        return (cancelA != nullptr && cancelA->load()) || (cancelB != nullptr && cancelB->load());
    };

    for (;;) {
        const auto now = steady_clock::now();
        if (now >= deadline) {
            closeListen(); // B10:超时 ⇒ closesocket(不再监听)
            out.outcome = LoopbackOutcome::Timeout;
            out.error = loopbackOutcomeText(LoopbackOutcome::Timeout);
            return out;
        }
        if (cancelled()) {
            closeListen();
            out.outcome = LoopbackOutcome::Cancelled;
            out.error = loopbackOutcomeText(LoopbackOutcome::Cancelled);
            return out;
        }
        // 短切片轮询:每 250ms 回头看一次取消/超时(不忙等)。
        const auto left = duration_cast<milliseconds>(deadline - now);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = static_cast<long>((std::min)(static_cast<long long>(250000),
                                                 duration_cast<microseconds>(left).count()));
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(srv, &rf);
        const int sel = select(0, &rf, nullptr, nullptr, &tv);
        if (sel == 0) {
            continue; // 到切片点:回上层重新判超时/取消
        }
        if (sel < 0) {
            const int err = WSAGetLastError();
            if (err == WSAEINTR) {
                continue;
            }
            closeListen();
            out.outcome = LoopbackOutcome::SocketError;
            out.error = "select() 失败 err=" + std::to_string(err);
            return out;
        }

        sockaddr_in peer{};
        int peerLen = static_cast<int>(sizeof(peer));
        const SOCKET client = accept(srv, reinterpret_cast<sockaddr*>(&peer), &peerLen);
        if (client == INVALID_SOCKET) {
            continue;
        }
        // 已连接的 socket 也要有超时:客户端连上却不说话时不许把本次等待堵死
        // (Windows 上"关掉监听 socket"不会唤醒阻塞中的 accept/recv)。
        const DWORD ioTimeoutMs = 5000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&ioTimeoutMs), sizeof(ioTimeoutMs));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                   reinterpret_cast<const char*>(&ioTimeoutMs), sizeof(ioTimeoutMs));

        // B4:对端必须是回环(纵深防御:挡住"本机代理/转发"这类中间层)。
        // 不合格 ⇒ closesocket 并**继续等待**(不结束会话)。
        char peerIp[64] = {};
        if (inet_ntop(AF_INET, &peer.sin_addr, peerIp, sizeof(peerIp)) == nullptr
            || !loopbackIsLoopbackPeer(peerIp)) {
            closesocket(client);
            ++out.rejectedRequests;
            continue;
        }

        // 读请求头(上限 8 KiB:畸形客户端不许把登录流程撑爆)。
        std::string req;
        char buf[1024];
        while (req.find("\r\n\r\n") == std::string::npos && req.size() < 8192) {
            const int n = recv(client, buf, static_cast<int>(sizeof(buf)), 0);
            if (n <= 0) {
                break;
            }
            req.append(buf, static_cast<size_t>(n));
        }

        // ---- 解析请求行 + 头 ----
        std::string method;
        std::string target;
        std::string host;
        std::string origin;
        {
            const size_t eol = req.find("\r\n");
            const std::string line = req.substr(0, eol == std::string::npos ? req.size() : eol);
            const size_t sp1 = line.find(' ');
            const size_t sp2 = (sp1 == std::string::npos) ? std::string::npos
                                                          : line.find(' ', sp1 + 1);
            if (sp1 != std::string::npos && sp2 != std::string::npos) {
                method = line.substr(0, sp1);
                target = line.substr(sp1 + 1, sp2 - sp1 - 1);
            }
            size_t pos = (eol == std::string::npos) ? req.size() : eol + 2;
            while (pos < req.size()) {
                const size_t next = req.find("\r\n", pos);
                if (next == std::string::npos) {
                    break;
                }
                const std::string hline = req.substr(pos, next - pos);
                pos = next + 2;
                if (hline.empty()) {
                    break;
                }
                const size_t colon = hline.find(':');
                if (colon == std::string::npos) {
                    continue;
                }
                const std::string name = lowerAscii(trimAscii(hline.substr(0, colon)));
                const std::string value = trimAscii(hline.substr(colon + 1));
                if (name == "host") {
                    host = value;
                } else if (name == "origin") {
                    origin = value;
                }
            }
        }
        std::string path = target;
        std::string query;
        const size_t q = target.find('?');
        if (q != std::string::npos) {
            path = target.substr(0, q);
            query = target.substr(q + 1);
        }

        const auto reject = [&](int status, const std::string& page) {
            // B8:拒绝页是固定文案,绝不回显 code/state。
            const std::string resp = loopbackBuildResponse(status, page);
            sendAll(client, resp);
            shutdown(client, SD_BOTH);
            closesocket(client);
            out.lastStatus = status;
            ++out.rejectedRequests;
        };

        // ---- 判定顺序:方法 → 路径 → Host → 查询键 → Origin → code/state ----
        // 前四类**不终结会话**(B3 的"一次 accept"指的是"一次**合法**回调"):
        // 否则浏览器里任意网页都能靠一次带 Origin 的请求把正在进行的登录打掉。
        if (!iequalsAscii(method, "GET")) {
            reject(405, loopbackMethodNotAllowedPage()); // B12
            continue;
        }
        if (path != kLoopbackCallbackPath) { // B5:逐字节等于 /callback
            reject(404, loopbackNotFoundPage()); // 含 / 与 /favicon.ico
            continue;
        }
        if (host != ("127.0.0.1:" + std::to_string(m_port))) { // B6
            reject(400, loopbackBadRequestPage());
            continue;
        }
        {
            static const std::vector<std::string> kAllowed{ "code", "state" };
            if (!loopbackHasOnlyKeys(query, kAllowed)) { // B5:多余键一律拒绝
                reject(400, loopbackBadRequestPage());
                continue;
            }
        }
        if (!origin.empty() && (m_allowedOrigin.empty() || origin != m_allowedOrigin)) { // B7
            reject(400, loopbackBadRequestPage());
            continue;
        }

        // ---- 到这里就是"真的回调":会话**终结**(B3)----
        std::string code;
        std::string state;
        const bool hasCode = loopbackQueryParam(query, "code", code);
        const bool hasState = loopbackQueryParam(query, "state", state);
        out.code = code;
        out.state = state;

        if (!hasCode || code.empty()) {
            sendAll(client, loopbackBuildResponse(400, loopbackVerifyFailedPage()));
            shutdown(client, SD_BOTH);
            closesocket(client);
            out.lastStatus = 400;
            closeListen(); // 监听立刻关闭,不再接受第二次回调
            out.outcome = LoopbackOutcome::NoCode;
            out.error = loopbackOutcomeText(LoopbackOutcome::NoCode);
            return out;
        }
        if (!expectedState.empty() && (!hasState || !constantTimeEquals(state, expectedState))) {
            sendAll(client, loopbackBuildResponse(400, loopbackVerifyFailedPage()));
            shutdown(client, SD_BOTH);
            closesocket(client);
            out.lastStatus = 400;
            closeListen();
            out.outcome = LoopbackOutcome::StateMismatch;
            out.error = loopbackOutcomeText(LoopbackOutcome::StateMismatch);
            return out;
        }
        sendAll(client, loopbackBuildResponse(200, loopbackSuccessPage(m_accountBase)));
        shutdown(client, SD_BOTH);
        closesocket(client);
        out.lastStatus = 200;
        closeListen();
        out.outcome = LoopbackOutcome::Success;
        out.error.clear();
        return out;
    }
}

} // namespace cloud
} // namespace ccgsl
