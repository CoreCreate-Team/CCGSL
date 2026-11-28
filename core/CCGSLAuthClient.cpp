/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档:账号层 HTTP 客户端实现(唯一一份 /api/v1 调用层)。
 *
 * 复用来源(SPEC 第 3 节/任务书指定):
 *   - 通用请求的骨架照 core/ModpackConvertManifest.h 的 httpRequest(HttpRequestSpec)
 *     —— 那是全仓库唯一"支持自定义 header 的通用 POST"(Bearer 就靠它);
 *     它定义在只给整合包转换用的头里(匿名 namespace),不能直接包含,故此处按同一
 *     写法实现一份,并保持同样的三 catch 与错误落地方式。
 *   - 状态码语义照 core/CCGSLSyncHttp.h 的 syncHttpRequest:拿到响应就写 statusOut,
 *     拿不到就是 0 —— "限流 429"与"断网"必须是两条不同的信息。
 *   - 超时数字取 core/CCGSLHttpDownload.h:27-42 的常量(单一来源,不写魔法数)。
 *
 * 日志(SPEC 第 7 节第 3 条):只写 **请求路径 / HTTP 状态码 / 耗时 / 服务端错误码**。
 * 手机号全量、验证码、Token 一律不进日志 —— 仓库 logger 没有脱敏能力,只能靠调用侧;
 * 所以本文件里所有日志点都只拼这几个字段,不做任何"顺手把请求体打出来"的事。
 *
 * **反缓存(复核 R-2)**:本文件是**另一套 HTTP 栈**(裸 HttpClient,与云存档上传层的
 * cloudHttpSend 并列),但反缓存策略只有一份实现 —— core/CCGSLHttpPolicy.h。两处都
 * 必须走它(机制级 NoCache 过滤器 + no-store/Pragma + GET 的 _ts),改一处忘一处就会
 * 留下"响应拿到、服务端没收到请求"那条缝。见 netRequest() 顶部注释。
 */

#include "pch.h"
#include "CCGSLAuthClient.h"

#include <chrono>
#include <cstdio> // sscanf_s(RFC3339 解析)
#include <ctime>  // _mkgmtime64
#include <string>
#include <utility>
#include <vector>

#include "CCGSLAiAccount.h"    // 登出时一并清掉官方 AI 凭据(ai_account.bin)
#include "CCGSLCloudAccount.h" // logout() 的"登出即删"
#include "CCGSLCloudConfig.h"
#include "CCGSLCloudUploadDetail.h" // cloudWaitFor(**唯一实现**)/ resolvedTransferBaseUrl
#include "CCGSLCommon.h"       // kHttpUserAgent / utf8ToWide
#include "CCGSLHttpDownload.h" // HTTP 超时常量(单一来源)
#include "CCGSLHttpPolicy.h"   // 反缓存策略(唯一实现;上传层共用同一份)
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"

namespace ccgsl {
namespace cloud {

namespace {

// 超时:全部来自 CCGSLHttpDownload.h 的常量(毫秒 → 显示用的秒,只做换算不写新数)。
constexpr int kRequestTimeoutMs = kRequestTimeoutDefaultMs;                 // 30_000
constexpr int kReadTimeoutMs = kReadTimeoutDefaultMs;                       // 60_000
constexpr int kRequestTimeoutSec = kRequestTimeoutDefaultMs / 1000;         // 30
constexpr int kReadTimeoutSec = kReadTimeoutDefaultMs / 1000;               // 60

const char* const kNoServerText = "未配置服务端地址(Cloud.baseUrl 为空且未注入编译期地址)";

// 网络层结果:ok 表示"拿到了响应"(4xx/5xx 也算拿到);status=0 表示根本没拿到。
struct NetResult {
    bool got = false;
    int status = 0;
    std::string body;
    std::string error;
    // 429 的 Retry-After(秒;响应没带就是 0)。文案要能说"建议等待 N 秒",
    // 而不是让用户猜(服务端限流默认 60/min,见 router.go 的 tokenLimiter)。
    int retryAfterSec = 0;
};

// HTTP 状态码 → 可读中文(SPEC 第 4 节的语义表)。
std::string statusText(int status)
{
    switch (status) {
    case 200: return "OK";
    case 400: return "参数错误";
    case 401: return "未认证或登录已失效";
    case 403: return "无权限";
    case 404: return "接口不存在";
    case 409: return "冲突";
    case 413: return "超出配额";
    case 429: return "请求过于频繁";
    case 500: return "服务端内部错误";
    default: break;
    }
    if (status >= 500) {
        return "服务端错误";
    }
    return "请求失败";
}

// 错误响应 → 可读中文。支持 SPEC 第 4 节的 {"error":{"code","message"}},
// 也容忍顶层 message/code 与"根本不解 JSON"的情况。**不回显响应体原文**:
// error 文本会进 UI/日志,不能把服务端可能带上来的敏感字段原样带出去。
std::string mapErrorText(const json& j, int status)
{
    std::string code;
    std::string message;
    if (j.is_object()) {
        const json e = jget(j, "error", json::object());
        if (e.is_object()) {
            code = jget(e, "code", std::string());
            message = jget(e, "message", std::string());
        } else if (e.is_string()) {
            message = e.get<std::string>();
        }
        if (message.empty()) {
            message = jget(j, "message", std::string());
        }
        if (code.empty()) {
            code = jget(j, "code", std::string());
        }
    }
    std::string out = (status > 0)
                          ? ("HTTP " + std::to_string(status) + " " + statusText(status))
                          : std::string("网络不可达");
    if (!code.empty()) {
        out += " [" + code + "]";
    }
    if (!message.empty()) {
        out += ": " + message;
    }
    return out;
}


// 只允许这几个字段进日志:路径 / 状态码 / 耗时 / 错误码。调用方不得往里塞别的。
void logCall(const std::string& path, int status, long long elapsedMs, const std::string& code)
{
    std::string line = "cloud: " + path + " status=" + std::to_string(status)
                     + " " + std::to_string(elapsedMs) + "ms";
    if (!code.empty()) {
        line += " code=" + code;
    }
    // 非 2xx(含 status=0 断网)按 warning 记,便于排查;成功按 debug 记,不刷日志。
    if (status >= 200 && status < 300) {
        CCGSLLogger::instance().debug(line);
    } else {
        CCGSLLogger::instance().warning(line);
    }
}

// 从错误响应里取错误码(仅用于日志)。没有就返回空串。
std::string errorCodeOf(const std::string& body)
{
    const json j = json::parse(body, nullptr, false);
    if (!j.is_object()) {
        return std::string();
    }
    const json e = jget(j, "error", json::object());
    if (e.is_object()) {
        return jget(e, "code", std::string());
    }
    return jget(j, "code", std::string());
}

// RFC3339("2026-09-20T04:00:00Z" / 带小数秒 / 带 ±HH:MM 偏移)→ epoch 毫秒。
// 解析不了返回 0 = "到期时间未知"(调用方按"本地仍持有凭据"处理,不据此判死)。
long long parseRfc3339Ms(const std::string& s)
{
    // 最短合法形式 "2026-09-20T04:00:00Z" 就是 20 字节。
    if (s.size() < 20) {
        return 0;
    }
    std::tm tm{};
    if (sscanf_s(s.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d",
                 &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
                 &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6) {
        return 0;
    }
    size_t i = 19; // 秒的最后一位之后
    long long fracMs = 0;
    if (i < s.size() && s[i] == '.') {
        ++i;
        long long scale = 100;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9' && scale > 0) {
            fracMs += static_cast<long long>(s[i] - '0') * scale;
            scale /= 10;
            ++i;
        }
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            ++i; // 多出来的小数位丢弃(毫秒已经够了)
        }
    }
    long long offsetMinutes = 0;
    if (i < s.size()) {
        const char tail = s[i];
        if (tail == '+' || tail == '-') {
            int oh = 0;
            int om = 0;
            if (sscanf_s(s.c_str() + i + 1, "%2d:%2d", &oh, &om) != 2) {
                return 0;
            }
            offsetMinutes = static_cast<long long>(oh) * 60 + om;
            if (tail == '-') {
                offsetMinutes = -offsetMinutes;
            }
        } else if (tail != 'Z' && tail != 'z') {
            return 0; // 未知后缀:宁可不给到期时间,也不猜
        }
    }
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    const __time64_t utc = _mkgmtime64(&tm);
    if (utc == static_cast<__time64_t>(-1)) {
        return 0;
    }
    return static_cast<long long>(utc) * 1000 + fracMs - offsetMinutes * 60000;
}

// 真正的网络层:所有异常在这里落地(**三个 catch 一个都不能少**)。
// got=false 时 status=0 且 error 非空 —— 与 syncHttpRequest 的 statusOut 语义一致。
NetResult netRequest(const std::string& method, const std::string& url,
                     const std::vector<std::pair<std::string, std::string>>& headers,
                     const std::string& jsonBody)
{
    NetResult r;
    try {
        // **反缓存硬化(复核 R-2)**:账号层与云存档上传层是两套 HTTP 栈,但反缓存
        // 策略只有一份实现(core/CCGSLHttpPolicy.h)。这一段三样一个都不能少:
        //   · /api/v1/me 是状态敏感 GET(usedBytes / quotaBytes / backupCount),
        //     auth/token、refresh、logout 全在同一条路上;
        //   · 一旦本地 WinINet/WinRT 缓存或中间代理(系统代理、WPAD/PAC、安全软件
        //     透明代理)喂了旧响应,配额/登录态就会按**陈旧水位**决策 —— 与上传层
        //     踩过的是同一个坑(同一枚 exe 会话 A 全绿、会话 B"响应拿到、服务端根本
        //     没收到这次请求");
        //   · 服务端对所有 JSON 响应都带 Cache-Control: no-store(守规矩的中间层不会
        //     缓存),缺的正是**客户端本地**这层机制保险,所以这里补上。
        // ⚠ 改这里请同步看 cloudHttpSend:两套栈,一个策略。
        winrt::Windows::Web::Http::HttpClient client = httppolicy::makeOurApiClient();
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(kHttpUserAgent);
        winrt::Windows::Web::Http::HttpRequestMessage msg;
        // GET 追加 _ts 缓存击穿参数:只打自家服务端 API(本层没有第三方 URL),
        // 目标地址在调用方拼好后才到这里,这里改的是**请求行**,不改调用方手里的 url。
        std::string finalUrl = url;
        if (method == "GET") {
            httppolicy::appendCacheBuster(finalUrl);
        }
        // utf8ToWide:仓库铁律 —— 一律 UTF-8 std::string 进、宽字符出,不用 path::string()。
        msg.RequestUri(winrt::Windows::Foundation::Uri(utf8ToWide(finalUrl)));
        if (method == "POST") {
            msg.Method(winrt::Windows::Web::Http::HttpMethod::Post());
        } else if (method == "GET") {
            msg.Method(winrt::Windows::Web::Http::HttpMethod::Get());
        } else {
            msg.Method(winrt::Windows::Web::Http::HttpMethod(utf8ToWide(method)));
        }
        if (!jsonBody.empty()) {
            msg.Content(winrt::Windows::Web::Http::HttpStringContent(
                utf8ToWide(jsonBody), winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8,
                L"application/json"));
        }
        for (const auto& h : headers) {
            msg.Headers().Append(utf8ToWide(h.first), utf8ToWide(h.second));
        }
        // 自家 API 一律 no-store/Pragma(与机制级过滤器叠加,互为兜底)。
        // ⚠ 返回值**必须**看:这个 API 的契约是"true = 已附加;否则 false"(不是"总能
        //   附加")。老版本在这里丢掉了返回值 —— 与上传层是同一条缝;附加失败时宁可
        //   让这次请求明确失败,也不要把一个**可被缓存**的状态敏感请求发出去。
        {
            std::string noStoreFail;
            if (!httppolicy::applyNoStoreHeaders(msg, &noStoreFail)) {
                r.error = "反缓存请求头未能附加(" + noStoreFail + ");请求未发出";
                return r;
            }
        }
        // 必须 ResponseHeadersRead:默认完成语义要等**整个响应体**(仓库铁律,见
        // core/CCGSLHttpDownload.h 的实测说明)。本栈响应体很小,但语义保持一致 ——
        // 读体另有独立超时兜底(见下面 bodyAsync 那一段),不吃"等整个 body"的亏。
        auto async = client.SendRequestAsync(
            msg, winrt::Windows::Web::Http::HttpCompletionOption::ResponseHeadersRead);
        // **不再用 C++/WinRT 投影层的阻塞等待**(本窗口 (a) 项的修法;那一对阻塞等待
        // API 的机理与实测细节见 core/CCGSLCloudUploadDetail.h:37-57,本文件刻意不再
        // 出现那两个标识符 —— 验收判据 a-1 要求本文件对它 **0 命中**):
        // 一个异步操作只接受一次完成委派,而投影的阻塞等待 **每次调用都无条件赋委派**
        // (Windows.Foundation.h:5094-5121)⇒ 对同一操作的第二次等待必抛
        // 0x80000018(E_ILLEGAL_DELEGATE_ASSIGNMENT),用户会看到"某个委派在分配时
        // 未获得许可。"这种**与事实不符**的文案。cloudWaitFor 只轮询 Status()、
        // 完全不赋委派(唯一实现在 core/CCGSLCloudUploadDetail.h,上传层同源)。
        // **关键**:Error 状态必须 GetResults() 取**真实 HRESULT**(G-3),这条能力
        // 由 CloudWaitDetail 出参保留 —— 错误码不许被抹平成布尔/成功失败。
        CloudWaitDetail detail;
        const CloudWait w = cloudWaitFor(async, kRequestTimeoutMs, /*cancel=*/nullptr, &detail);
        if (w != CloudWait::Completed) {
            if (w == CloudWait::Failed) {
                std::string why = detail.message;
                if (detail.hasHr) {
                    why += " (0x" + hresultHex(detail.hr) + ")";
                } else {
                    why.clear(); // 拿不到原因时只说"连接失败",不编造
                }
                r.error = why.empty() ? std::string("连接失败") : ("连接失败: " + why);
                return r;
            }
            if (w == CloudWait::Cancelled) {
                r.error = "请求已取消";
                return r;
            }
            r.error = "请求超时(" + std::to_string(kRequestTimeoutSec) + " 秒)";
            return r;
        }
        const auto response = async.GetResults();
        r.got = true;
        r.status = static_cast<int>(response.StatusCode());
        // Retry-After:同一个头有**两种**合法写法 —— 秒数增量("10")与 HTTP 日期
        // ("Wed, 21 Oct 2015 07:28:00 GMT")。这里**不能**按 IReference 家族的读法写:
        // `HttpResponseHeaderCollection::RetryAfter()` 的返回类型是运行时类
        // `HttpDateOrDeltaHeaderValue`(**不是** IReference),它自己没有 Value();
        // 它的两个成员各自才是 IReference:
        //     Delta() -> IReference<Windows::Foundation::TimeSpan>  秒数增量形式,否则 null
        //     Date()  -> IReference<Windows::Foundation::DateTime>  日期形式,否则 null
        // 签名原文(构建机 SDK 10.0.26100.0 的 winrt\Windows.Web.Http.Headers.h,
        // ABI::Windows::Web::Http::Headers::IHttpDateOrDeltaHeaderValue):
        //     virtual HRESULT STDMETHODCALLTYPE get_Date(__FIReference_1_Windows__CFoundation__CDateTime** value) = 0;
        //     virtual HRESULT STDMETHODCALLTYPE get_Delta(__FIReference_1_Windows__CFoundation__CTimeSpan** value) = 0;
        // 语义:头缺失 ⇒ 一个数都不取,retryAfterSec 保持 0(与"响应没带这个头"同一语义);
        //       日期形式 ⇒ 换算成**剩余秒数**(向上取整;已过期 ⇒ 0,即"现在就能重试"),
        //       既不静默丢成 0、也不当成"永不重试"。
        try {
            if (const auto ra = response.Headers().RetryAfter()) {
                long long sec = 0;
                if (const auto delta = ra.Delta()) {
                    sec = std::chrono::duration_cast<std::chrono::seconds>(delta.Value()).count();
                } else if (const auto when = ra.Date()) {
                    // DateTime 与 winrt::clock::now() 同型(见 base.h: clock::time_point
                    // = Windows::Foundation::DateTime),相减得到 TimeSpan。
                    const auto remain = when.Value() - winrt::clock::now();
                    const long long s = std::chrono::ceil<std::chrono::seconds>(remain).count();
                    sec = s > 0 ? s : 0;
                }
                if (sec > 0 && sec < 86400) {
                    r.retryAfterSec = static_cast<int>(sec);
                }
            }
        } catch (...) {
        }
        auto bodyAsync = response.Content().ReadAsStringAsync();
        CloudWaitDetail bodyDetail;
        const CloudWait bw = cloudWaitFor(bodyAsync, kReadTimeoutMs, /*cancel=*/nullptr,
                                         &bodyDetail);
        if (bw != CloudWait::Completed) {
            if (bw == CloudWait::Failed) {
                std::string why = bodyDetail.message;
                if (bodyDetail.hasHr) {
                    why += " (0x" + hresultHex(bodyDetail.hr) + ")";
                }
                r.got = false;
                r.status = 0;
                r.error = "读取响应失败" + (why.empty() ? std::string("(连接已断开)")
                                                      : (": " + why));
                return r;
            }
            if (bw == CloudWait::Cancelled) {
                r.got = false;
                r.status = 0;
                r.error = "读取响应已取消";
                return r;
            }
            r.got = false;
            r.status = 0;
            r.error = "读取响应超时(" + std::to_string(kReadTimeoutSec) + " 秒)";
            return r;
        }
        r.body = winrt::to_string(bodyAsync.GetResults());
        return r;
    } catch (const winrt::hresult_error& e) {
        // C++/WinRT 的 hresult_error **不是** std::exception 的派生类:不单独接
        // 就会一路抛到 std::terminate → 0xC0000409(仓库 F-232 实测过)。
        r.got = false;
        r.status = 0;
        r.error = winrt::to_string(e.message());
        return r;
    } catch (const std::exception& e) {
        r.got = false;
        r.status = 0;
        r.error = e.what();
        return r;
    } catch (...) {
        r.got = false;
        r.status = 0;
        r.error = "未知异常";
        return r;
    }
}

// 登录类响应的统一解析(login / refresh 结构相同)。
AuthResult parseAuthPayload(const std::string& body, int status)
{
    AuthResult r;
    const json j = json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        r.error = "服务端响应不是 JSON 对象(" + mapErrorText(json(), status) + ")";
        return r;
    }
    if (!j.contains("token")) {
        r.error = "服务端响应缺少 token 字段(" + mapErrorText(j, status) + ")";
        return r;
    }
    r.token = jget(j, "token", std::string());
    if (r.token.empty()) {
        r.error = "服务端返回的 token 为空(" + mapErrorText(j, status) + ")";
        return r;
    }
    r.userId = jget(j, "userId", std::string());
    r.isNew = jget(j, "isNew", false);
    r.expiresAtMs = parseRfc3339Ms(jget(j, "expiresAt", std::string()));
    r.ok = true;
    return r;
}

} // namespace

// ---------------------------------------------------------------------------
// 两个基址的**归属**(SPEC §17)+ 404 映射。**唯一实现**:账号层(apiRequest)与
// 上传/下载层(cloudHttpErrorText)都调这三个函数。
//
// 请求落在哪个域名上由调用点**显式声明**(EndpointBase 参数),不用任何"URL 形态"
// 启发式 —— 前缀判定有可构造反例(见 CCGSLCloudUploadDetail.h 的 CloudRequestOwner)。
//
// 404 的两种含义在响应上**不可区分**(服务端跨域 404 与路径不存在是同一个包络、
// 同一个 code、同一句 message,hosts.go:288,294 vs router.go:247)⇒ 判据只能来自
// **调用侧**:本客户端调用的每一条路径都是编译期已知、服务端一定注册过的固定集合,
// 因此对这个集合内**已知路径**拿到 404 只有两种可能 ——
//   ① 该路径不属于当前基址对应的域名(跨域);② 基址整体指错了(指到别的服务)。
// 两种都是**配置错误**,不是"接口不存在"。
// ---------------------------------------------------------------------------

// 所有已知端点前缀(SPEC §17 归属表 1-18 的前缀并集;只列前缀,{id} 段不展开)。
namespace {
constexpr const char* kKnownCloudPathPrefixes[] = {
    "/api/v1/auth/token", "/api/v1/auth/refresh", "/api/v1/auth/logout",
    "/api/v1/me", "/api/v1/health/detail",
    "/api/v1/backups", // 覆盖 /backups 与 /backups/{id} 与全部子路径
    "/health",
};
} // namespace

std::string cloudPathWithoutQuery(const std::string& pathOrFullUrl)
{
    std::string p = pathOrFullUrl;
    // **先剥掉 scheme+authority**(参数名 pathOrFullUrl 就是这么承诺的):
    // 上传/下载层(cloudHttpSend)交给本函数的实参是 apiUrl() 拼出来的**完整 URL**
    // (`http://host:port/api/v1/backups`),而 cloudIsKnownPath() 的前缀表全是
    // 从 '/' 起的路径。不剥的话 "http://…/api/v1/backups" 对任何前缀都 rfind != 0
    // ⇒ 已知路径判定恒为假 ⇒ 上传层那条"404 ⇒ 配置错误"的分支**永远不可达**
    // (账号层传的是相对路径,所以 L23 一直是绿的 —— 两层的差别只在这一处)。
    // 判据:--dev-cloudauth 的 H3(transfer 基址 404 ⇒ 文案含"配置错误")。
    const size_t scheme = p.find("://");
    if (scheme != std::string::npos) {
        const size_t slash = p.find('/', scheme + 3);
        // "http://host" 这种没有路径的形态 ⇒ 视作根路径。
        p = (slash == std::string::npos) ? std::string("/") : p.substr(slash);
    }
    const size_t q = p.find('?');
    if (q != std::string::npos) {
        p = p.substr(0, q);
    }
    const size_t h = p.find('#');
    if (h != std::string::npos) {
        p = p.substr(0, h);
    }
    return p;
}

bool cloudIsKnownPath(const std::string& pathNoQuery)
{
    for (const char* prefix : kKnownCloudPathPrefixes) {
        if (pathNoQuery.rfind(prefix, 0) == 0) {
            return true;
        }
    }
    return false;
}

// statusText(404) 那条"接口不存在"**保留不动**(它是通用层,对**未知**路径仍可用)。
std::string cloudNotFoundText(const std::string& pathNoQuery, EndpointBase base)
{
    if (cloudIsKnownPath(pathNoQuery)) {
        return "配置错误:" + pathNoQuery + " 不在当前 "
               + (base == EndpointBase::Account ? "账号基址(Cloud.baseUrl)"
                                                : "传输基址(Cloud.transferBaseUrl)")
               + " 对应的域名上(服务端按域路由:不属于该域的端点返回 404;详见 §17 归属表)。";
    }
    return "接口不存在(HTTP 404)"; // 理论上到不了:客户端只调已知路径
}

ApiResponse apiRequest(const std::string& method, const std::string& pathOrFullUrl,
                       const std::string& bearerToken, const std::string& jsonBody,
                       const std::vector<std::pair<std::string, std::string>>& extraHeaders,
                       EndpointBase base)
{
    ApiResponse out;
    try {
        std::string url = pathOrFullUrl;
        const bool absolute = (url.rfind("http://", 0) == 0) || (url.rfind("https://", 0) == 0);
        if (!absolute) {
            // 基址归属由调用点显式声明(base 参数,默认 A=account)。
            // 两个基址都在 endpoints() 里规范化过一次(见 CCGSLCloudConfig.cpp)。
            const CloudEndpoints ep = endpoints();
            const std::string base0 =
                (base == EndpointBase::Transfer) ? ep.transferBaseUrl : ep.baseUrl;
            if (base0.empty()) {
                out.error = kNoServerText;
                return out;
            }
            url = base0 + url;
        }
        std::vector<std::pair<std::string, std::string>> headers = extraHeaders;
        if (!bearerToken.empty()) {
            headers.emplace_back("Authorization", "Bearer " + bearerToken);
        }
        const auto t0 = std::chrono::steady_clock::now();
        const NetResult net = netRequest(method, url, headers, jsonBody);
        const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t0).count();
        if (!net.got) {
            // 状态码 0 + 空 body:断网 / 连不上 / 超时 / URL 非法。文案必须带"网络"
            // 字样,让 UI 与自测能把它与"服务端明确拒绝"区分开。
            logCall(pathOrFullUrl, 0, ms, std::string());
            out.status = 0;
            out.error = "网络请求失败: " + net.error;
            return out;
        }
        out.status = net.status;
        out.body = net.body;
        out.retryAfterSec = net.retryAfterSec;
        if (net.status < 200 || net.status >= 300) {
            const json j = json::parse(net.body, nullptr, false);
            logCall(pathOrFullUrl, net.status, ms, errorCodeOf(net.body));
            // 404 的**唯一**覆盖点:对已知路径(§17 归属表)404 只可能是"配错域/配错基址"
            // ⇒ 说"配置错误",不说"接口不存在"(两者在响应上不可区分,判据在调用侧)。
            if (net.status == 404) {
                const std::string known = cloudPathWithoutQuery(pathOrFullUrl);
                if (cloudIsKnownPath(known)) {
                    out.error = cloudNotFoundText(known, base);
                    return out;
                }
            }
            out.error = mapErrorText(j.is_discarded() ? json() : j, net.status);
            return out;
        }
        logCall(pathOrFullUrl, net.status, ms, std::string());
        out.ok = true;
        return out;
    } catch (const winrt::hresult_error& e) {
        // 与 netRequest 里的那条同义(正常到不了这里:网络层已把 WinRT 异常
        // 全部落地);文案同样带"网络"字样,保证 UI/自测的分类判据不会因
        // "异常从哪一层冒出来"而漂移。
        out.ok = false;
        out.status = 0;
        out.error = "网络请求失败: " + winrt::to_string(e.message());
        return out;
    } catch (const std::exception& e) {
        out.ok = false;
        out.status = 0;
        out.error = std::string("请求处理失败: ") + e.what();
        return out;
    } catch (...) {
        out.ok = false;
        out.status = 0;
        out.error = "请求处理失败: 未知异常";
        return out;
    }
}

// ---------------------------------------------------------------------------
// 一次性授权码兑换(公开面唯一凭据签发口:POST /api/v1/auth/token)。
//
// 契约(服务端为准,客户端不得漂移;SPEC §17.4):
//   · 请求体**恰好 4 个键** code / codeVerifier / redirectUri / clientId(camelCase),
//     **没有 state**(handlers.go:20-25 的 tokenExchangeRequest 无这个字段);
//   · redirectUri / clientId 与服务端绑定的值**逐字节**比对(authorization.go:308-314);
//   · 服务端把**全部**失败塌缩成不透明 invalid_grant(400),且"**先消耗再校验**"
//     ⇒ 任何一次兑换尝试(含失败)都作废该码 ⇒ **客户端绝不自动重试**。
// 解析逐字复用 parseAuthPayload(成功响应字段与 login/refresh 完全对齐:
// token / userId / isNew / expiresAt)。
// ---------------------------------------------------------------------------
AuthResult exchangeAuthCode(const std::string& code, const std::string& verifier,
                           const std::string& redirectUri, const std::string& clientId)
{
    AuthResult r;
    if (code.empty()) {
        // 浏览器没把 code 带回来(用户手工改了 URL / 回调没走完)
        r.error = "浏览器没有返回登录凭据,已中止。请重新点击「浏览器登录」。";
        return r;
    }
    if (verifier.empty()) {
        // 本机会话已失效(超时/取消/已用掉):必须**重开流程**,不允许"再试一次"
        r.error = "本机登录会话已失效,请重新点击「浏览器登录」。";
        return r;
    }
    if (redirectUri.empty()) {
        r.error = "回调地址缺失";
        return r;
    }
    if (clientId.empty()) {
        // 空 clientId 必然 invalid_grant(且短信已白花)⇒ 调用方必须回退到常量
        r.error = "客户端标识缺失(Cloud.clientId)";
        return r;
    }

    json body;
    body["code"] = code;
    body["codeVerifier"] = verifier;
    body["redirectUri"] = redirectUri; // **逐字节**原样(见 §1.5 R8:不许重新序列化)
    body["clientId"] = clientId;
    // 注意:body 里**没有** state —— 服务端不校验 state,它由客户端自己在回调处校验。

    const ApiResponse resp = apiRequest("POST", "/api/v1/auth/token", "", body.dump());
    if (!resp.ok) {
        // 文案以**状态码 + 错误码**为准(§1.7.3)。**不许**把服务端的 message 原文
        // 透出:那会诱导下游把"服务端文案"当契约。
        const json j = json::parse(resp.body, nullptr, false);
        std::string code2;
        if (j.is_object()) {
            const json e = jget(j, "error", json::object());
            code2 = e.is_object() ? jget(e, "code", std::string())
                                  : jget(j, "code", std::string());
        }
        if (resp.status == 0) {
            // 码还没被消耗(请求没到服务端)⇒ 文案沿用网络层,可重试但必须重开流程
            r.error = resp.error;
            return r;
        }
        if (resp.status == 400 && code2 == "invalid_grant") {
            r.error = "登录失败(授权码无效、已使用或已过期),请重新点击「浏览器登录」。"
                      " [invalid_grant]";
            return r;
        }
        if (resp.status == 429) {
            // 服务端限流是 per-IP(默认 60/min);带 Retry-After 时如实转告秒数。
            std::string text = "登录请求过于频繁,请稍后重试。 ["
                               + (code2.empty() ? std::string("ratelimit_token") : code2) + "]";
            if (resp.retryAfterSec > 0) {
                text += "(建议等待 " + std::to_string(resp.retryAfterSec) + " 秒)";
            }
            r.error = text;
            return r;
        }
        if (resp.status == 404) {
            // 注意:apiRequest 已经把"已知路径 + 404"翻成"配置错误:…"(§3.4)
            r.error = resp.error.find("配置错误") != std::string::npos
                          ? resp.error
                          : "配置错误:登录接口不在当前服务端地址对应的域名上"
                            "(Cloud.baseUrl 可能配错)。";
            return r;
        }
        if (resp.status == 500) {
            r.error = "服务端内部错误,请稍后重试。";
            return r;
        }
        r.error = resp.error; // 其余 4xx/5xx 走既有 mapErrorText(HTTP nnn + 中文 + [code])
        return r;
    }
    return parseAuthPayload(resp.body, resp.status);
}

AuthResult refreshToken(const std::string& token)
{
    AuthResult r;
    if (token.empty()) {
        r.error = "未登录(缺少 token)";
        return r;
    }
    const ApiResponse resp = apiRequest("POST", "/api/v1/auth/refresh", token, std::string());
    if (!resp.ok) {
        r.error = resp.error;
        return r;
    }
    return parseAuthPayload(resp.body, resp.status);
}

bool logout(const std::string& token)
{
    bool serverOk = false;
    if (token.empty()) {
        // 没有凭据可撤销:仍然执行本地清理(幂等),返回 false 让调用方知道
        // "服务端那边没确认过"。
        clearAccount();
        ccgsl::ai::clearAiAccount(); // 官方 AI 凭据同样"登出即删"(见下)
        return false;
    }
    const ApiResponse resp = apiRequest("POST", "/api/v1/auth/logout", token, std::string());
    serverOk = resp.ok;
    if (!serverOk) {
        CCGSLLogger::instance().warning(
            std::string("cloud: logout 未获服务端确认 status=") + std::to_string(resp.status));
    }
    // SPEC:登出即删。无论服务端是否应答,本地密文凭据立刻消失 —— 留着它才是风险。
    clearAccount();
    // 官方 AI 凭据**同一规则**:它是由这个令牌换来的(每用户一把的虚拟 Key),
    // 用户登出后还留着它 = 换个人登录仍能用上一个人的额度。两个落盘层各自独立
    // (cloud_account.bin / ai_account.bin),所以这里显式清两次。
    ccgsl::ai::clearAiAccount();
    return serverOk;
}

QuotaInfo fetchMe(const std::string& token)
{
    QuotaInfo q;
    if (token.empty()) {
        q.error = "未登录(缺少 token)";
        return q;
    }
    const ApiResponse resp = apiRequest("GET", "/api/v1/me", token, std::string());
    if (!resp.ok) {
        q.error = resp.error;
        return q;
    }
    const json j = json::parse(resp.body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        q.error = "服务端响应不是 JSON 对象(HTTP " + std::to_string(resp.status) + ")";
        return q;
    }
    if (!j.contains("userId")) {
        q.error = "服务端响应缺少 userId 字段(HTTP " + std::to_string(resp.status) + ")";
        return q;
    }
    q.quotaBytes = jget(j, "quotaBytes", static_cast<long long>(0));
    q.usedBytes = jget(j, "usedBytes", static_cast<long long>(0));
    // 增量字段(SPEC 第 11 节"增量修订"):服务端没给 ⇒ 0,不猜、不报错。
    q.trashedBytes = jget(j, "trashedBytes", static_cast<long long>(0));
    q.backupCount = jget(j, "backupCount", 0);
    q.phoneMasked = jget(j, "phoneMasked", std::string());
    q.ok = true;
    return q;
}

} // namespace cloud
} // namespace ccgsl
