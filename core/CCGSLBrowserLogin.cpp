/*
 * CCGSL - CoreCreateGameServerLauncher
 * 浏览器登录实现:PKCE(S256)+ state + 回环回调 + 一次性授权码兑换。
 * 设计与边界见 core/CCGSLBrowserLogin.h。
 *
 * 日志纪律:只记**布尔/长度/状态码**("open ok=1"、"login done ok=1")。
 * verifier / state / code / token / 完整 URL 一律不进日志(仓库 logger 无脱敏能力)。
 */

#include "pch.h"
#include "CCGSLBrowserLogin.h"

#include <wincrypt.h> // CryptAcquireContextW / CryptGenRandom(D1 候选①,零新增链接库)

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>

#include "CCGSLAuthClient.h"        // exchangeAuthCode
#include "CCGSLCloudConfig.h"       // endpoints() / kCloudClientIdDefault
#include "CCGSLCloudUploadDetail.h" // sha256BytesOfBytes(与 hex 版同源的唯一 SHA-256)
#include "CCGSLFileUtils.h"         // openWebUrlChecked
#include "CCGSLLogger.h"
#include "CCGSLLoopbackAuth.h"
#include "CCGSLThreadApartment.h"   // ensureThreadApartment(worker 线程里开浏览器前)

namespace ccgsl {
namespace cloud {

namespace {

// PKCE 的两个长度(SPEC §17.4):32 字节 ⇒ base64url 无填充**恰好 43 字符** ——
// 这既是服务端 pkceVerifierMin(43)的下界,也是 challenge 的**唯一**合法长度
// (authorization.go:230-244:`validS256Challenge` 要求恰好 43)。
constexpr std::size_t kVerifierBytes = 32;
constexpr std::size_t kStateBytes = 32;

// 无填充 base64url(RFC 4648 §5):Go 的 base64.RawURLEncoding 就是这个。
// 字母表 = A-Za-z0-9-_,**没有** '=' 填充,也没有 '+' '/'(后两者是标准 base64)。
std::string b64urlNoPad(const unsigned char* p, std::size_t n)
{
    static const char* kAlpha =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve((n / 3 + 1) * 4);
    std::size_t i = 0;
    while (i + 3 <= n) {
        const unsigned v = (static_cast<unsigned>(p[i]) << 16)
                         | (static_cast<unsigned>(p[i + 1]) << 8)
                         | static_cast<unsigned>(p[i + 2]);
        out.push_back(kAlpha[(v >> 18) & 0x3F]);
        out.push_back(kAlpha[(v >> 12) & 0x3F]);
        out.push_back(kAlpha[(v >> 6) & 0x3F]);
        out.push_back(kAlpha[v & 0x3F]);
        i += 3;
    }
    const std::size_t rest = n - i;
    if (rest == 1) {
        const unsigned v = static_cast<unsigned>(p[i]) << 16;
        out.push_back(kAlpha[(v >> 18) & 0x3F]);
        out.push_back(kAlpha[(v >> 12) & 0x3F]);
    } else if (rest == 2) {
        const unsigned v = (static_cast<unsigned>(p[i]) << 16)
                         | (static_cast<unsigned>(p[i + 1]) << 8);
        out.push_back(kAlpha[(v >> 18) & 0x3F]);
        out.push_back(kAlpha[(v >> 12) & 0x3F]);
        out.push_back(kAlpha[(v >> 6) & 0x3F]);
    }
    return out;
}

std::string nonceOf(std::size_t bytes)
{
    unsigned char buf[64] = {};
    const std::size_t n = (std::min)(bytes, sizeof(buf));
    if (!csprngBytes(buf, n)) {
        return std::string();
    }
    std::string out = b64urlNoPad(buf, n);
    SecureZeroMemory(buf, sizeof(buf)); // 中间缓冲也别留在栈上
    return out;
}

bool charsetOk(const std::string& s, const char* allowed)
{
    for (const char c : s) {
        if (std::strchr(allowed, c) == nullptr || c == '\0') {
            return false;
        }
    }
    return true;
}

// ---- 会话(单例)----
struct SessionState {
    std::mutex mutex;
    bool active = false;
    std::string verifier;
    std::string state;
    std::string challenge;
    std::string redirectUri;
    std::string loginUrl;
    std::atomic<bool> cancel{ false };
    LoopbackAuth loopback;
};

SessionState& session()
{
    static SessionState s;
    return s;
}

// B11/秘密生命周期:抹掉 + 归还缓冲(不要只 clear() —— 那不会覆盖已分配的字节)。
void secureClear(std::string& s)
{
    if (!s.empty()) {
        SecureZeroMemory(s.data(), s.size());
    }
    s.clear();
    s.shrink_to_fit();
}

} // namespace

// ---------------------------------------------------------------- 原语

bool csprngBytes(unsigned char* out, std::size_t n)
{
    if (out == nullptr || n == 0) {
        return false;
    }
    // D1 候选①:CryptGenRandom + PROV_RSA_AES/CRYPT_VERIFYCONTEXT —— 与
    // core/CCGSLCloudUpload.cpp 的 provider 获取方式**逐字一致**,**零新增链接库**
    // (Advapi32 在 MSVC 默认链接集里)。32 字节一次性使用,deprecated 风险可忽略。
    HCRYPTPROV prov = 0;
    if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) {
        return false;
    }
    const BOOL ok = CryptGenRandom(prov, static_cast<DWORD>(n), out);
    CryptReleaseContext(prov, 0);
    return ok != FALSE;
}

std::string pkceVerifierNew()
{
    return nonceOf(kVerifierBytes); // 43 字符
}

std::string pkceStateNew()
{
    return nonceOf(kStateBytes); // 43 字符(站点允许 1..256)
}

std::string pkceChallengeOf(const std::string& verifier)
{
    // S256:challenge = base64urlNoPad(SHA256(ASCII(verifier)))。单一实现:
    // 摘要来自 core/CCGSLCloudUpload.cpp 的 sha256BytesOfBytes(与 hex 版同源)。
    unsigned char digest[32] = {};
    if (!sha256BytesOfBytes(verifier.data(), verifier.size(), digest)) {
        return std::string();
    }
    return b64urlNoPad(digest, sizeof(digest)); // 43 字符
}

bool pkceValidVerifier(const std::string& verifier)
{
    // authorization.go:208-222:43..128,逐字符只允许 a-z A-Z 0-9 - . _ ~
    if (verifier.size() < 43 || verifier.size() > 128) {
        return false;
    }
    return charsetOk(verifier,
                     "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~");
}

bool pkceValidChallenge(const std::string& challenge)
{
    // authorization.go:230-244:长度**恰好 43**,只允许 a-z A-Z 0-9 - _
    if (challenge.size() != 43) {
        return false;
    }
    return charsetOk(challenge,
                     "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_");
}

bool pkceValidState(const std::string& state)
{
    // 站点侧 loopback.ts:173-178:可空,否则 ≤ 256 且 ^[A-Za-z0-9\-._~]+$
    if (state.empty() || state.size() > 256) {
        return false;
    }
    return charsetOk(state,
                     "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~");
}

// ---------------------------------------------------------------- redirect_uri / URL

std::string buildRedirectUri(std::uint16_t port)
{
    // 唯一合法形状:字面量 127.0.0.1(IPv4 回环)+ **显式十进制端口** + 字面量 /callback。
    // **绝不** localhost(可能被 hosts/解析器改写)、**绝不** https(服务端只收 http)、
    // **绝不**省略端口(那意味着地址不唯一)。
    return std::string("http://127.0.0.1:") + std::to_string(static_cast<unsigned>(port))
           + kLoopbackCallbackPath;
}

bool validRedirectUri(const std::string& uri)
{
    const std::string prefix = "http://127.0.0.1:";
    if (uri.rfind(prefix, 0) != 0) {
        return false;
    }
    size_t i = prefix.size();
    const size_t portStart = i;
    while (i < uri.size() && uri[i] >= '0' && uri[i] <= '9') {
        ++i;
    }
    if (i == portStart) {
        return false; // 端口必须显式且是十进制数字
    }
    // 端口范围 1..65535(前导 0 也拒绝:它会让"逐字节相同"的契约变得脆弱)
    if (uri[portStart] == '0' && (i - portStart) > 1) {
        return false;
    }
    const std::string portText = uri.substr(portStart, i - portStart);
    if (portText.size() > 5) {
        return false;
    }
    const long port = std::strtol(portText.c_str(), nullptr, 10);
    if (port < 1 || port > 65535) {
        return false;
    }
    // path 必须**恰好**是 /callback(不许 /callback/、/callback?x=1、/callback#f)
    if (uri.compare(i, std::string::npos, kLoopbackCallbackPath) != 0) {
        return false;
    }
    // R1/R2/R5/R6 的显式否证(即使上面的形状已经挡住了,也逐条钉一遍:
    // 断言与实现读的必须是同一件事)。
    if (uri.find("localhost") != std::string::npos
        || uri.find("https://") != std::string::npos
        || uri.find('@') != std::string::npos   // userinfo
        || uri.find('?') != std::string::npos
        || uri.find('#') != std::string::npos) {
        return false;
    }
    return true;
}

std::string percentEncodeQueryValue(const std::string& raw)
{
    // 只转义 query **值**:unreserved 字符原样,其余 %XX 大写十六进制。
    // 站点/服务端解码后必须**逐字节等于**原串(buildRedirectUri 的返回值)。
    static const char* kHexDigits = "0123456789ABCDEF";
    std::string out;
    out.reserve(raw.size() * 3);
    for (const unsigned char c : raw) {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                             || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_'
                             || c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHexDigits[(c >> 4) & 0x0F]);
            out.push_back(kHexDigits[c & 0x0F]);
        }
    }
    return out;
}

std::string buildLoginUrl(const std::string& accountBase, const std::string& redirectUri,
                          const std::string& state, const std::string& challenge,
                          std::string& error)
{
    error.clear();
    std::string base = accountBase;
    while (!base.empty() && base.back() == '/') {
        base.pop_back();
    }
    if (base.empty()) {
        error = "未配置服务端地址(Cloud.baseUrl 为空且未注入编译期地址)";
        return std::string();
    }
    if (!validRedirectUri(redirectUri)) {
        error = "回调地址形状不合法(必须恰好是 http://127.0.0.1:<端口>/callback)";
        return std::string();
    }
    // challenge 长度**恰好 43**(少了站点 400、Go 也拒)—— 硬性否证③。
    if (!pkceValidChallenge(challenge)) {
        error = "PKCE challenge 形状不合法(必须恰好 43 字符 base64url)";
        return std::string();
    }
    if (!pkceValidState(state)) {
        error = "state 形状不合法(1..256 个 unreserved 字符)";
        return std::string();
    }
    // 恰好 4 个 query 键;code_challenge_method 恒为 S256(服务端 S256-only)。
    // **verifier 绝不在这里出现** —— 硬性否证①。
    return base + "/login"
           + "?redirect_uri=" + percentEncodeQueryValue(redirectUri)
           + "&state=" + percentEncodeQueryValue(state)
           + "&code_challenge=" + percentEncodeQueryValue(challenge)
           + "&code_challenge_method=S256";
}

// ---------------------------------------------------------------- 会话

bool browserLoginActive()
{
    SessionState& s = session();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.active;
}

std::size_t browserLoginSecretBytes()
{
    SessionState& s = session();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.verifier.size() + s.state.size();
}

std::string browserLoginManualUrl()
{
    SessionState& s = session();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.loginUrl;
}

void browserLoginCancel()
{
    session().cancel.store(true);
}

void browserLoginReset()
{
    SessionState& s = session();
    s.cancel.store(false);
    // 监听 socket 先关(它可能正在另一个线程的 select 里)。
    s.loopback.stop();
    std::lock_guard<std::mutex> lock(s.mutex);
    // B11:verifier 是本流程唯一不可泄露的秘密(它不出现在 URL 里)⇒ 立刻 SecureZeroMemory。
    secureClear(s.verifier);
    secureClear(s.state);
    secureClear(s.challenge); // 公开值,但会话结构整体清零更简单(一处清零)
    secureClear(s.redirectUri);
    secureClear(s.loginUrl);
    s.active = false;
}

BrowserLoginStart browserLoginBegin()
{
    BrowserLoginStart out;
    SessionState& s = session();
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.active) {
            out.error = "已有浏览器登录正在进行中,请先等它结束或取消。";
            return out;
        }
    }

    // ① 先看基址:**未配置时一个字节都不发,也不生成 verifier、不起监听**(A3 口径)。
    const CloudEndpoints ep = endpoints();
    if (ep.baseUrl.empty()) {
        out.error = "未配置服务端地址(Cloud.baseUrl 为空且未注入编译期地址)";
        return out;
    }

    // ② PKCE verifier + state(只在内存;challenge 是公开值)。
    const std::string verifier = pkceVerifierNew();
    const std::string state = pkceStateNew();
    const std::string challenge = pkceChallengeOf(verifier);
    if (!pkceValidVerifier(verifier) || !pkceValidChallenge(challenge) || !pkceValidState(state)) {
        out.error = "本机随机数不可用,无法生成 PKCE(拒绝降级为弱随机)";
        return out;
    }

    // ③ 起回环监听(只绑 127.0.0.1;端口系统分配)。
    std::string lerr;
    if (!s.loopback.start(ep.baseUrl, lerr)) {
        out.error = "无法在本机回环地址上启动回调监听: " + lerr;
        return out;
    }
    const std::uint16_t port = s.loopback.port();
    const std::string redirect = s.loopback.redirectUri();
    std::string uerr;
    const std::string url = buildLoginUrl(ep.baseUrl, redirect, state, challenge, uerr);
    if (url.empty()) {
        s.loopback.stop();
        out.error = uerr;
        return out;
    }

    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.verifier = verifier;
        s.state = state;
        s.challenge = challenge;
        s.redirectUri = redirect;
        s.loginUrl = url;
        s.active = true;
    }
    s.cancel.store(false);

    // ④ 打开系统浏览器。**worker 线程**里先声明公寓再 ShellExecuteW(首次冷启动
    //    浏览器可能阻塞数秒,不能压 UI 线程;MTA 下 ShellExecuteW 安全)。
    //    F1:打不开**不是**致命 —— 监听继续等待(用户可能把 URL 手工粘到别的浏览器/设备),
    //    180 秒上限不变。日志**只记 ok=0/1**(URL 带 state/code_challenge,绝不落盘)。
    bool opened = false;
    try {
        (void)ensureThreadApartment();
        opened = openWebUrlChecked(url);
    } catch (...) {
        opened = false;
    }
    CCGSLLogger::instance().info(std::string("cloud login: browser open ok=")
                                 + (opened ? "1" : "0"));

    out.ok = true;
    out.loginUrl = url;
    out.redirectUri = redirect;
    out.port = port;
    out.browserOpened = opened;
    return out;
}

BrowserLoginResult browserLoginWait(int timeoutMs, const std::atomic<bool>* cancel)
{
    BrowserLoginResult out;
    SessionState& s = session();
    std::string verifier;
    std::string state;
    std::string redirect;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.active) {
            out.error = "本机登录会话已失效,请重新点击「浏览器登录」。";
            return out;
        }
        verifier = s.verifier;
        state = s.state;
        redirect = s.redirectUri;
    }

    // 阻塞等待(最长 180 秒)。两个取消源:UI 的「取消登录」与调用方的取消令牌。
    const LoopbackResult lb =
        s.loopback.waitForCallback(state, timeoutMs, &s.cancel, cancel);

    switch (lb.outcome) {
    case LoopbackOutcome::StateMismatch:
        // F4:**立刻**收尾、**不发兑换**(负对照 L18 钉这条)。
        out.error = loopbackOutcomeText(lb.outcome);
        break;
    case LoopbackOutcome::NoCode:
        out.error = loopbackOutcomeText(lb.outcome);
        break;
    case LoopbackOutcome::Timeout:
        out.timedOut = true;
        out.error = loopbackOutcomeText(lb.outcome);
        break;
    case LoopbackOutcome::Cancelled:
        out.cancelled = true;
        out.error = loopbackOutcomeText(lb.outcome);
        break;
    case LoopbackOutcome::SocketError:
        out.error = lb.error.empty() ? loopbackOutcomeText(lb.outcome) : lb.error;
        break;
    case LoopbackOutcome::Success: {
        // ⑥ 兑换:auth code **不是** bearer token,必须走 POST /api/v1/auth/token。
        //    clientId 单一来源 = endpoints().clientId(空值已在 endpoints() 里回退常量)。
        const std::string clientId = endpoints().clientId.empty() ? std::string(kCloudClientIdDefault)
                                                                 : endpoints().clientId;
        out.auth = exchangeAuthCode(lb.code, verifier, redirect, clientId);
        if (out.auth.ok && !out.auth.token.empty()) {
            out.ok = true;
            out.statusText = "登录成功,正在读取云端备份列表…";
            CCGSLLogger::instance().info(std::string("cloud login: done ok=1 new=")
                                         + (out.auth.isNew ? "1" : "0"));
        } else {
            // F5:失败后**绝不自动重试**(服务端"先消耗再校验"⇒ 码已作废);
            //     界面只留一个动作:再次点击「用浏览器登录」。
            out.ok = false;
            out.error = out.auth.error;
            CCGSLLogger::instance().warning("cloud login: done ok=0(exchange failed)");
        }
        break;
    }
    default:
        out.error = loopbackOutcomeText(lb.outcome);
        break;
    }

    // 无论哪条路径:会话立刻收尾(清零 verifier/state + 关监听)。
    browserLoginReset();
    if (out.error.empty() && !out.ok) {
        out.error = "浏览器登录未完成,请重新点击「浏览器登录」。";
    }
    return out;
}

} // namespace cloud
} // namespace ccgsl
