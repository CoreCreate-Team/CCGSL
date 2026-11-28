/*
 * CCGSL - CoreCreateGameServerLauncher
 * 浏览器登录的**回环回调监听**(裸 Winsock;全仓唯一实现)。
 *
 * 形态照 core/CCGSLMcpServerTransports.cpp:156-197 的既有回环监听(仓库里唯一一份
 * 裸 Winsock 服务端):WSAStartup → socket(AF_INET, SOCK_STREAM) → inet_pton
 * "127.0.0.1" → bind → listen → select 轮询 accept → 手写 HTTP 读/写。
 * 链接已就绪:CCGSL.vcxproj 的 AdditionalDependencies 已含 Ws2_32.lib。
 *
 * 安全边界(**逐条都是硬要求,任何一条放宽都要重新过威胁模型**;SPEC §1.3.2):
 *   B1  **只绑 127.0.0.1**(inet_pton 字面量),绝不 INADDR_ANY / 0.0.0.0:
 *       绑 ANY 会把回调暴露到整个 LAN —— 同网段攻击者可以先于浏览器把任意 code 塞进来。
 *   B2  端口必须是 0(临时端口),bind 成功后用 getsockname 取回真实端口:
 *       固定端口可被本机其它进程抢占/预占,且会让 redirect_uri 变成可预测常量。
 *   B3  只承认**一次**合法回调;会话终结后立刻 closesocket(不再 listen)。
 *   B4  对端必须是回环(getpeername ∈ 127.0.0.0/8),否则 closesocket 并**继续等待**。
 *   B5  路径逐字节等于 /callback;查询串只允许 code、state 两个键。
 *   B6  Host 头必须**恰好**是 127.0.0.1:<本次端口>(挡 DNS-rebinding)。
 *   B7  带 Origin 时必须等于 account 站点源(回调是顶层导航,正常不带 Origin)。
 *       ⚠ 刻意**不做** CORS 预检,只拒绝。
 *   B8  404/400/405 的拒绝页**不回显 code/state**(拒绝页也会进浏览器历史/截图)。
 *   B9  响应头固定:text/html; charset=utf-8 + no-store + no-referrer + nosniff
 *       + Connection: close。
 *   B10 生命上限 kBrowserLoginTimeoutMs(180s);超时 ⇒ closesocket + 结构体清零。
 *   B11 会话只在内存;stop()/析构/超时/成功后立刻 SecureZeroMemory。
 *   B12 只接受 GET;非 GET 一律 405。
 *
 * **一处需要说清的取舍(B3 vs "拒绝后不结束会话")**:B3 的"只接受一次"指的是
 * **一次合法回调**。对**形状/头不对**的请求(恶意页面探测、Host 不符、favicon)
 * 我们只回错并**继续等待** —— 否则浏览器里任意一个网页都能通过对本机端口发一次
 * 带 Origin 的请求把用户正在进行的登录打掉(拒绝服务)。只有"路径=/callback 且
 * 带 code"这类**真的回调**才会终结会话。见 waitForCallback() 的实现注释。
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ccgsl {
namespace cloud {

// 监听生命上限(毫秒)。取 180s 的依据(SPEC §1.3.3):
//   · 站点短信验证码 TTL 默认 300s ⇒ **必须 < 300**,否则会出现"应用还在等、
//     页面上的码已经过期"的必然失败窗口;
//   · 一次性授权码 TTL ≤ 60s(authorization.go:36)—— 它只需覆盖"回调到达 →
//     发起兑换",实际是毫秒级;
//   · 给用户留约 2 分钟"找手机 → 读短信 → 回浏览器输入"。
constexpr int kBrowserLoginTimeoutMs = 180 * 1000;

// 唯一合法的回调路径(服务端白名单钉死:authorization.go:151 CallbackPath)。
inline constexpr char kLoopbackCallbackPath[] = "/callback";

enum class LoopbackOutcome {
    Success,       // 合法回调到达,code/state 已取出
    NoCode,        // 路径与头都对,但缺 code(例如用户手工改了 URL)
    StateMismatch, // 形状合法但 state 不匹配/缺失 ⇒ 立刻收尾,**不发兑换**
    Timeout,       // 到点(180s)
    Cancelled,     // 调用方取消(UI 的「取消登录」)
    SocketError,   // 监听/绑定失败
};

// 可读中文(三条主路径都必须有):成功 / 超时 / 用户取消。
const char* loopbackOutcomeText(LoopbackOutcome outcome);

struct LoopbackResult {
    LoopbackOutcome outcome = LoopbackOutcome::SocketError;
    std::string code;   // 一次性 auth code(**不是** bearer token;仍要走兑换端点)
    std::string state;
    std::string error;  // 可读中文(SocketError/Timeout/Cancelled/StateMismatch 非空)
    std::uint16_t port = 0;
    int lastStatus = 0;       // 最后一次回给浏览器的状态码(0 = 一次都没回过)
    int rejectedRequests = 0; // 被拒后**继续等待**的次数(形状/头不对)
};

class LoopbackAuth
{
public:
    LoopbackAuth() = default;
    ~LoopbackAuth();
    LoopbackAuth(const LoopbackAuth&) = delete;
    LoopbackAuth& operator=(const LoopbackAuth&) = delete;

    // 只绑 127.0.0.1:0;accountBase 只用于成功页里那个指向 <accountBase>/login/done
    // 的链接(以及 B7 的 Origin 白名单)。失败时 error 给可读原因。
    bool start(const std::string& accountBase, std::string& error);
    void stop(); // 幂等:关 socket + 结构体清零

    bool running() const { return m_listen != static_cast<std::uintptr_t>(~0ull); }
    std::uint16_t port() const { return m_port; }
    // start() 之后由 getsockname 取回的**实际绑定地址**(点分十进制)。
    // L11 用它断言"监听 socket 的对端 = 127.0.0.1"。
    std::string localAddrText() const { return m_localAddr; }
    // 唯一字符串:既进登录 URL 的 query(percent-encoded),又进兑换 body(**原文**)。
    std::string redirectUri() const;

    // 等到**一次**合法回调(阻塞)。expectedState 为空 ⇒ 只做形状校验(自测用)。
    // 成功 / state 不匹配 / 缺 code 都会**终结**会话(监听 socket 立刻关闭);
    // 头/路径/方法不合法只回错并继续等待(见文件头 B3 的取舍说明)。
    // 两个取消源:内部取消按钮(browserLoginCancel)与调用方(runCloudTask)的令牌。
    LoopbackResult waitForCallback(const std::string& expectedState, int timeoutMs,
                                   const std::atomic<bool>* cancelA = nullptr,
                                   const std::atomic<bool>* cancelB = nullptr);

private:
    // 关闭监听 socket(不 WSAStartup/Cleanup 之外的清理)。
    void closeListen();

    std::uintptr_t m_listen = static_cast<std::uintptr_t>(~0ull); // INVALID_SOCKET
    bool m_wsa = false;
    std::uint16_t m_port = 0;
    std::string m_localAddr;   // getsockname 取回(点分十进制)
    std::string m_accountBase; // 成功页的链接目标
    std::string m_allowedOrigin;
};

// ---- 纯逻辑出口(自测直接用,不经网络)----
// 取查询串里的一个键(值做 percent 解码);键不存在返回 false。
bool loopbackQueryParam(const std::string& query, const std::string& key, std::string& value);
// 查询串**只允许** allowed 里的键(B5):多一个键就拒绝。
bool loopbackHasOnlyKeys(const std::string& query, const std::vector<std::string>& allowed);
// IPv4 点分十进制是否落在 127.0.0.0/8(B4)。
bool loopbackIsLoopbackPeer(const std::string& dottedIpv4);
// 手写响应(状态行 + B9 的固定响应头 + Content-Length + 空行 + body)。
std::string loopbackBuildResponse(int status, const std::string& body);
// 四个页面(B8:拒绝页绝不回显 code/state)。
std::string loopbackSuccessPage(const std::string& accountBase);
std::string loopbackVerifyFailedPage();
std::string loopbackNotFoundPage();
std::string loopbackMethodNotAllowedPage();
std::string loopbackBadRequestPage();

} // namespace cloud
} // namespace ccgsl
