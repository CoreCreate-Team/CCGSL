/*
 * CCGSL - CoreCreateGameServerLauncher
 * 请求归属 + 反缓存策略的**唯一实现**(账号层 + 云存档上传/下载层共用)。
 *
 * 背景(实测事故,不是理论):同一枚 exe 在会话 A 全绿、会话 B 里"响应拿到了、
 * 服务端却根本没收到这次请求" —— 中间层(系统代理 / WPAD-PAC / 安全软件的透明
 * 代理)或本地 WinINet/WinRT 缓存喂了旧响应,客户端拿**陈旧水位**继续做决策。
 * 修法是三层叠加,缺一层都还会漏:
 *   1) 机制级:HttpBaseProtocolFilter 的 CacheControl 读写都设 NoCache ——
 *      把"要不要用缓存"从"中间层自觉"变成"客户端本地策略";
 *   2) 协议级:Cache-Control: no-store, no-cache + Pragma: no-cache;
 *   3) URL 级:GET 追加 _ts=<毫秒> 缓存击穿参数。
 *
 * **只对自家服务端 API 套用。** 第三方签名 URL(预签名直传 / CDN 直链)一律不
 * 套用:123pan 文档明确"PUT 只带 Content-Type",而且改 URL(加 _ts)会破坏签名 ——
 * 因此"这条请求是不是自家的"必须由**调用点显式声明**,见
 * core/CCGSLCloudUploadDetail.h 的 CloudRequestOwner。
 *
 * 现在有两套 HTTP 栈用这份策略:账号层 core/CCGSLAuthClient.cpp 的 netRequest、
 * 云存档层 core/CCGSLCloudUpload.cpp 的 cloudHttpSend。它们的"发请求"入口各自
 * 独立(超时语义/错误落地方式不同),但**策略只有这一份实现、两处调用** ——
 * 以后再加 HTTP 栈,照此办理;任何"只改了一边"的加固都会留下同一条缝。
 */
#pragma once

#include <string>

#include <winrt/Windows.Web.Http.h>

namespace ccgsl {
namespace httppolicy {

// ---------------------------------------------------------------- 请求归属
//
// 按 URI 结构比较 **scheme + host + port**(默认端口由 winrt::Uri 归一),**不是**
// 字符串前缀。字符串前缀有已知的可构造反例:
//     http://127.0.0.1:8780@evil.example.com/upload/slice/pre/1
// 前缀确实是自家基址,真 host 却是 evil.example.com(userinfo 构造)。
// 解析失败一律返回 false("宁可不认为是我家的")。
//
// 注意:本函数**不参与**"加不加反缓存头"的决策 —— 那是调用点显式声明的
// (CloudRequestOwner)。这里只用于自检与诊断(见 cloudHttpSend 里的 WARN)。
bool sameOrigin(const std::string& url, const std::string& baseUrl);

// ---------------------------------------------------------------- 反缓存
//
// 自家 API 专用客户端:协议过滤器把缓存读/写都关掉;过滤器建不出来(极罕见)时
// 退回默认客户端并记一条 WARN —— 调用方还会补 no-store/Pragma 与 GET 的 _ts,
// 不算裸奔。
winrt::Windows::Web::Http::HttpClient makeOurApiClient();

// 给自家 API 请求补 `Cache-Control: no-store, no-cache` + `Pragma: no-cache`。
// 走 TryAppendWithoutValidation:自己拼的头不做协议校验。
// ⚠ **但"不做校验"不等于"一定附加成功"**:这个 API 的文档契约是
//   "true = 已附加;否则 false"(learn.microsoft.com)。
//   ⚠ 老版本注释在这里写着"不会被静默丢掉"—— 那句是**错的**,而且正是它让
//   1.0.0.334 的"X-Chunk-Sha256 放错头集合 ⇒ 头静默消失 ⇒ 分片 PUT 100% 400
//   missing_chunk_sha"活到了真机验收。调用方**必须**看返回值:
//     返回 false 时 *failedName(非 null 时)给出**附加失败的头名**(只给名字,
//     头值可能是令牌,不许外传)。
// **调用点只调用一次**(重复调用会追加出重复头)。
bool applyNoStoreHeaders(winrt::Windows::Web::Http::HttpRequestMessage msg,
                         std::string* failedName = nullptr);

// 给自家 API 的 GET 追加 `_ts=<毫秒>` 缓存击穿参数(保留既有 query)。
// **绝不允许**用在第三方签名 URL 上(会破坏签名)。
void appendCacheBuster(std::string& url);

} // namespace httppolicy
} // namespace ccgsl
