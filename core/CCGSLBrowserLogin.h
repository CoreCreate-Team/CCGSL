/*
 * CCGSL - CoreCreateGameServerLauncher
 * 浏览器登录:PKCE(S256)+ state + 回环回调 + 一次性授权码兑换的**完整流程**。
 *
 * 流程(SPEC §17.1;服务端公开面已删除应用内短信路径,客户端不再自己发码/登录):
 *   ① 本机生成 PKCE verifier + state(只在内存)
 *   ② 起 127.0.0.1 回环监听(core/CCGSLLoopbackAuth.h,端口由系统分配、180 秒生命)
 *   ③ ShellExecute 打开 <accountBase>/login?redirect_uri=…&state=…&code_challenge=…
 *      &code_challenge_method=S256
 *   ④ 用户在**系统浏览器**里填手机号 → 收短信 → 填验证码(短信只由浏览器页面触发)
 *   ⑤ 站点校验通过后把浏览器顶层导航到 http://127.0.0.1:<port>/callback?code=…&state=…
 *   ⑥ 客户端校验 state(服务端**不校验** state)⇒ POST /api/v1/auth/token 兑换令牌
 *      (auth code **不是** bearer token)⇒ 调用方 DPAPI 落盘(落盘层零改动)
 *
 * 三条硬性否证(验收要断言):
 *   ① verifier 不得出现在登录 URL 里;② verifier 不得进日志;③ challenge 长度**恰好 43**。
 *
 * 秘密的生命周期:verifier/state 只存在本文件的会话结构里,**绝不**写配置、写磁盘、
 * 进日志;会话结束(成功/超时/取消/state 不匹配/缺 code)时 SecureZeroMemory。
 *
 * 线程模型:begin()/wait() 都在 **worker 线程**上跑(会阻塞,最长 180 秒);
 * cancel() 从 UI 线程调(只置一个 atomic);结果经调用方自己的 dispatch 回 UI。
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include "CCGSLAuthClient.h" // AuthResult(exchangeAuthCode 的返回值)

namespace ccgsl {
namespace cloud {

// 开始一次浏览器登录的结果。
struct BrowserLoginStart {
    bool ok = false;
    std::string error;        // ok=false 时的可读中文(未配置基址 / 监听起不来 …)
    std::string loginUrl;     // 要打开的登录 URL(浏览器打不开时给用户手工复制)
    std::string redirectUri;  // 唯一字符串:既进 query 又进兑换 body
    std::uint16_t port = 0;
    bool browserOpened = false; // F1:false ⇒ "无法打开系统浏览器",监听**继续**等待
};

// 一次浏览器登录的最终结果。
struct BrowserLoginResult {
    bool ok = false;
    std::string error;      // ok=false 时的可读中文(F1..F9 逐条)
    std::string statusText; // 收尾说明(成功时给 UI 直接 SetStatus 用)
    AuthResult auth;        // ok=true 时有效(token/userId/expiresAtMs/isNew)
    bool cancelled = false; // 用户取消
    bool timedOut = false;  // 180 秒到点
};

// ---- 纯逻辑出口(自测 L1-L10 直接用,不经网络;密码学原语不另造第二份)----
// verifier = base64urlNoPad(32 个 CSPRNG 字节) ⇒ 恰好 43 字符(服务端允许的下界)
// state    = 同上;challenge = base64urlNoPad(SHA256(ASCII(verifier))) ⇒ 恰好 43 字符。
std::string pkceVerifierNew();
std::string pkceStateNew();
std::string pkceChallengeOf(const std::string& verifier);
bool pkceValidVerifier(const std::string& verifier);   // 43..128 且 [A-Za-z0-9._~-]
bool pkceValidChallenge(const std::string& challenge); // 恰好 43 且 [A-Za-z0-9_-]
bool pkceValidState(const std::string& state);         // 1..256 且 [A-Za-z0-9\-._~]

// 唯一合法形状:http://127.0.0.1:<显式端口>/callback(**不接受 localhost / https**)。
std::string buildRedirectUri(std::uint16_t port);
// §1.5 R1-R7 的形状闸门(自测 L10 的负对照就吃它)。
bool validRedirectUri(const std::string& uri);
// 只对 query 值做 percent 转义(转义后解码回来必须逐字节等于原串)。
std::string percentEncodeQueryValue(const std::string& raw);
// <accountBase>/login + 恰好 4 个 query 键(redirect_uri/state/code_challenge/
// code_challenge_method=S256)。**verifier 永不进 URL**。
std::string buildLoginUrl(const std::string& accountBase, const std::string& redirectUri,
                          const std::string& state, const std::string& challenge,
                          std::string& error);
// CSPRNG(32 字节;CryptoAPI,与 CCGSLCloudUpload.cpp 同一套 provider 获取方式)。
bool csprngBytes(unsigned char* out, std::size_t n);

// ---- 会话(单例:同一时刻只允许一个登录流程)----
// 生成 PKCE + 起监听 + 打开浏览器。**未配置基址时:不生成 verifier、不起监听**。
BrowserLoginStart browserLoginBegin();
// 阻塞等到"成功 / 超时 / 取消 / 校验失败"。成功后**已经**走完兑换。
BrowserLoginResult browserLoginWait(int timeoutMs, const std::atomic<bool>* cancel = nullptr);
// UI 的「取消登录」:只置一个 atomic,wait() 会在 250ms 内收尾。
void browserLoginCancel();
bool browserLoginActive();
// 手工复制用的登录 URL(F1)。会话结束后为空。
std::string browserLoginManualUrl();
// 结束并清空会话(verifier/state SecureZeroMemory、监听 socket 关闭)。幂等。
void browserLoginReset();
// **只给自测**:当前会话里 verifier+state 的字节数(不应泄露内容)。
// 0 ⇒ 已清零(L17 用它断言"结构体判空")。
std::size_t browserLoginSecretBytes();

} // namespace cloud
} // namespace ccgsl
