/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档下载:**直链优先**(SPEC 13.3/13.5),Range 续传 + 落盘 sha256 校验。
 *
 *   GET /api/v1/backups/{id}/download → {"url","expiresAt","sizeBytes","sha256",
 *                                        "rangeSupported"} → 直接 GET 该直链
 *   (直链是能力凭证:**不写日志**;TTL 未公布 ⇒ 过期就**重新申请**再续;
 *    rangeSupported=false 时把半成品丢掉、只按整包下载)
 *   服务端没有这个接口(老版本/本机 localdisk 联调)⇒ **回退**
 *   GET /api/v1/backups/{id}/content(带我们自己的 Bearer),行为与从前一致。
 *
 * 下载流量超限(123pan 错误码 5113)是**不可重试**类:直接给出明确文案退出。
 *
 * 与上传同源:ResponseHeadersRead + 256KB 有界读取 + 进度节流 + 取消 + 三 catch。
 * 续传语义:目标文件的 `<dest>.partial` 已有字节数就是续传起点(照 `.dlmeta`
 * 的语义);校验通过后改名成正式文件;校验不过把半成品删掉。
 */
#include "pch.h"
#include "CCGSLCloudUpload.h"

#include "CCGSLCloudUploadDetail.h"
#include "CCGSLCommon.h"
#include "CCGSLEncoding.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h" // 超时常量
#include "CCGSLHttpPolicy.h"   // 反缓存策略(唯一实现;上传/账号两条路共用同一份)
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>

namespace ccgsl {
namespace cloud {

namespace {

// 123pan 的错误码 5113 = 自用下载流量超限(SPEC 14.3)。服务端既可能把原始
// code 透出来,也可能映射成 download_traffic_exceeded —— 两种都认。
constexpr auto kTrafficExceededMessage =
    "download_traffic_exceeded: 今日云端下载流量已用完(123pan 5113),需要更高权益;"
    "本轮不做自动重试。";

bool looksLikeTrafficExceeded(int status, const std::string& body)
{
    if (body.find("5113") != std::string::npos
        || body.find("download_traffic_exceeded") != std::string::npos) {
        return true;
    }
    if (status == 403 && body.find("traffic") != std::string::npos) {
        return true;
    }
    return false;
}

std::string apiUrl(const std::string& baseUrl, const std::string& path)
{
    return baseUrl + "/api/v1" + path;
}

std::vector<CloudHeader> authHeaders(const std::string& token)
{
    return std::vector<CloudHeader>{ { "Authorization", "Bearer " + token } };
}

void notify(const CloudProgress& progress, const std::string& phase, int percent,
            const std::string& detail)
{
    if (!progress) {
        return;
    }
    try {
        progress(phase, percent, detail);
    } catch (...) {
    }
}

json parseJsonOrEmpty(const std::string& body)
{
    try {
        if (body.empty()) {
            return json::object();
        }
        return json::parse(body);
    } catch (...) {
        return json::object();
    }
}

struct FileGuard {
    FILE* f = nullptr;
    explicit FileGuard(FILE* file) : f(file) {}
    FileGuard(const FileGuard&) = delete;
    FileGuard& operator=(const FileGuard&) = delete;
    ~FileGuard()
    {
        if (f != nullptr) {
            fclose(f);
        }
    }
    void close()
    {
        if (f != nullptr) {
            fclose(f);
            f = nullptr;
        }
    }
};

long long fileSizeUtf8(const std::string& path)
{
    std::error_code ec;
    const auto size = std::filesystem::file_size(std::filesystem::path(utf8ToWide(path)), ec);
    return ec ? 0 : static_cast<long long>(size);
}

// 单次 Range 下载尝试(不重试、不校验)。
struct OneDownload {
    bool ok = false;
    bool resumeRejected = false;   // 服务端忽略了 Range(回 200)或 416
    bool trafficExceeded = false;  // 5113
    bool linkRejected = false;     // 401/403:直链可能已过期 ⇒ 重新申请
    // ---- 第 6 次构建:429(服务端限流)----
    // 旧实现对 429 **完全不识别**(只认 5113/401/403/404/405/501),落到通用分支
    // `HTTP 429`,然后由重试循环**立刻**再试一遍(两个循环里一次 sleep 都没有)⇒
    // 在"降级兜底桶 30 请求/分钟"的现实下,4 次尝试等于 4 次全撞墙。
    bool rateLimited = false;
    int retryAfterSec = 0;         // 仅 rateLimited 时有意义(响应头 Retry-After;0 = 没带)
    int status = 0;
    long long written = 0;
    std::string error;
};

// 读小响应体(错误响应)用:直链的错误体是 123pan 的 JSON,里面可能有 5113。
std::string readSmallBody(const winrt::Windows::Web::Http::HttpResponseMessage& response)
{
    std::string body;
    try {
        auto streamAsync = response.Content().ReadAsInputStreamAsync();
        if (cloudWaitFor(streamAsync, kStreamOpenTimeoutMs, nullptr) != CloudWait::Completed) {
            streamAsync.Cancel();
            return body;
        }
        const auto stream = streamAsync.GetResults();
        winrt::Windows::Storage::Streams::Buffer buffer(16 * 1024);
        winrt::Windows::Foundation::IAsyncOperationWithProgress<
            winrt::Windows::Storage::Streams::IBuffer, uint32_t> read{ nullptr };
        for (int i = 0; i < 4; ++i) {
            read = stream.ReadAsync(buffer, buffer.Capacity(),
                                    winrt::Windows::Storage::Streams::InputStreamOptions::None);
            if (cloudWaitFor(read, kReadTimeoutDefaultMs, nullptr) != CloudWait::Completed) {
                read.Cancel();
                break;
            }
            const auto chunk = read.GetResults();
            read = nullptr;
            if (chunk.Length() == 0) {
                break;
            }
            body.append(reinterpret_cast<const char*>(chunk.data()), chunk.Length());
        }
    } catch (...) {
    }
    return body;
}

// ⚠ `ourApi`(第 9 次构建的产品修复):**下载字节路径必须与上传/账号两条路共用同一份反缓存策略**
//   (`core/CCGSLHttpPolicy.*`,唯一实现)。缺陷实测(第 9 次构建):这条路上原来是**默认** HttpClient
//   ——没有机制级 NoCache 过滤器、请求不带 no-store/Pragma、URL 也不带 `_ts` ⇒ **同一 URL 的第二次
//   下载会被本机 HTTP 缓存直接作答**(服务端一次请求都没收到:`payloadGets=0(part=0 whole=0 cdn=0)`),
//   客户端把上次的旧字节当成本次下载结果落盘(实测:服务端字节被改坏的负例被缓存掩盖 ⇒ 恢复"成功"
//   并写出 5 个文件)。同源事故在本仓早有记录(见 CCGSLCloudUpload.cpp 里那句"响应拿到了、服务端根本
//   没收到这次请求")⇒ 修法就是复用同一份策略,而不是在下载路上另写一套。
//   `ourApi=false` = **第三方签名直链(预签名/CDN)**:一个字都不许加(URL 带签名,改 URL 会破坏签名;
//   123pan 文档只允许 Content-Type)⇒ 那条路保持原样(默认客户端 + 调用方给的头)。
OneDownload downloadOnce(const std::string& url, const std::vector<CloudHeader>& headers,
                         long long resumeFrom, long long initialWritten, FILE* file, long long total,
                         const CloudProgress& progress, const std::atomic<bool>* cancel,
                         bool ourApi)
{
    OneDownload r;
    r.written = initialWritten;
    try {
        winrt::Windows::Web::Http::HttpClient client = ourApi
            ? httppolicy::makeOurApiClient()
            : winrt::Windows::Web::Http::HttpClient();
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(kHttpUserAgent);
        winrt::Windows::Web::Http::HttpRequestMessage msg;
        msg.Method(winrt::Windows::Web::Http::HttpMethod::Get());
        msg.RequestUri(winrt::Windows::Foundation::Uri(utf8ToWide(url)));
        for (const auto& h : headers) {
            // ⚠ 返回值必须核对(与上传层同一条纪律):这两个头都是**必需**的 ——
            // Authorization 丢了 = 未鉴权请求;Range 丢了更坏:服务端会退成整份 200,
            // 而我们的写指针仍在续传偏移上 ⇒ **静默写出损坏的 zip**。
            // 失败 ⇒ 这次下载直接失败,原因可读。
            if (!msg.Headers().TryAppendWithoutValidation(utf8ToWide(h.name),
                                                         utf8ToWide(h.value))) {
                r.error = "请求头 " + h.name + " 未能附加(WinRT 头集合拒绝了它)";
                return r;
            }
        }
        if (ourApi) {
            // 反缓存头同样是"设了就必须真到线路"的头:附加失败 ⇒ 这次下载直接失败(与上传层同一条纪律)。
            std::string noStoreFail;
            if (!httppolicy::applyNoStoreHeaders(msg, &noStoreFail)) {
                r.error = "反缓存请求头未能附加(" + noStoreFail + ");本次下载未发出";
                return r;
            }
        }
        if (resumeFrom > 0) {
            if (!msg.Headers().TryAppendWithoutValidation(
                    L"Range", utf8ToWide("bytes=" + std::to_string(resumeFrom) + "-"))) {
                r.error = "续传请求头 Range 未能附加(拒绝继续写,避免写出损坏的包)";
                return r;
            }
        }
        auto async = client.SendRequestAsync(
            msg, winrt::Windows::Web::Http::HttpCompletionOption::ResponseHeadersRead);
        const CloudWait w = cloudWaitFor(async, kRequestTimeoutDefaultMs, cancel);
        if (w != CloudWait::Completed) {
            async.Cancel();
            // 三种未完成分开报(G-3 同源;cloudHttpSend 里同一条):Error=连不上,
            // 不是超时 —— 别让它顶着"请求超时"的文案出去。
            r.error = w == CloudWait::Failed
                ? "连接失败"
                : (w == CloudWait::Cancelled ? "用户取消" : "请求超时");
            return r;
        }
        const auto response = async.GetResults();
        r.status = static_cast<int>(response.StatusCode());
        // 响应头(第 6 次构建):429 的 Retry-After 是"该等多久"的唯一权威值。
        // 同一份解析写在 CCGSLCloudUploadDetail.h 的 cloudRetryAfterSecOf(模板:
        // 这里拿到的是 WinRT 原件、上传层拿到的是 CloudHttpReply,两处共用一份实现)。
        r.retryAfterSec = cloudRetryAfterSecOf(response);
        if (r.status != 200 && r.status != 206) {
            const std::string body = readSmallBody(response);
            if (looksLikeTrafficExceeded(r.status, body)) {
                r.trafficExceeded = true;
                r.error = kTrafficExceededMessage;
                return r;
            }
            if (r.status == 401 || r.status == 403) {
                r.linkRejected = true;
                r.error = "link rejected HTTP " + std::to_string(r.status);
                return r;
            }
            if (r.status == 429) {
                // 服务端限流(路径类限流带 Retry-After: 10)⇒ **可重试但必须退避**,
                // 由调用循环按 cloudPlanRetryWait 等;响应体里可能还有 ratelimit_host 的说明。
                r.rateLimited = true;
                r.error = cloudRateLimitText(r.retryAfterSec, 0, false);
                return r;
            }
            if (r.status == 416) {
                r.resumeRejected = true;
                r.error = "range not satisfiable";
                return r;
            }
            r.error = "HTTP " + std::to_string(r.status);
            return r;
        }
        if (resumeFrom > 0 && r.status == 200) {
            // 服务端/直链不支持 Range(或忽略了我们的 Range):半成品前缀不可信。
            r.resumeRejected = true;
            r.error = "server ignored Range";
            return r;
        }
        auto streamAsync = response.Content().ReadAsInputStreamAsync();
        const CloudWait sw = cloudWaitFor(streamAsync, kStreamOpenTimeoutMs, cancel);
        if (sw != CloudWait::Completed) {
            streamAsync.Cancel();
            // G-3 同源:Error(连接被重置/断开)**不是**"读取超时" —— 分开报,
            // 否则用户按"等一等就好"理解,与事实相反。
            r.error = sw == CloudWait::Failed
                ? "连接失败(响应体读取中断)"
                : (sw == CloudWait::Cancelled ? "用户取消" : "读取超时");
            return r;
        }
        const auto stream = streamAsync.GetResults();
        winrt::Windows::Storage::Streams::Buffer buffer(256 * 1024);
        winrt::Windows::Foundation::IAsyncOperationWithProgress<
            winrt::Windows::Storage::Streams::IBuffer, uint32_t> read{ nullptr };
        auto lastProgress = std::chrono::steady_clock::now();
        bool readTimeout = false;
        for (;;) {
            if (cancel != nullptr && cancel->load()) {
                if (read) {
                    read.Cancel();
                }
                r.error = "用户取消";
                return r;
            }
            read = stream.ReadAsync(buffer, buffer.Capacity(),
                                    winrt::Windows::Storage::Streams::InputStreamOptions::None);
            const CloudWait rw = cloudWaitFor(read, kReadTimeoutDefaultMs, cancel);
            if (rw != CloudWait::Completed) {
                read.Cancel();
                // 三条路都要保留"已落盘前缀可续传"的语义(下面的 readTimeout 早退),
                // 但**文案必须与事实一致**(G-3 同源):Error=连接断,不是"下载超时"。
                readTimeout = true;
                r.error = rw == CloudWait::Failed
                    ? "连接失败(下载中断,已落盘部分可续传)"
                    : (rw == CloudWait::Cancelled ? "用户取消" : "下载超时");
                break;
            }
            const auto chunk = read.GetResults();
            read = nullptr;
            if (chunk.Length() == 0) {
                break;
            }
            if (fwrite(chunk.data(), 1, chunk.Length(), file) != chunk.Length()) {
                r.error = "write failed";
                return r;
            }
            r.written += chunk.Length();
            // 进度节流(~100ms),避免密集刷 UI。
            if (progress != nullptr
                && (std::chrono::steady_clock::now() - lastProgress
                        >= std::chrono::milliseconds(100)
                    || (total > 0 && r.written >= total))) {
                lastProgress = std::chrono::steady_clock::now();
                const int percent = total > 0 ? static_cast<int>(r.written * 100 / total) : 0;
                notify(progress, "download", percent,
                       "bytes=" + std::to_string(r.written) + "/" + std::to_string(total));
            }
        }
        if (readTimeout) {
            return r;
        }
        const bool cancelled = cancel != nullptr && cancel->load();
        r.ok = !cancelled;
        if (cancelled) {
            r.error = "用户取消";
        } else if (progress != nullptr) {
            const int percent = total > 0 ? static_cast<int>(r.written * 100 / total) : 0;
            notify(progress, "download", percent,
                   "bytes=" + std::to_string(r.written) + "/" + std::to_string(total));
        }
    } catch (const winrt::hresult_error& e) {
        r.error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        r.error = e.what();
    } catch (...) {
        r.error = "未知异常";
    }
    return r;
}

// 取得本次下载要用的地址(基址 **T**:整份/分卷的字节路径,SPEC §17 归属表 #16/#17)。
// 直链优先;服务端没有该接口 ⇒ 回退代理地址。
struct DownloadTarget {
    bool ok = false;
    std::string url;
    std::vector<CloudHeader> headers; // 直链为空(**不带 Authorization**),代理带 Bearer
    bool direct = false;
    bool rangeSupported = true;
    long long sizeBytes = 0;
    std::string sha256;
    std::string error;
};

DownloadTarget acquireTarget(const std::string& baseUrl, const std::string& token,
                            const std::string& id, bool allowDirect, int partIndex)
{
    // partIndex==0 ⇒ 旧的整份端点(退化单卷);>0 ⇒ /parts/{index}/... (SPEC §16.5.9)
    const std::string base = partIndex > 0 ? ("/backups/" + id + "/parts/"
                                              + std::to_string(partIndex))
                                           : ("/backups/" + id);
    DownloadTarget t;
    if (allowDirect) {
        // ⚠ 死路径(第 6 次构建**已把它从调用点的初值里拿掉**):服务端已移除
        // `GET …/download` 直链签发(internal/api/router.go:230-232;backups.go 的注释
        // 逐字写着"路由已删(客户端拿到 404)")⇒ 从这里出去必然 404,再落到下面的 /content。
        // 旧初值是 true ⇒ 每次下载先白发一条必然 404 的请求(降级兜底桶 30 请求/分钟下
        // 等于请求数翻倍)。两个下载循环的 `allowDirect` 初值已改 false;这条分支本身**保留**,
        // 因为 404/405/501 的**回退**逻辑仍要覆盖"老服务端/本机 localdisk 提供该接口"的形态,
        // 且将来服务端重新签发直链时不必再动控制流。
        // 请求归属仍是**字节路径** ⇒ 与 /content 同一个基址 T。
        const CloudHttpReply d = cloudHttpSend(
            "GET", apiUrl(baseUrl, base + "/download"), authHeaders(token),
            std::string(), std::string(), kRequestTimeoutDefaultMs, nullptr, {},
            CloudRequestOwner::OwnApi, EndpointBase::Transfer);
        if (d.transportOk && d.status == 200) {
            const json j = parseJsonOrEmpty(d.body);
            t.url = jget(j, "url", std::string());
            t.sizeBytes = jget(j, "sizeBytes", 0LL);
            t.sha256 = jget(j, "sha256", std::string());
            t.rangeSupported = j.contains("rangeSupported") && j["rangeSupported"].is_boolean()
                ? j["rangeSupported"].get<bool>()
                : true;
            if (t.url.rfind("http://", 0) == 0 || t.url.rfind("https://", 0) == 0) {
                t.ok = true;
                t.direct = true;
                // 直链是能力凭证:**不写日志**(只记"签发了一次")。
                CCGSLLogger::instance().info("cloud download direct link issued id="
                                             + cloudShortId(id));
                return t;
            }
            t.error = "download url missing";
            return t;
        }
        if (d.transportOk && looksLikeTrafficExceeded(d.status, d.body)) {
            t.error = kTrafficExceededMessage;
            return t;
        }
        if (d.transportOk && d.status != 404 && d.status != 405 && d.status != 501) {
            t.error = cloudHttpErrorText(d);
            return t;
        }
        // 404/405/501:服务端没有直链接口(或本机 localdisk)⇒ 落到代理路径。
    }
    t.url = apiUrl(baseUrl, base + "/content"); // T8:下载字节路径 ⇒ 基址 T
    // 自家 API 的 GET 一律带 `_ts` 缓存击穿(与 cloudHttpSend 同一条策略;第三方签名 URL 绝不动)。
    httppolicy::appendCacheBuster(t.url);
    t.headers = authHeaders(token);
    t.ok = true;
    t.direct = false;
    return t;
}

} // namespace

// 逐卷下载(SPEC §16.5.9):与整份下载同一套 Range 续传/直链/5113 处理,
// 只是端点是 /parts/{i}/... 且期望值由调用方(服务端 detail)给出。
bool downloadBackupPart(const std::string& id, int partIndex, const std::string& destZipPath,
                        long long expectedSize, const std::string& expectedSha,
                        CloudProgress progress, std::string& error,
                        const std::atomic<bool>* cancel, int partTotal)
{
    error.clear();
    try {
        if (!cloudSafeId(id) || partIndex <= 0) {
            error = "invalid part download args";
            return false;
        }
        const std::string baseUrl = resolvedBaseUrl();          // A:GET /backups/{id} 读期望值
        const std::string transferBaseUrl = resolvedTransferBaseUrl(); // T:下载字节路径
        const std::string token = resolvedToken();
        if (baseUrl.empty() || transferBaseUrl.empty() || token.empty()) {
            error = baseUrl.empty() ? "cloud base url not configured" : "not logged in";
            return false;
        }
        long long wantSize = expectedSize;
        std::string wantSha = expectedSha;
        // 期望值缺失时回读 detail 补齐(服务端是权威)
        if (wantSize <= 0 || wantSha.empty()) {
            const CloudHttpReply g = cloudHttpSend(
                "GET", apiUrl(baseUrl, "/backups/" + id), cloudJsonHeaders(token), std::string(),
                std::string(), kRequestTimeoutDefaultMs, cancel);
            if (g.transportOk && g.status == 200) {
                try {
                    const json j = json::parse(g.body);
                    if (j.is_object() && j.contains("parts") && j["parts"].is_array()) {
                        for (const auto& p : j["parts"]) {
                            if (jget(p, "index", 0) == partIndex) {
                                if (wantSize <= 0) {
                                    wantSize = jget(p, "sizeBytes", 0LL);
                                }
                                if (wantSha.empty()) {
                                    wantSha = jget(p, "sha256", std::string());
                                }
                            }
                        }
                    }
                } catch (...) {
                }
            }
        }
        if (wantSize <= 0) {
            error = "server reported empty part";
            return false;
        }
        const std::string partPath = destZipPath + ".partial";
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(utf8ToWide(destZipPath)).parent_path(), ec);
        if (fileSizeUtf8(destZipPath) == wantSize && !wantSha.empty()
            && fileSha256Hex(destZipPath) == wantSha) {
            notify(progress, "download", 100,
                   "bytes=" + std::to_string(wantSize) + "/" + std::to_string(wantSize)
                       + " part=" + std::to_string(partIndex)
                                           + (partTotal > 0 ? ("/" + std::to_string(partTotal)) : std::string()));
            return true;
        }
        std::filesystem::remove(std::filesystem::path(utf8ToWide(destZipPath)), ec);
        long long have = fileSizeUtf8(partPath);
        if (have >= wantSize) {
            std::filesystem::remove(std::filesystem::path(utf8ToWide(partPath)), ec);
            have = 0;
        }
        bool done = false;
        // ⚠ 第 6 次构建:初值 true → **false**(消除一条必然 404 的请求)。判据:服务端
        // internal/api/router.go:230-232 已**移除** `GET /backups/{id}/download` 与分卷变体
        // (同文件 backups.go 的注释逐字写着"现在:路由已删(客户端拿到 404),下载一律
        // GET …/content")。旧初值每次下载都先白发一条必然 404 的请求 ⇒ 在降级兜底桶
        // 30 请求/分钟下**请求数直接翻倍**。下面的 404/405/501 回退分支保持原样(老服务端/
        // 本机 localdisk 仍可能提供该接口时,由回退逻辑接管;这里只是不再**主动**先试)。
        bool allowDirect = false;
        int waitedTotalMs = 0; // 本卷累计为限流等过多少毫秒(进用户可见文案)
        for (int attempt = 0; attempt < 4 && !done; ++attempt) {
            if (cancel != nullptr && cancel->load()) {
                error = "用户取消";
                return false;
            }
            const DownloadTarget target = acquireTarget(transferBaseUrl, token, id, allowDirect,
                                                       partIndex);
            if (!target.ok) {
                error = target.error;
                return false; // 含 5113:不可重试
            }
            if (!target.rangeSupported && have > 0) {
                std::filesystem::remove(std::filesystem::path(utf8ToWide(partPath)), ec);
                have = 0;
            }
            FILE* file = nullptr;
            const char* mode = have > 0 ? "ab" : "wb";
            if (_wfopen_s(&file, utf8ToWide(partPath).c_str(), utf8ToWide(mode).c_str()) != 0
                || file == nullptr) {
                error = "cannot open partial file";
                return false;
            }
            FileGuard guard(file);
            const OneDownload once = downloadOnce(target.url, target.headers, have, have, file,
                                                  wantSize, progress, cancel,
                                                  /*ourApi=*/!target.direct);
            fflush(file);
            guard.close();
            if (once.trafficExceeded) {
                error = once.error;
                return false;
            }
            if (once.resumeRejected) {
                std::filesystem::remove(std::filesystem::path(utf8ToWide(partPath)), ec);
                have = 0;
                continue;
            }
            if (!once.ok) {
                error = once.error;
                if (error == "用户取消") {
                    return false;
                }
                if (once.rateLimited) {
                    // 429:**必须退避**(旧实现这里连一次 sleep 都没有)。等满再试;
                    // 服务端给的 Retry-After 超过可等待上限,或已经是最后一次尝试 ⇒
                    // 停下并把"建议等待 N 秒"写进用户可见文案。
                    const CloudRetryPlan plan = cloudPlanRetryWait(attempt, once.retryAfterSec,
                                                                   attempt * 7919u + 13u);
                    if (plan.giveUp || attempt + 1 >= 4) {
                        error = cloudRateLimitText(once.retryAfterSec, waitedTotalMs, true);
                        return false;
                    }
                    if (!cloudSleepInterruptible(plan.waitMs, cancel)) {
                        error = "用户取消";
                        return false;
                    }
                    waitedTotalMs += plan.waitMs;
                    have = fileSizeUtf8(partPath);
                    continue;
                }
                if (once.linkRejected && target.direct) {
                    have = fileSizeUtf8(partPath);
                    continue;
                }
                if (once.status == 404 || once.status == 405 || once.status == 501) {
                    allowDirect = false;
                    have = fileSizeUtf8(partPath);
                    continue;
                }
                have = fileSizeUtf8(partPath);
                continue;
            }
            done = true;
        }
        if (!done) {
            if (error.empty()) {
                error = "part download failed";
            }
            return false;
        }
        const long long finalSize = fileSizeUtf8(partPath);
        if (finalSize != wantSize) {
            error = "part size mismatch: got " + std::to_string(finalSize) + " want "
                + std::to_string(wantSize);
            return false;
        }
        if (!wantSha.empty()) {
            notify(progress, "hash", 100, "verifying part sha256");
            const std::string actual = fileSha256Hex(partPath);
            if (actual.empty() || actual != wantSha) {
                error = "part sha256 mismatch (part " + std::to_string(partIndex) + ")";
                std::filesystem::remove(std::filesystem::path(utf8ToWide(partPath)), ec);
                return false;
            }
        }
        std::filesystem::remove(std::filesystem::path(utf8ToWide(destZipPath)), ec);
        std::filesystem::rename(std::filesystem::path(utf8ToWide(partPath)),
                                std::filesystem::path(utf8ToWide(destZipPath)), ec);
        if (ec) {
            error = "rename failed";
            return false;
        }
        CCGSLLogger::instance().info("cloud download part ok id=" + cloudShortId(id) + " part="
                                     + std::to_string(partIndex) + " bytes="
                                     + std::to_string(wantSize));
        return true;
    } catch (const winrt::hresult_error& e) {
        error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = "未知异常";
    }
    return false;
}

bool downloadBackupFile(const std::string& id, const std::string& destZipPath,
                        CloudProgress progress, std::string& error,
                        const std::atomic<bool>* cancel)
{
    error.clear();
    try {
        if (!cloudSafeId(id)) {
            error = "invalid backup id";
            return false;
        }
        const std::string baseUrl = resolvedBaseUrl();          // A:GET /backups/{id} 读期望值
        const std::string transferBaseUrl = resolvedTransferBaseUrl(); // T:下载字节路径
        const std::string token = resolvedToken();
        if (baseUrl.empty() || transferBaseUrl.empty()) {
            error = "cloud base url not configured";
            return false;
        }
        if (token.empty()) {
            error = "not logged in";
            return false;
        }

        // 详情:拿 sizeBytes 与整包 sha256(服务端的期望值,落盘后校验)。
        long long expectedSize = 0;
        std::string expectedSha;
        {
            const CloudHttpReply g = cloudHttpSend(
                "GET", apiUrl(baseUrl, "/backups/" + id), cloudJsonHeaders(token),
                std::string(), std::string(), kRequestTimeoutDefaultMs, cancel);
            if (!g.transportOk) {
                error = "detail failed: " + g.error;
                return false;
            }
            if (g.status != 200) {
                if (looksLikeTrafficExceeded(g.status, g.body)) {
                    error = kTrafficExceededMessage;
                    return false;
                }
                error = cloudHttpErrorText(g);
                return false;
            }
            const json j = parseJsonOrEmpty(g.body);
            expectedSize = jget(j, "sizeBytes", 0LL);
            expectedSha = jget(j, "sha256", std::string());
        }
        if (expectedSize <= 0) {
            error = "server reported empty backup";
            return false;
        }

        const std::string partPath = destZipPath + ".partial";
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(utf8ToWide(destZipPath)).parent_path(), ec);

        // 已经是一份完整的落盘文件:校验通过就直接用,不重复下载。
        if (fileSizeUtf8(destZipPath) == expectedSize && !expectedSha.empty()
            && fileSha256Hex(destZipPath) == expectedSha) {
            notify(progress, "done", 100,
                   "bytes=" + std::to_string(expectedSize) + "/" + std::to_string(expectedSize));
            return true;
        }
        // 不完整/校验不过的旧文件:删掉重来(正式文件只在"校验通过"之后才存在)。
        std::filesystem::remove(std::filesystem::path(utf8ToWide(destZipPath)), ec);

        long long have = fileSizeUtf8(partPath);
        if (have >= expectedSize) {
            std::filesystem::remove(std::filesystem::path(utf8ToWide(partPath)), ec);
            have = 0;
        }

        bool done = false;
        // 与逐卷下载同一条修法:不再先发那条必然 404 的 `GET …/download`(路由服务端已删)。
        bool allowDirect = false;
        int waitedTotalMs = 0; // 累计为限流等过多少毫秒(进用户可见文案)
        for (int attempt = 0; attempt < 4 && !done; ++attempt) {
            if (cancel != nullptr && cancel->load()) {
                error = "用户取消";
                return false;
            }
            const DownloadTarget target = acquireTarget(transferBaseUrl, token, id, allowDirect, 0);
            if (!target.ok) {
                error = target.error;
                return false; // 含 5113:不可重试
            }
            if (target.sizeBytes > 0) {
                expectedSize = target.sizeBytes;
            }
            if (!target.sha256.empty()) {
                expectedSha = target.sha256;
            }
            if (!target.rangeSupported && have > 0) {
                // 直链不支持 Range:半成品不能用,丢掉重头下。
                std::filesystem::remove(std::filesystem::path(utf8ToWide(partPath)), ec);
                have = 0;
            }

            FILE* file = nullptr;
            const char* mode = have > 0 ? "ab" : "wb";
            if (_wfopen_s(&file, utf8ToWide(partPath).c_str(), utf8ToWide(mode).c_str()) != 0
                || file == nullptr) {
                error = "cannot open partial file";
                return false;
            }
            FileGuard guard(file);
            const OneDownload once = downloadOnce(target.url, target.headers, have, have, file,
                                                  expectedSize, progress, cancel,
                                                  /*ourApi=*/!target.direct);
            fflush(file);
            guard.close();
            if (once.trafficExceeded) {
                error = once.error;
                return false; // 5113:明确文案 + 不自动重试
            }
            if (once.resumeRejected) {
                std::filesystem::remove(std::filesystem::path(utf8ToWide(partPath)), ec);
                have = 0;
                continue;
            }
            if (!once.ok) {
                error = once.error;
                if (error == "用户取消") {
                    return false; // 取消不重试;半成品留着续传
                }
                if (once.rateLimited) {
                    // 429:退避后再试(旧实现:不识别 429、且循环里没有任何 sleep)。
                    const CloudRetryPlan plan = cloudPlanRetryWait(attempt, once.retryAfterSec,
                                                                   attempt * 7919u + 13u);
                    if (plan.giveUp || attempt + 1 >= 4) {
                        error = cloudRateLimitText(once.retryAfterSec, waitedTotalMs, true);
                        return false;
                    }
                    if (!cloudSleepInterruptible(plan.waitMs, cancel)) {
                        error = "用户取消";
                        return false;
                    }
                    waitedTotalMs += plan.waitMs;
                    have = fileSizeUtf8(partPath);
                    continue;
                }
                if (once.linkRejected && target.direct) {
                    // 直链过期/失效:**重新申请**再来(这就是"能续就续"的代价)。
                    have = fileSizeUtf8(partPath);
                    continue;
                }
                if (once.status == 404 || once.status == 405 || once.status == 501) {
                    allowDirect = false; // 直链不可用 ⇒ 下次走代理
                    have = fileSizeUtf8(partPath);
                    continue;
                }
                have = fileSizeUtf8(partPath);
                continue;
            }
            done = true;
        }
        if (!done) {
            if (error.empty()) {
                error = "download failed";
            }
            return false;
        }

        // 落盘校验:先比大小,再流式算 sha256。
        const long long finalSize = fileSizeUtf8(partPath);
        if (finalSize != expectedSize) {
            error = "size mismatch: got " + std::to_string(finalSize) + " want "
                + std::to_string(expectedSize);
            return false;
        }
        if (!expectedSha.empty()) {
            notify(progress, "hash", 100, "verifying sha256");
            const std::string actual = fileSha256Hex(partPath);
            if (actual.empty() || actual != expectedSha) {
                error = "sha256 mismatch";
                // 半成品前缀已经不可信(可能是坏包):删掉,别让它污染下次续传。
                std::filesystem::remove(std::filesystem::path(utf8ToWide(partPath)), ec);
                return false;
            }
        }
        std::filesystem::remove(std::filesystem::path(utf8ToWide(destZipPath)), ec);
        std::filesystem::rename(std::filesystem::path(utf8ToWide(partPath)),
                                std::filesystem::path(utf8ToWide(destZipPath)), ec);
        if (ec) {
            error = "rename failed";
            return false;
        }
        notify(progress, "done", 100,
               "bytes=" + std::to_string(expectedSize) + "/" + std::to_string(expectedSize));
        CCGSLLogger::instance().info("cloud download ok id=" + cloudShortId(id)
                                     + " bytes=" + std::to_string(expectedSize));
        return true;
    } catch (const winrt::hresult_error& e) {
        error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = "未知异常";
    }
    return false;
}

} // namespace cloud
} // namespace ccgsl
