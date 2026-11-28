/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档上传:HTTP 原语 / 摘要(SHA-256 + MD5 一趟算) / 分片元数据(续传) /
 * 传输层(proxy 与 direct 两个实现) / 上传编排。
 * 下载(直链 + Range 续传)在 CCGSLCloudUploadPhases.cpp。
 *
 * 本仓库原来没有上传链路(CCGSLHttpDownload.h 只有 GET→落盘;CCGSLSyncHttp.h 是
 * 字符串 body 且没有 ResponseHeadersRead),所以这里按既有铁律新建 —— 见
 * CCGSLCloudUpload.h 顶部的清单。上传方向的骨架与 httpDownloadFile 对称。
 *
 * 两种传输模式(SPEC 13.2/13.3/14.1,以服务端返回的 mode 为准):
 *   proxy : PUT /api/v1/backups/{id}/content(Content-Range 分片,服务端转存)
 *   direct: POST /api/v1/backups/{id}/slice/{n}/url 取一次性预签名地址 →
 *           PUT 该地址(**只带 Content-Type: application/octet-stream,
 *           绝不带 Authorization/Platform;HTTP 200 即成功,响应体为空**)
 *           →(可选)POST /slice/{n}/done
 *   片号从 **1** 开始(123pan 官方编号);片大小以服务端给的 sliceSize 为准;
 *   预签名地址 TTL 未公布 ⇒ **每片临用临取**,PUT 失败**重新取地址**后再试
 *   (绝不复用旧地址)。预签名地址是能力凭证 ⇒ **一律不写日志**。
 */
#include "pch.h"
#include "CCGSLCloudUpload.h"

#include "CCGSLCloudAccount.h" // Token(DPAPI 密文落盘)
#include "CCGSLCloudConfig.h"  // 基址(配置 → 编译期 → 空)
#include "CCGSLCloudUploadDetail.h"
#include "CCGSLCommon.h"
#include "CCGSLEncoding.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h" // 超时常量(27-42 行)单一来源
#include "CCGSLHttpPolicy.h"   // 归属 + 反缓存策略(唯一实现;账号层共用)
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>

#include <wincrypt.h>

namespace ccgsl {
namespace cloud {

namespace {

// 单个分片 PUT 的响应头超时:分片最大 64 MiB,按 1 MiB/s 的保守下限也得留足。
constexpr int kChunkSendTimeoutMs = 300000;      // 5 分钟 / 片

// **单片客户端内存上限 = 该卷的 sliceSize**(整片进内存):
// `cloudHttpSend` 用 `HttpBufferContent`(一份完整缓冲)+ sha256 一趟算(1 MiB 块,
// 不额外复制)。据此:8 MiB 片 ⇒ ≈8 MiB/请求;平台样例 100 MB 片 ⇒ ≈100 MB/请求
// (裁决 §7-M7 允许"原样使用服务端值",这里如实标注这个代价)。
// 为什么没改成流式:WinRT 侧要用 `HttpStreamContent` + 自定义 `IInputStream`
// (或 `FileRandomAccessStream`,但分片是文件的**区间**、不是整文件),要把
// "区间读取 + 进度 + 取消 + 重试重取地址"重写一遍,并重新验证 direct/proxy 两条路;
// 当前判断"成本高、收益低"(只有 direct + 超大 sliceSize 才触发),故**先如实标注**。
constexpr int kJsonRequestTimeoutMs = kRequestTimeoutDefaultMs; // 30s:小 JSON 请求

// ---- 分片 PUT 的重试策略(第 6 次构建:固定 3 次 × 固定 2s ⇒ 指数退避 + 抖动)----
// 为什么改(实测事实,不是口味):
//   · 服务端路径类限流是**按 客户端 IP × 路径类**分桶的;桶表吃满时新来源拿**降级配额**
//     (默认四类全 30 请求/分钟 ⇒ 稳态 1 请求/2s),而上限策略里 `upload` 从 600 降到 30
//     (**20×** 收紧)。旧的"失败后固定等 2s"恰好贴着这条线:一旦某个分片把桶用掉几个
//     名额,后续 3 次重试会在 4 秒内打完 ⇒ 三次全 429,而 429 又被当成可重试 ⇒ 整份上传失败。
//   · 现在:1s 起步、每次 ×2、单次盖上 8s,再加 [0, 25%] 抖动 ⇒ 三次重试的总等待
//     约 3.0~3.8s(**不比旧的 2s+2s=4s 长**),但"越失败越疏",不会把三次挤在 4 秒里。
//   · 服务端明确给了 Retry-After(路径类限流固定 10 秒)⇒ **以服务端为准**
//     (kRetryAfterSleepCapSec = 20 秒以内照等;超过则不再睡,把秒数交给用户文案)。
//   · 尝试次数**保持 3**(不动上游语义:失败仍保留分片元数据、下次从服务端水位续传)。
constexpr int kChunkRetries = 3;              // 与 httpDownloadFile 的 retries 对齐
constexpr int kRetryBackoffBaseMs = 1000;     // 指数退避基数(第 1 次重试前等它)
constexpr int kRetryBackoffMaxMs = 8000;      // 单次等待上限(指数不再往上翻)
constexpr int kRetryJitterPercent = 25;       // 抖动上限:附加 [0, 25%] 的随机量

// 分片重试的抖动种子:从墙钟取(不同进程/不同片错开),只在生产路径用;
// 自测断言的是纯函数 cloudPlanRetryWait(种子由调用方显式给 ⇒ 可确定性复算)。
unsigned retryJitterSeed(int attemptIndex, int sliceNo)
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return static_cast<unsigned>(now)
        ^ (static_cast<unsigned>(attemptIndex) * 2654435761u)
        ^ (static_cast<unsigned>(sliceNo) * 40503u);
}

std::string apiUrl(const std::string& baseUrl, const std::string& path)
{
    return baseUrl + "/api/v1" + path;
}

std::vector<CloudHeader> authHeaders(const std::string& token)
{
    return std::vector<CloudHeader>{ { "Authorization", "Bearer " + token } };
}

std::vector<CloudHeader> jsonHeaders(const std::string& token)
{
    std::vector<CloudHeader> h = authHeaders(token);
    h.push_back({ "Accept", "application/json" });
    return h;
}

void notify(const CloudProgress& progress, const std::string& phase, int percent,
            const std::string& detail)
{
    if (!progress) {
        return;
    }
    // 进度回调在 HTTP 句柄/文件句柄仍开着时被调用:F-232 的教训是回调抛异常
    // 不能带走已经获得的资源(本文件所有出口都有 RAII 守卫),但也不该让
    // UI 侧的小毛病打断上传 —— 这里吞掉回调异常。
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

// 服务端给的 sliceSize/chunkSize 是**权威值**(裁决 §7-M7):原样使用,只做下界
// 保护;荒谬值(>256 MiB)返回 false 让调用方给"可执行错误",**不再静默回退**。
bool resolveSliceBytes(long long raw, long long& out, std::string& error)
{
    error.clear();
    if (raw <= 0) {
        out = kDefaultChunkBytes; // 服务端没给 ⇒ 用 SPEC 4.2 的默认 8 MiB
        return true;
    }
    if (raw > kMaxSliceBytesHardLimit) {
        error = "server_slice_too_large: 服务端给的 sliceSize " + std::to_string(raw)
            + " 字节超出本客户端上限 " + std::to_string(kMaxSliceBytesHardLimit)
            + " 字节;请升级客户端或联系服务端管理员。";
        return false;
    }
    out = raw;
    return true;
}

const char* kHexDigits = "0123456789abcdef";

std::string toHex(const unsigned char* data, size_t len)
{
    std::string hex;
    hex.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        hex.push_back(kHexDigits[data[i] >> 4]);
        hex.push_back(kHexDigits[data[i] & 0x0F]);
    }
    return hex;
}

// 文件句柄守卫(F-232:回调抛异常/提前 return 都必须关句柄)。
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

// ---- 摘要:一次遍历同时喂两个 hash(SHA-256 + MD5)----

struct CryptoGuard {
    HCRYPTPROV prov = 0;
    ~CryptoGuard()
    {
        if (prov != 0) {
            CryptReleaseContext(prov, 0);
        }
    }
};

struct HashGuard {
    HCRYPTHASH hash = 0;
    ~HashGuard()
    {
        if (hash != 0) {
            CryptDestroyHash(hash);
        }
    }
};

std::string finishHash(HCRYPTHASH hash)
{
    DWORD len = 0;
    if (!CryptGetHashParam(hash, HP_HASHVAL, nullptr, &len, 0)) {
        return std::string();
    }
    std::vector<BYTE> buf(len);
    if (!CryptGetHashParam(hash, HP_HASHVAL, buf.data(), &len, 0)) {
        return std::string();
    }
    return toHex(buf.data(), len);
}

// 摘要**原始字节**。小写 hex 版(sha256HexOfBytes/md5HexOfBytes)与 PKCE S256 的
// base64url 版(sha256BytesOfBytes)共用这一份实现 —— 全仓只允许存在一处 SHA-256 取值。
bool digestRawOfBytes(const char* data, size_t len, ALG_ID alg, std::vector<BYTE>& out)
{
    out.clear();
    CryptoGuard prov;
    if (!CryptAcquireContextW(&prov.prov, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) {
        return false;
    }
    HashGuard hash;
    if (!CryptCreateHash(prov.prov, alg, 0, 0, &hash.hash)) {
        return false;
    }
    const size_t kBlock = 1024 * 1024;
    size_t offset = 0;
    while (offset < len) {
        const size_t n = std::min(kBlock, len - offset);
        if (!CryptHashData(hash.hash, reinterpret_cast<const BYTE*>(data + offset),
                           static_cast<DWORD>(n), 0)) {
            return false;
        }
        offset += n;
    }
    DWORD outLen = 0;
    if (!CryptGetHashParam(hash.hash, HP_HASHVAL, nullptr, &outLen, 0)) {
        return false;
    }
    out.resize(static_cast<size_t>(outLen));
    if (!CryptGetHashParam(hash.hash, HP_HASHVAL, out.data(), &outLen, 0)) {
        out.clear();
        return false;
    }
    return true;
}

std::string digestHexOfBytes(const char* data, size_t len, ALG_ID alg)
{
    std::vector<BYTE> buf;
    if (!digestRawOfBytes(data, len, alg, buf)) {
        return std::string();
    }
    return toHex(buf.data(), buf.size());
}

// 一次遍历、两个摘要:123pan 建文件要 etag=文件 MD5,我们的契约要 sha256 做完整性
// 校验。分两次读大文件是纯浪费(10 GiB 的包要读两遍)。
FileDigests fileDigestsStreaming(const std::string& path)
{
    FileDigests out;
    FILE* file = nullptr;
    if (_wfopen_s(&file, utf8ToWide(path).c_str(), L"rb") != 0 || file == nullptr) {
        return out; // 打不开 ≠ 空文件:两个摘要都留空,调用方按失败处理
    }
    FileGuard guard(file);
    CryptoGuard prov;
    if (!CryptAcquireContextW(&prov.prov, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) {
        return out;
    }
    HashGuard sha;
    HashGuard md5;
    if (!CryptCreateHash(prov.prov, CALG_SHA_256, 0, 0, &sha.hash)
        || !CryptCreateHash(prov.prov, CALG_MD5, 0, 0, &md5.hash)) {
        return out;
    }
    std::vector<char> buf(1024 * 1024);
    bool ok = true;
    for (;;) {
        const size_t n = fread(buf.data(), 1, buf.size(), file);
        if (n > 0) {
            if (!CryptHashData(sha.hash, reinterpret_cast<const BYTE*>(buf.data()),
                               static_cast<DWORD>(n), 0)
                || !CryptHashData(md5.hash, reinterpret_cast<const BYTE*>(buf.data()),
                                  static_cast<DWORD>(n), 0)) {
                ok = false;
                break;
            }
        }
        if (n < buf.size()) {
            if (ferror(file) != 0) {
                ok = false;
            }
            break;
        }
    }
    if (ok) {
        out.sha256 = finishHash(sha.hash);
        out.md5 = finishHash(md5.hash);
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------- 基址

std::string normalizeBaseUrl(const std::string& baseUrl)
{
    std::string s = baseUrl;
    while (!s.empty() && (s.back() == '/' || s.back() == ' ')) {
        s.pop_back();
    }
    return s;
}

std::string resolvedBaseUrl()
{
    // endpoints() 是账户域地址的唯一取值点。
    return normalizeBaseUrl(endpoints().baseUrl);
}

// **传输域**基址(SPEC §17):只有"上传/下载字节路径"走它。
// 与 resolvedBaseUrl 同形:通过 endpoints().transferBaseUrl 取值。
// (留空时的兜底已在 endpoints() 里做完:**一律官方传输域常量**,不跟随 account 域)。
std::string resolvedTransferBaseUrl()
{
    return normalizeBaseUrl(endpoints().transferBaseUrl);
}

std::string resolvedToken()
{
    return loadAccount().token;
}

bool resolvedLoggedIn()
{
    return !resolvedToken().empty();
}

// ---------------------------------------------------------------- 摘要 / 共享层

std::string sha256HexOfBytes(const char* data, size_t len)
{
    return digestHexOfBytes(data, len, CALG_SHA_256);
}

// PKCE 的 S256 challenge 要的是 base64url(Go: base64.RawURLEncoding),不是 hex ——
// 两处共用上面那份 digestRawOfBytes,不新造第二份 SHA-256。
bool sha256BytesOfBytes(const char* data, size_t len, unsigned char out[32])
{
    if (out == nullptr) {
        return false;
    }
    std::vector<BYTE> buf;
    if (!digestRawOfBytes(data, len, CALG_SHA_256, buf) || buf.size() != 32) {
        return false;
    }
    for (size_t i = 0; i < 32; ++i) {
        out[i] = static_cast<unsigned char>(buf[i]);
    }
    return true;
}

std::string md5HexOfBytes(const char* data, size_t len)
{
    return digestHexOfBytes(data, len, CALG_MD5);
}

FileDigests fileSha256AndMd5(const std::string& path)
{
    return fileDigestsStreaming(path);
}

std::string fileSha256Hex(const std::string& path)
{
    return fileDigestsStreaming(path).sha256;
}

bool cloudSafeId(const std::string& id)
{
    if (id.empty() || id.size() > 64) {
        return false;
    }
    for (const char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
            || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::string cloudShortId(const std::string& id)
{
    return id.size() <= 12 ? id : id.substr(0, 12);
}

bool cloudReadFileRange(const std::string& path, long long offset, long long len,
                        std::string& out)
{
    out.clear();
    if (offset < 0 || len < 0) {
        return false;
    }
    FILE* file = nullptr;
    if (_wfopen_s(&file, utf8ToWide(path).c_str(), L"rb") != 0 || file == nullptr) {
        return false;
    }
    FileGuard guard(file);
    if (_fseeki64(file, offset, SEEK_SET) != 0) {
        return false;
    }
    out.resize(static_cast<size_t>(len));
    const size_t got = len == 0 ? 0 : fread(&out[0], 1, static_cast<size_t>(len), file);
    if (got != static_cast<size_t>(len)) {
        out.clear();
        return false;
    }
    return true;
}

std::string cloudUploadMetaPath(const std::string& id)
{
    if (!cloudSafeId(id)) {
        return std::string();
    }
    return dataPath("CCGSL/cloud_upload_" + id + ".meta");
}

bool cloudWriteUploadMeta(const std::string& id, const json& meta)
{
    const std::string path = cloudUploadMetaPath(id);
    if (path.empty()) {
        return false;
    }
    // 原子写:同目录临时文件 + MoveFileExW(REPLACE_EXISTING)。
    // 半截 JSON 会让续传读到一个假的 offset,比分片丢失更糟。
    const std::string tmp = path + ".tmp";
    if (!writeFile(tmp, meta.dump(2))) {
        return false;
    }
    const std::wstring wtmp = utf8ToWide(tmp);
    const std::wstring wdst = utf8ToWide(path);
    if (!MoveFileExW(wtmp.c_str(), wdst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(wtmp), ec);
        return false;
    }
    return true;
}

bool cloudReadUploadMeta(const std::string& id, json& meta)
{
    const std::string path = cloudUploadMetaPath(id);
    if (path.empty()) {
        return false;
    }
    const std::string content = readFile(path);
    if (content.empty()) {
        return false;
    }
    try {
        meta = json::parse(content);
        return meta.is_object();
    } catch (...) {
        return false;
    }
}

bool cloudRemoveUploadMeta(const std::string& id)
{
    const std::string path = cloudUploadMetaPath(id);
    if (path.empty()) {
        return false;
    }
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(utf8ToWide(path)), ec);
    return !ec;
}

std::vector<std::string> cloudListUploadMetaIds()
{
    std::vector<std::string> ids;
    const std::string dir = dataPath("CCGSL");
    std::error_code ec;
    const std::filesystem::path wideDir(utf8ToWide(dir));
    if (!std::filesystem::exists(wideDir, ec)) {
        return ids;
    }
    constexpr auto kPrefix = "cloud_upload_";
    constexpr size_t kPrefixLen = 13; // strlen("cloud_upload_")
    constexpr auto kSuffix = ".meta";
    for (const auto& entry : std::filesystem::directory_iterator(wideDir, ec)) {
        std::error_code ec2;
        if (!entry.is_regular_file(ec2)) {
            continue;
        }
        // 宽 → UTF-8:禁止 path::string()(CP_ACP)。
        const std::string name = wideToUtf8(entry.path().filename().wstring());
        if (name.size() <= kPrefixLen + 5 || name.rfind(kPrefix, 0) != 0) {
            continue;
        }
        if (name.compare(name.size() - 5, 5, kSuffix) != 0) {
            continue;
        }
        const std::string id = name.substr(kPrefixLen, name.size() - kPrefixLen - 5);
        if (cloudSafeId(id)) {
            ids.push_back(id);
        }
    }
    return ids;
}

namespace {

// **仅诊断**,不参与任何策略决策(策略由 CloudRequestOwner 显式决定):
// 调用点若把第三方 URL 标成了自家 API(或反之),这里记一条 WARN 供排查。
// 比较的是 URI 的 scheme+host+port(httppolicy::sameOrigin,解析后比较),**不是**
// 字符串前缀 —— `http://127.0.0.1:8780@evil.example.com/...` 这种 userinfo 构造
// 前缀命中但真 host 是别人的,前缀判定会漏掉。不打印完整 URL(可能带签名/令牌),
// 只打印两侧的 origin。
void warnIfOwnerLooksWrong(const std::string& url)
{
    const std::string base = resolvedBaseUrl();
    if (base.empty() || httppolicy::sameOrigin(url, base)) {
        return;
    }
    static std::atomic<bool> warned{ false };
    if (warned.exchange(true)) {
        return;
    }
    std::string urlOrigin = "?";
    std::string baseOrigin = "?";
    try {
        const winrt::Windows::Foundation::Uri u(utf8ToWide(url));
        const winrt::Windows::Foundation::Uri b(utf8ToWide(base));
        urlOrigin = winrt::to_string(u.SchemeName()) + "://" + winrt::to_string(u.Host()) + ":"
            + std::to_string(u.Port());
        baseOrigin = winrt::to_string(b.SchemeName()) + "://" + winrt::to_string(b.Host()) + ":"
            + std::to_string(b.Port());
    } catch (...) {
        // 解析失败:只报"不一致"这一事实,不猜原因。
    }
    CCGSLLogger::instance().warning("cloud: 请求归属标记为自家 API,但其 origin 与配置基址不一致("
                                    + urlOrigin + " vs " + baseOrigin
                                    + ");仅诊断,请求按显式标记照发");
}

} // namespace

CloudHttpReply cloudHttpSend(const std::string& method, const std::string& url,
                             const std::vector<CloudHeader>& headers, const std::string& body,
                             const std::string& contentType, int timeoutMs,
                             const std::atomic<bool>* cancel,
                             const std::vector<CloudHeader>& contentHeaders,
                             CloudRequestOwner owner,
                             EndpointBase base)
{
    CloudHttpReply r;
    // 404 归属映射要的两个事实(SPEC §3.4):**显式**声明,不做 URL 形态启发式。
    r.path = cloudPathWithoutQuery(url);
    r.base = base;
    // 诊断仪(第 11 次构建):step = "这次请求停/抛在哪一步"。**只写不读** ——
    // 生产分支一律不读它,既有 error 文案与返回路径一个字都不变;只有异常/未完成时才
    // 写进 r.failStep 并打一条日志(step + HRESULT,**不带 message/URL** —— 预签名地址
    // 是能力凭证),用于钉死只在慢响应下出现的 E_ILLEGAL_DELEGATE_ASSIGNMENT。
    const char* step = "init";
    try {
        // ---- 归属:由调用点**显式声明**,这里不做任何 URL 形态判定(复核 R-3)。----
        // 老实现用 `url.rfind(resolvedBaseUrl(), 0) == 0`,可被 userinfo 构造绕过
        // (`http://自家:端口@evil.example.com/...` 前缀命中、真 host 是别人的),
        // 也会把同机 stub/反代下的预签名直传误判成自家 API。归属只问构造 URL 的人。
        const bool ourApi = owner == CloudRequestOwner::OwnApi;
        if (ourApi) {
            // 只是自检(见上):标记与真实 origin 不符时留一条 WARN,行为不变。
            warnIfOwnerLooksWrong(url);
        }
        // **反缓存**:策略的唯一实现在 core/CCGSLHttpPolicy.cpp(账号层共用同一份)。
        // 第三方签名 URL 走默认栈(那条路要与 123pan 文档逐字一致:只带 Content-Type)。
        step = "client";
        winrt::Windows::Web::Http::HttpClient client = ourApi
            ? httppolicy::makeOurApiClient()
            : winrt::Windows::Web::Http::HttpClient();
        // UA 也走一条**有返回值**的附加 API(TryParseAdd)。它**不是**服务端契约的一
        // 部分(缺了 UA 请求照样合法),所以判据是"不静默丢弃"而不是"升级成错误":
        // 附加失败记一条 WARN,请求照发。
        if (!client.DefaultRequestHeaders().UserAgent().TryParseAdd(kHttpUserAgent)) {
            CCGSLLogger::instance().warning(
                "cloud: User-Agent 未能附加(非契约头,仅提示,不影响请求)");
        }
        winrt::Windows::Web::Http::HttpRequestMessage msg;
        step = "method";
        msg.Method(winrt::Windows::Web::Http::HttpMethod(utf8ToWide(method)));
        // GET 再加一个缓存击穿参数(**只加在显式标为自家 API 的请求上**):第三方
        // 签名 URL 带签名,改 URL 会破坏签名 ⇒ 那条路一个字都不许动。
        // 老实现还额外看"URL 里有没有 sig="来兜底 —— 已删除:它既拦不住 ?sign=/?token=
        // 这类参数名(真平台的签名参数名在本仓库文档里查不到),又正是因为要兜底才
        // 保留了 URL 形态启发式。**归属已显式,不再需要任何形态猜测**。
        std::string finalUrl = url;
        if (ourApi && method == "GET") {
            httppolicy::appendCacheBuster(finalUrl);
        }
        step = "uri";
        msg.RequestUri(winrt::Windows::Foundation::Uri(utf8ToWide(finalUrl)));
        step = "headers";
        // ⚠ **每一个头附加调用都必须核对返回值** —— 这是 1.0.0.334 那个"能活到真机
        //   验收"的缺陷的**根因中的根因**:`TryAppendWithoutValidation` 的文档契约是
        //   "**true = 已附加;否则 false**"(learn.microsoft.com,HttpRequestHeaderCollection
        //   / HttpContentHeaderCollection.TryAppendWithoutValidation),它**不是**"总能
        //   附加"。返回值被丢掉时头会**静默消失、请求照发**,服务端只能回 400 ——
        //   真机实测:PUT …/content 连续 400 missing_chunk_sha,客户端 UI 只看到
        //   服务端在抱怨一个"我们明明设过"的头。
        //   这里失败 ⇒ **本次请求直接失败**(transportOk=false),原因写进可读错误。
        //   日志只写**头名**:Authorization 之类的头值可能是令牌,绝不进日志/failStep。
        for (const auto& h : headers) {
            if (!msg.Headers().TryAppendWithoutValidation(utf8ToWide(h.name),
                                                          utf8ToWide(h.value))) {
                r.error = "请求头 " + h.name + " 未能附加(WinRT 头集合拒绝了它;请求未发出)";
                r.failStep = std::string(step) + "/append(" + h.name + ")";
                CCGSLLogger::instance().warning("cloud: 请求头附加失败 name=" + h.name
                                               + " —— 请求已中止(不静默丢头)");
                return r;
            }
        }
        // **我们自己的 API 绝不允许任何缓存介入**:GET 全是状态敏感的
        // (uploadedBytes / 详情 / 直链签发),一旦被中间层(系统代理、WPAD/PAC、
        // 安全软件的透明代理、WinINet 缓存)喂了旧响应,客户端就会按"陈旧水位"
        // 决策 —— 实测踩到过:同一枚 exe 在会话 A 全绿、会话 B 里"注入不生效 +
        // 详情还是计划值",而探针显示"响应拿到了、服务端根本没收到这次请求"。
        if (ourApi) {
            // 反缓存头同样是"设了就必须真到线路"的头:附加失败 ⇒ 请求直接失败(这条
            // 路上出现过的实测事故见上:陈旧水位让客户端按旧响应做决策)。返回值不再丢。
            std::string noStoreFail;
            if (!httppolicy::applyNoStoreHeaders(msg, &noStoreFail)) {
                r.error = "反缓存请求头未能附加(" + noStoreFail + ");请求未发出";
                r.failStep = std::string(step) + "/no-store";
                CCGSLLogger::instance().warning("cloud: 反缓存头附加失败 " + noStoreFail
                                               + " —— 请求已中止");
                return r;
            }
        }
        const bool sendsBody = method == "POST" || method == "PUT" || method == "PATCH";
        if (sendsBody) {
            step = "content";
            if (contentType == "application/json; charset=utf-8") {
                msg.Content(winrt::Windows::Web::Http::HttpStringContent(
                    winrt::hstring(utf8ToWide(body)),
                    winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8,
                    utf8ToWide(contentType).c_str()));
            } else {
                winrt::Windows::Storage::Streams::Buffer buf(
                    static_cast<uint32_t>(body.size()));
                if (!body.empty()) {
                    memcpy(buf.data(), body.data(), body.size());
                }
                buf.Length(static_cast<uint32_t>(body.size()));
                winrt::Windows::Web::Http::HttpBufferContent content(buf);
                if (!contentType.empty()) {
                    // 二进制分片:Content-Type 走内容头(不要再往请求头塞一份,
                    // 否则线上会出两个 Content-Type)。
                    content.Headers().ContentType(
                        winrt::Windows::Web::Http::Headers::HttpMediaTypeHeaderValue(
                            utf8ToWide(contentType)));
                }
                for (const auto& h : contentHeaders) {
                    // 内容头集合**只认注册过的内容头**(见本文件 CloudProxyTransport 里
                    // 那张类型化属性表);自定义头放进来会附加失败 —— 老代码把返回值丢掉,
                    // 于是"放错集合"表现为"头静默消失"。这里失败 ⇒ 请求直接失败,并给出
                    // **哪个头放错了**这句可读诊断。
                    if (!content.Headers().TryAppendWithoutValidation(utf8ToWide(h.name),
                                                                     utf8ToWide(h.value))) {
                        r.error = "内容头 " + h.name
                            + " 未能附加(WinRT 内容头集合只接受注册过的内容头;"
                              "自定义头请放请求头集合 msg.Headers()。请求未发出)";
                        r.failStep = std::string(step) + "/content-append(" + h.name + ")";
                        CCGSLLogger::instance().warning(
                            "cloud: 内容头附加失败 name=" + h.name + " —— 请求已中止");
                        return r;
                    }
                }
                msg.Content(content);
            }
        }
        // 必须 ResponseHeadersRead:默认完成语义要等整个响应体,大包必超时
        // (见 core/CCGSLHttpDownload.h:168-174 的实测说明)。
        // ⚠ 标签按**语句**再拆(第 12 次构建,按裁决):原先只有一个 "send",而它覆盖
        // 两条都可能抛的语句 —— `SendRequestAsync` 本身 与 `cloudWaitFor`(后者内部走
        // wait_for/Status 轮询;而 E_ILLEGAL_DELEGATE_ASSIGNMENT 的语义"对已终结的异步
        // 操作赋完成委派"恰好只可能发生在等待/委派挂接那条路径上)。拆开后实测落点
        // 能区分 "send.call" 与 "send.wait"。
        step = "send.call";
        auto async = client.SendRequestAsync(
            msg, winrt::Windows::Web::Http::HttpCompletionOption::ResponseHeadersRead);
        step = "send.wait";
        const CloudWait w = cloudWaitFor(async, timeoutMs, cancel);
        if (w != CloudWait::Completed) {
            async.Cancel();
            // 三种未完成分开报(G-3 同源):WinRT 状态=Error(连不上/DNS/TLS 失败)
            // **不是**超时。老代码把 Failed 也写成"请求超时",用户按"等一等就好"
            // 理解,与事实相反(实测:服务端没起来时 ~2 秒就返回,却报"超时")。
            r.error = w == CloudWait::Failed
                ? "连接失败"
                : (w == CloudWait::Cancelled ? "用户取消" : "请求超时");
            // 诊断仪:非异常路径也留标签(这里的 HRESULT 拿不到,记 0)。
            r.failStep = std::string(step) + (w == CloudWait::Failed ? "/wait(failed)"
                                        : w == CloudWait::Cancelled ? "/wait(cancelled)"
                                                                    : "/wait(timeout)");
            return r;
        }
        step = "results";
        const auto response = async.GetResults();
        r.status = static_cast<int>(response.StatusCode());
        // ---- 响应头(第 6 次构建):**纯类型化取值** ----
        // ⚠ 本窗口最初那版用的是"白名单 + HasKey/Lookup";按裁决**已改成纯类型化**:
        //   `HttpResponseHeaderCollection` 实现 IMap<String,String> 是 WinMD 里的**附加接口**,
        //   投影是否暴露 HasKey/Lookup 只能靠推断 —— 本机没有 MSVC,不值得为一个可以
        //   "零推断"消除的编译风险赌一轮构建。现在只用 SDK 头**逐字列出**的类型化成员。
        //
        // ⚠⚠ 第 6 次构建的编译失败(**ABI 判读错误**,不是"投影未暴露")就发生在这里,
        //     教训按类型写死在下面每一条旁边 —— **返回种类必须逐个看 ABI 形参类型,不许照抄邻居**:
        //       · `get_ContentType`   : `IHttpMediaTypeHeaderValue**`      ⇒ **可空(类引用)**,可判布尔
        //       · `get_ContentLength` : `__FIReference_1_UINT64**`         ⇒ **可空(IReference)**,可判布尔 + `.Value()`
        //       · `get_RetryAfter`    : `IHttpDateOrDeltaHeaderValue**`    ⇒ **可空(类引用)**
        //       · `get_MediaType`     : `HSTRING*`                        ⇒ **直接值(hstring)**:缺失=**空串**,
        //                                                                   **不可判布尔、没有 `.Value()`**
        //       · `get_CharSet`       : `HSTRING*`                        ⇒ 同 MediaType(**上一版的错就在这里**:
        //                                                                   写成 `if (const auto cs = ct.CharSet())`
        //                                                                   + `cs.Value()` ⇒
        //                                                                   C2451(const hstring 当条件)+ C2039(hstring 无 Value))
        //     判据(ABI 原文与行号逐条列在 fix-errdispatch/abi-accessors.txt;机械闸门 = fix-errdispatch/abi-lint.py)。
        // 取值失败**不算请求失败**(它们只用于诊断与退避策略),故各自吞异常、留缺省。
        r.retryAfterSec = cloudRetryAfterSecOf(response); // 唯一实现(模板;Delta/Date 都认)
        if (r.retryAfterSec > 0) {
            // 记"秒数形式":Retry-After 头缺失/非法时 retryAfterSec=0 ⇒ 一条都不记
            // (与"响应没带这个头"同一语义,见 cloudRetryAfterSecOf 的注释)。
            r.headers.push_back({ "retry-after", std::to_string(r.retryAfterSec) });
        }
        try {
            const auto contentHeaders = response.Content().Headers(); // IHttpContentHeaderCollection
            // ContentType() 是**可空类引用**:头缺失 ⇒ nullptr ⇒ 这里的空判合法。
            if (const auto ct = contentHeaders.ContentType()) {
                // MediaType() 是**直接值(HSTRING)**:永不为 null,缺失时是空串 ⇒ 只能转 std::string 后用 empty() 判。
                std::string v = winrt::to_string(ct.MediaType());
                // **CharSet() 与 MediaType() 同型** —— 都是 `HSTRING* value`(直接值,缺失=空串):
                // 不许写 `if (cs)`、不许写 `.Value()`。上一版就是照抄了 ContentType()/ContentLength()
                // 的"可空"语义 ⇒ C2451 + C2039(构建机实测,见上面的注释块)。
                const std::string c = winrt::to_string(ct.CharSet());
                if (!c.empty()) {
                    v += "; charset=" + c;
                }
                if (!v.empty()) {
                    r.headers.push_back({ "content-type", v });
                }
            }
            if (const auto cl = contentHeaders.ContentLength()) {     // 可空(IReference<uint64_t>)
                r.headers.push_back({ "content-length", std::to_string(cl.Value()) });
            }
        } catch (...) {
        }
        step = "stream";
        auto streamAsync = response.Content().ReadAsInputStreamAsync();
        const CloudWait sw = cloudWaitFor(streamAsync, kStreamOpenTimeoutMs, cancel);
        if (sw != CloudWait::Completed) {
            streamAsync.Cancel();
            r.error = sw == CloudWait::Cancelled ? "用户取消" : "读取超时";
            r.failStep = std::string(step) + (sw == CloudWait::Cancelled ? "/wait(cancelled)"
                                                                        : "/wait(timeout)");
            return r;
        }
        step = "stream";
        const auto stream = streamAsync.GetResults();
        winrt::Windows::Storage::Streams::Buffer buffer(64 * 1024);
        winrt::Windows::Foundation::IAsyncOperationWithProgress<
            winrt::Windows::Storage::Streams::IBuffer, uint32_t> read{ nullptr };
        for (;;) {
            if (cancel != nullptr && cancel->load()) {
                if (read) {
                    read.Cancel();
                }
                r.error = "用户取消";
                r.failStep = "cancel/checkpoint";
                return r;
            }
            step = "read";
            read = stream.ReadAsync(buffer, buffer.Capacity(),
                                    winrt::Windows::Storage::Streams::InputStreamOptions::None);
            const CloudWait rw = cloudWaitFor(read, kReadTimeoutDefaultMs, cancel);
            if (rw != CloudWait::Completed) {
                read.Cancel();
                r.error = rw == CloudWait::Cancelled ? "用户取消" : "读取超时";
                r.failStep = std::string(step) + (rw == CloudWait::Cancelled ? "/wait(cancelled)"
                                                                            : "/wait(timeout)");
                return r;
            }
            step = "read";
            const auto chunk = read.GetResults();
            read = nullptr;
            if (chunk.Length() == 0) {
                break;
            }
            r.body.append(reinterpret_cast<const char*>(chunk.data()), chunk.Length());
            // JSON 响应不该超过 1 MiB:防御性上界,避免异常服务端把内存吃掉。
            if (r.body.size() > 4 * 1024 * 1024) {
                break;
            }
        }
        r.transportOk = true;
    } catch (const winrt::hresult_error& e) {
        // C++/WinRT 的 hresult_error **不是** std::exception 的派生类,
        // 漏了这一条 catch 就是进程 fail-fast 0xC0000409(F-232 实测)。
        r.error = winrt::to_string(e.message()); // 文案与改动前**逐字节一致**
        // 诊断仪:只加日志(step + HRESULT)。**不把 message 写进日志** —— WinRT 的错误
        // 文本可能回显 URL / 预签名参数(那是能力凭证);message 仍按原样进 r.error,
        // 与既有行为完全一致。
        r.failStep = step;
        r.failHr = static_cast<unsigned>(e.code());
        CCGSLLogger::instance().warning(std::string("cloud: http step=") + step + " hr=0x"
                                        + hresultHex(r.failHr));
    } catch (const std::exception& e) {
        r.error = e.what();
        r.failStep = step;
        CCGSLLogger::instance().warning(std::string("cloud: http step=") + step
                                        + " hr=none(std::exception)");
    } catch (...) {
        r.error = "未知异常";
        r.failStep = step;
        CCGSLLogger::instance().warning(std::string("cloud: http step=") + step
                                        + " hr=none(unknown)");
    }
    return r;
}

std::string cloudHttpErrorText(const CloudHttpReply& r)
{
    if (!r.transportOk) {
        return r.error.empty() ? std::string("network error") : r.error;
    }
    // 404 且是**已知路径** ⇒ 说"配置错误",不说"接口不存在"(SPEC §3.4,唯一实现
    // 在 CCGSLAuthClient.cpp,与账号层 apiRequest 共用同一句话)。
    if (r.status == 404 && !r.path.empty() && cloudIsKnownPath(r.path)) {
        return cloudNotFoundText(r.path, r.base);
    }
    std::string s = "HTTP " + std::to_string(r.status);
    if (!r.body.empty()) {
        try {
            const json j = json::parse(r.body);
            if (j.is_object() && j.contains("error") && j["error"].is_object()) {
                const std::string code = jget(j["error"], "code", std::string());
                const std::string msg = jget(j["error"], "message", std::string());
                if (!code.empty()) {
                    s += " [" + code + "]";
                }
                if (!msg.empty()) {
                    s += " " + msg;
                }
            }
        } catch (...) {
        }
    }
    return s;
}

CloudErrorInfo cloudParseError(const CloudHttpReply& reply)
{
    CloudErrorInfo info;
    info.status = reply.status;
    if (reply.body.empty()) {
        return info;
    }
    try {
        const json j = json::parse(reply.body);
        if (!j.is_object()) {
            return info;
        }
        const json* e = nullptr;
        if (j.contains("error") && j["error"].is_object()) {
            e = &j["error"];
        } else if (j.contains("code") || j.contains("freeBytes")) {
            e = &j; // 兼容"平铺在顶层"的形态
        }
        if (e == nullptr) {
            return info;
        }
        info.code = jget(*e, "code", std::string());
        info.message = jget(*e, "message", std::string());
        info.freeBytes = jget(*e, "freeBytes", 0LL);
        info.requiredBytes = jget(*e, "requiredBytes", 0LL);
        info.sizeBytes = jget(*e, "sizeBytes", 0LL);
        info.partBytes = jget(*e, "partBytes", 0LL);
        info.declaredBytes = jget(*e, "declaredBytes", 0LL);
        info.actualBytes = jget(*e, "actualBytes", 0LL);
        info.maxParts = jget(*e, "maxParts", 0);
        // ---- 第 6 次构建新增的键(**按键存在性容错**:未知键忽略、缺失键留 0)----
        // quota_exceeded 的用量四件套(服务端 service.go 的 checkQuotaProjected 一直在发;
        // 同窗口那条"其它未完成记录的预留也算进配额"的修法是在同一批键上扩 reservedByOthers
        // ⇒ 本客户端**只读它认识的键**,新键出现/旧键消失都不会让解析退化)。
        info.usedBytes = jget(*e, "usedBytes", 0LL);
        info.reservedBytes = jget(*e, "reservedBytes", 0LL);
        info.quotaBytes = jget(*e, "quotaBytes", 0LL);
        info.maxBackupBytes = jget(*e, "maxBackupBytes", 0LL);
        // remedy:服务端给的**机器可读修法**(part_too_large ⇒ "split_into_parts")。
        // 它只用来挑文案分支的措辞,不做任何"必须等于某个值"的断言(新取值不许让客户端失能)。
        info.remedy = jget(*e, "remedy", std::string());
        // ---- 第 12 次构建新增:part_size_conflict 的三件套(同样是"有则用、无则留 0")----
        // 服务端将改为**不再静默忽略** re-init 的 sizeBytes:已有上传字节且新声明不同时,
        // 要么 409 `part_size_conflict`(Details: {partIndex, declaredBytes, requestedBytes,
        // uploadedBytes}),要么 200 但明确体现"该卷被重置"。下面三个键就是 409 那句话里的数字。
        info.partIndex = jget(*e, "partIndex", 0);
        info.requestedBytes = jget(*e, "requestedBytes", 0LL);
        info.uploadedBytes = jget(*e, "uploadedBytes", 0LL);
        if (e->contains("parts") && (*e)["parts"].is_array()) {
            for (const auto& v : (*e)["parts"]) {
                if (v.is_number_integer()) {
                    info.unfinishedParts.push_back(v.get<int>());
                } else if (v.is_object() && v.contains("index")) {
                    const int idx = jget(v, "index", 0);
                    if (idx > 0) {
                        info.unfinishedParts.push_back(idx);
                    }
                }
            }
        }
    } catch (...) {
    }
    return info;
}

// ---------------------------------------------------------------- 错误分派(第 6 次构建)
//
// 三个纯函数 + 一个重试计划器。设计纪律(见 CCGSLCloudUploadDetail.h 的声明处注释):
//   · **以 code 为准**分派,Details 只用于增强文案;
//   · 未知/空 code ⇒ 兜底分支原样带出服务端 message(**这正是本次要纠正的回归**:
//     旧代码把 413 一律硬编码成英文 "quota exceeded (413)",把服务端原话全丢了);
//   · 服务端继续加 code/Details 键时,**这里不需要跟改**(兜底分支已经能承接)。

namespace {

// "第 N 卷" / "这份备份"(partIndex<=0 ⇒ 退化单卷 = 整份)。
std::string subjectText(int partIndex)
{
    return partIndex > 0 ? ("第 " + std::to_string(partIndex) + " 卷") : std::string("这份备份");
}

// 兜底:HTTP 状态 + [code] + 服务端原话 + 中性可行动作。**绝不吞服务端 message。**
std::string fallbackText(const CloudHttpReply& reply, const CloudErrorInfo& info,
                         const std::string& advice)
{
    std::string s = "HTTP " + std::to_string(info.status > 0 ? info.status : reply.status);
    if (!info.code.empty()) {
        s += " [" + info.code + "]";
    }
    if (!info.message.empty()) {
        s += " " + info.message;
    }
    if (!advice.empty()) {
        s += " " + advice;
    }
    return s;
}

// "服务端允许:最多 N 卷、单份上限 M 字节。"(两件都缺 ⇒ 空串:不许凭空造句)
std::string limitsSuffix(const CloudErrorInfo& info)
{
    std::string s;
    if (info.maxParts > 0) {
        s += "最多 " + std::to_string(info.maxParts) + " 卷";
    }
    if (info.maxBackupBytes > 0) {
        if (!s.empty()) {
            s += "、";
        }
        s += "单份上限 " + std::to_string(info.maxBackupBytes) + " 字节";
    }
    return s.empty() ? std::string() : ("服务端允许:" + s + "。");
}

} // namespace

std::string cloudTooLargeText(const CloudHttpReply& reply, int partIndex, long long declaredBytes)
{
    const CloudErrorInfo info = cloudParseError(reply);
    const std::string who = subjectText(partIndex);
    // 声明值优先用参数(调用点知道自己刚声明了多少);Details 里的 sizeBytes 兜底。
    const long long declared = declaredBytes > 0 ? declaredBytes : info.sizeBytes;
    const std::string sizeText =
        declared > 0 ? (" " + std::to_string(declared) + " 字节") : std::string();

    // ---- 分派(只看 code;Details 只用于补数字)----
    if (info.code == "part_too_large") {
        // 服务端两处都会发这个码:退化单卷的 POST /backups(Details 带
        // remedy/maxParts/maxBackupBytes)与显式分卷计划/parts/{i}/init(只有 sizeBytes/partBytes)。
        std::string s = "part_too_large: " + who + sizeText + "超过单卷上限 ";
        s += info.partBytes > 0 ? (std::to_string(info.partBytes) + " 字节") : std::string("(服务端未给出具体值)");
        s += ";这一卷/这一份需要缩小勾选范围或拆成多卷:请取消勾选「依赖库(libraries)/版本"
             "(versions)/核心 jar」,或改用「仅存档」模式后重试。";
        const std::string lim = limitsSuffix(info);
        if (!lim.empty()) {
            s += " " + lim;
        }
        return s;
    }
    if (info.code == "parts_too_many") {
        std::string s = "parts_too_many: 需要拆成更多分卷,超过服务端上限";
        if (info.maxParts > 0) {
            s += " " + std::to_string(info.maxParts) + " 卷";
        }
        s += ";请增大单卷大小(取消勾选「依赖库/版本/核心 jar」)后重试。";
        const std::string lim = limitsSuffix(info);
        if (!lim.empty()) {
            s += " " + lim;
        }
        return s;
    }
    if (info.code == "file_too_large") {
        // 服务端:整份超"单文件上限"(老服务端只有 maxFileBytes 时走这条)。
        return "file_too_large: " + who + sizeText
            + "超过服务端单文件上限;请缩小勾选范围或改用「仅存档」模式后重试。"
            + (info.message.empty() ? std::string() : (" 服务端说明:" + info.message));
    }
    if (info.code == "quota_exceeded") {
        std::string s = "quota_exceeded: 云端配额不足";
        if (info.requiredBytes > 0) {
            s += ",本次需要 " + std::to_string(info.requiredBytes) + " 字节";
        }
        if (info.usedBytes > 0) {
            s += ",已用 " + std::to_string(info.usedBytes) + " 字节";
        }
        if (info.reservedBytes > 0) {
            s += ",其它未完成上传已预留 " + std::to_string(info.reservedBytes) + " 字节";
        }
        if (info.quotaBytes > 0) {
            s += ",上限 " + std::to_string(info.quotaBytes) + " 字节";
        }
        s += ";请先删除旧备份或清理未完成的备份后重试。";
        return s;
    }
    if (info.code == "storage_quota_exceeded" || info.code == "storage_low_space") {
        // 服务端**存储后端**侧的空间不足(与"你的配额"是两回事,别混说)。
        std::string s = info.code + ": 服务端存储空间不足";
        if (info.freeBytes > 0 || info.requiredBytes > 0) {
            s += "(可用 " + std::to_string(info.freeBytes) + " 字节,需要 "
                + std::to_string(info.requiredBytes) + " 字节)";
        }
        s += ";已中止(请稍后重试或联系管理员)。";
        return s;
    }
    if (info.code == "part_bytes_unconfigured") {
        return "part_bytes_unconfigured: 服务端未配置单卷上限,拒绝在未知上限下接收数据;"
               "请联系服务端管理员(这是配置问题,不是你的备份太大)。"
            + (info.message.empty() ? std::string() : (" 服务端说明:" + info.message));
    }
    // ---- 兜底:code 未知(服务端新增码/新形态)⇒ 原样转述 + 中性建议 ----
    return fallbackText(reply, info,
                        "这一步没有写入任何数据;可稍后重试,或联系服务端管理员核对上限配置。");
}

std::string cloudConflictText(const CloudHttpReply& reply, int partIndex)
{
    const CloudErrorInfo info = cloudParseError(reply);
    const std::string who = subjectText(partIndex);
    const std::string scope = partIndex > 0 ? "该卷" : "整份";
    // 服务端的真实可行动作只有一条(已落地区间在后端不可覆盖):
    // DELETE 该备份后重新 init 整份重传。文案必须说清这一条。
    std::string out;
    const std::string deleteAdvice =
        "请在备份列表里对这份备份点「放弃并删除」,然后重新上传(云端已落的区间不可覆盖,"
        "继续重传同一个区间只会重复被拒)。";

    if (info.code == "part_size_conflict") {
        // 服务端 2a:已有上传字节 + 新声明不同 ⇒ 409 + Details{partIndex, declaredBytes,
        // requestedBytes, uploadedBytes}。**不可重试**(重发同一份 init 只会再被拒一次)。
        // ⚠ 走 out + 本函数末尾的**统一收尾**(不许在这里 return):状态码语义由那一段补 ——
        //   第 7 次构建的既有断言靠 `err.find("409")`,漏掉就会让新分支在真机上少一句可引述的状态码。
        out = cloudPartDeclChangedText(partIndex, reply, PartInitReceipt(), 0);
    } else if (info.code == "chunk_conflict") {
        out = "chunk_conflict: " + who + "的某个区间在云端**已用别的字节**落盘 —— "
               "同一区间不能覆盖(通常是因为本地内容在上次上传后变过,重打包后同一区间的字节不同)。"
            + deleteAdvice;
    } else if (info.code == "parts_incomplete") {
        std::string extra;
        for (const int i : info.unfinishedParts) {
            extra += (extra.empty() ? "第 " : "、第 ") + std::to_string(i);
        }
        if (!extra.empty()) {
            extra += " 卷";
        }
        out = "parts_incomplete: 还有分卷未完成" + (extra.empty() ? std::string() : (":" + extra))
            + ";请把这些分卷传完(或点「继续上传」)后再试整份完成。";
    } else if (info.code == "completed_size_mismatch") {
        out = "completed_size_mismatch: 声明的总量 " + std::to_string(info.declaredBytes)
            + " 字节与各分卷权威大小之和 " + std::to_string(info.actualBytes)
            + " 字节不一致;这是客户端账目问题,请更新客户端后重试(或联系管理员)。"
            + deleteAdvice;
    } else if (info.code == "incomplete") {
        // 单卷/分卷 complete 时"还差字节":可续传,不必删除。
        out = "incomplete: " + who + "还没传完"
            + (info.message.empty() ? std::string() : ("(" + info.message + ")"))
            + ";请继续上传后重试(本地分片元数据已保留,下次从服务端水位续传)。";
    } else if (info.code == "sha_mismatch" || info.code == "sha256_mismatch"
        || info.code == "storage_verify_failed") {
        out = info.code + ": " + scope + "校验与云端按实际收到字节算出的不一致"
            + (info.message.empty() ? std::string() : ("(服务端:" + info.message + ")"))
            + "。" + deleteAdvice;
    } else if (info.code == "chunk_out_of_order" || info.code == "gap") {
        out = info.code + ": 分片之间有缺口(水位必须保持连续前缀)"
            + (info.message.empty() ? std::string() : ("(" + info.message + ")"))
            + ";请从服务端 uploadedBytes 水位继续上传(点「继续上传」)。";
    } else if (info.code == "chunk_sha_mismatch") {
        out = "chunk_sha_mismatch: 某个分片的 sha256 与请求头声明不一致(客户端算错或传输被改);"
              "已中止本次上传,本地分片元数据保留,可重试。";
    } else if (info.code == "part_state" || info.code == "invalid_state"
               || info.code == "not_ready") {
        out = info.code + ": 云端状态机拒绝了这次操作"
            + (info.message.empty() ? std::string() : ("(" + info.message + ")"))
            + ";请刷新备份详情后重试;若这份备份已「就绪」说明它已经完成,不需要再传。";
    } else if (info.code == "session_lost" || info.code == "session_expired") {
        out = info.code + ": 上传会话已在服务端失效(服务重启或超时)"
            + (info.message.empty() ? std::string() : ("(" + info.message + ")"))
            + ";" + deleteAdvice;
    } else if (info.code == "quota_exceeded") {
        out = cloudTooLargeText(reply, partIndex, 0);
    } else {
        // ---- 兜底:code 未知 ⇒ 原样转述 + 中性建议(**不**凭 Details 猜语义)----
        out = fallbackText(reply, info,
                           "云端拒绝了这次完成;可稍后重试,或对该备份点「放弃并删除」后重新上传。");
    }
    // ⚠ 用户可见文案**必须保留 HTTP 状态语义**(第 7 次构建的回归教训):
    //   既有断言 `err.find("409")`(proxy/direct 两档的 `sha 不匹配的错误里带 409`)断的就是
    //   "用户与支持能在文案里直接引述服务端状态码"。**按 code 分派 ≠ 丢掉状态码** ——
    //   两句都要:code 说"是什么",状态码说"服务端怎么回的"。
    //   fallbackText() 那条分支自带 "HTTP <status>",这里不重复追加。
    if (info.status > 0
        && out.find("HTTP " + std::to_string(info.status)) == std::string::npos) {
        out += "(服务端 " + std::to_string(info.status) + ")";
    }
    return out;
}

std::string cloudPartDeclChangedText(int partIndex, const CloudHttpReply& reply,
                                     const PartInitReceipt& receipt, long long wantBytes)
{
    const CloudErrorInfo info = cloudParseError(reply);
    const int idx = partIndex > 0 ? partIndex : info.partIndex;
    const std::string who = subjectText(idx);
    // 本次重新打包出来的大小:调用点知道就直接用(409 时从 Details 的 requestedBytes 兜底)。
    const long long want =
        wantBytes > 0 ? wantBytes : (info.requestedBytes > 0 ? info.requestedBytes : 0);
    // 服务端已记下的**首次声明**大小(409 的 Details 里有;200 那条路服务端不给,只能留空)。
    const long long declared = info.declaredBytes;
    // 该卷在服务端已落地的字节数(409 从 Details 拿,200 那条路从回执拿)。
    const long long uploaded = info.uploadedBytes > 0 ? info.uploadedBytes : receipt.uploadedBytes;

    std::string s;
    if (!info.code.empty()) {
        // ---- 服务端形态 2a:409 part_size_conflict ----
        s = info.code + ": ";
    } else {
        // ---- 形态 2b 的**反面**:init 回了 200,但回执里没有任何"已重置"的证据 ⇒ 客户端自己停 ----
        s = "part_declared_size_changed: ";
    }
    s += who + "的声明大小与服务端已记下的不一致";
    if (declared > 0 || want > 0) {
        s += "(服务端 ";
        s += declared > 0 ? std::to_string(declared) : std::string("(未给出)");
        s += " 字节,本次重新打包 ";
        s += want > 0 ? std::to_string(want) : std::string("(未知)");
        s += " 字节";
        if (uploaded > 0) {
            s += ",该卷已上传 " + std::to_string(uploaded) + " 字节";
        }
        s += ")";
    }
    if (info.code.empty()) {
        // 把 200 那条路的**证据**写清楚 —— ⚠ 按**值**描述(第 16 次构建修 D6)。
        // 缺陷原文:这里逐字写着"服务端既没 echo sizeBytes、也没给重置标记(resetBytes/restarted
        // 都没有)",而真服务端在 `parts/{i}/init` 上**恒发** `restarted`/`resetBytes`
        // (未重启时是 false/0)⇒ 那句文案在真机上**与事实相反**(用户/支持照着它排查会被带偏)。
        // 现在只报"回执里这几个字段**的值**",不再声称某个键"没有"。
        s += ";本次 init 服务端回了 200,但回执**没有采纳**本次声明:";
        s += "restarted=";
        s += receipt.resetEvidence ? "true" : "false";
        s += "、uploadedBytes=" + std::to_string(receipt.uploadedBytes);
        if (receipt.sizeEchoPresent) {
            s += "、sizeBytes=" + std::to_string(receipt.sizeEchoBytes);
            if (receipt.sizeEchoBytes != want) {
                s += "(与本次声明不同)";
            }
        } else {
            s += "、回执里没有 sizeBytes";
        }
        if (receipt.sessionExisted) {
            s += "、sessionExisted=true";
        }
        s += "(即:服务端没有按本次声明重置这一卷)";
    } else {
        s += ";服务端拒绝改写已声明的长度";
    }
    s += " ⇒ 这一卷不能续传,本次**一个分片都没发**。";
    s += "这一卷的内容已变化,需要放弃该备份后重新上传:请在备份列表里对这份备份点「放弃并删除」,"
         "然后重新上传(云端已按旧声明校验,同一卷不能一边保留旧字节、一边改声明)。";
    // ⚠ HTTP 状态语义由**调用方**补:**409 那条路**由 cloudConflictText 的收尾统一追加
    //   "(服务端 409)"(它的判据只认 "HTTP <status>" ⇒ 这里若也写一次就会**重复**);
    //   "200 但没有任何重置证据"这条是**客户端自己**停下的,status=200 不是错误语义,不许当状态码报。
    return s;
}

std::string cloudRateLimitText(int retryAfterSec, int waitedMs, bool gaveUp)
{
    std::string s = "rate_limited: 服务端请求过于频繁(429)";
    if (retryAfterSec > 0) {
        s += ",服务端建议等待 " + std::to_string(retryAfterSec) + " 秒";
    }
    if (waitedMs > 0) {
        s += ";本客户端已等待 " + std::to_string(waitedMs / 1000) + " 秒后重试";
    }
    if (gaveUp) {
        if (retryAfterSec > kRetryAfterSleepCapSec) {
            s += ";这个等待时间过长(超过本客户端单次可等待的 "
                + std::to_string(kRetryAfterSleepCapSec)
                + " 秒上限),已停止自动重试 —— 请稍后手动重试(点「继续上传」)。";
        } else {
            s += ";重试后仍被限流,已停止自动重试 —— 请稍后再试(点「继续上传」)。";
        }
    } else {
        s += ";正在等待后重试。";
    }
    return s;
}

CloudRetryPlan cloudPlanRetryWait(int attemptIndex, int retryAfterSec, unsigned jitterSeed)
{
    CloudRetryPlan plan;
    if (retryAfterSec > 0) {
        if (retryAfterSec > kRetryAfterSleepCapSec) {
            // 不许睡(可能是"每日额度重置"的小时数)⇒ 交给用户文案,不在这里挂住界面。
            plan.giveUp = true;
            plan.waitMs = 0;
            return plan;
        }
        plan.waitMs = retryAfterSec * 1000; // 服务端说的是权威值:不叠加抖动
        return plan;
    }
    // 没给 Retry-After(老服务端/中间层把 429 归一了)⇒ 指数退避 + 抖动。
    int base = kRetryBackoffBaseMs;
    for (int i = 0; i < attemptIndex && base < kRetryBackoffMaxMs; ++i) {
        base *= 2;
    }
    if (base > kRetryBackoffMaxMs) {
        base = kRetryBackoffMaxMs;
    }
    const unsigned span = static_cast<unsigned>(base) * static_cast<unsigned>(kRetryJitterPercent) / 100u;
    const unsigned jitter = span > 0 ? (jitterSeed % (span + 1u)) : 0u;
    plan.waitMs = base + static_cast<int>(jitter);
    return plan;
}

bool cloudSleepInterruptible(int ms, const std::atomic<bool>* cancel)
{
    // 100ms 步进:退避期间照旧响应取消(与旧实现同一粒度,只是不再固定 2s)。
    const int steps = ms <= 0 ? 0 : (ms + 99) / 100;
    for (int i = 0; i < steps; ++i) {
        if (cancel != nullptr && cancel->load()) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return !(cancel != nullptr && cancel->load());
}

// ---------------------------------------------------------------- 传输层

namespace {

// 一次分片传输的结果。retryable=false 表示"重试没有意义"(认证/配额/取消)。
struct SliceOutcome {
    bool ok = false;
    bool retryable = true;
    bool cancelled = false;
    bool quotaExceeded = false;
    bool unauthorized = false;
    // ---- 第 6 次构建:错误**分类**(由传输层按服务端 code 判,重试循环只按分类分派)----
    // rateLimited:429 ⇒ **可重试**,但必须按 retryAfterSec / 指数退避等待后再发;
    // chunkConflict:409 chunk_conflict ⇒ **不可自动恢复**(同一区间不能覆盖)⇒ 立刻停下,
    //   把"先删除该备份再重新上传"这条唯一可行动作交给用户(旧实现把它当可重试的
    //   同区间重传 ⇒ 2s×3 次全撞同一个 409,用户只能反复撞墙 = 活锁)。
    bool rateLimited = false;
    bool chunkConflict = false;
    int retryAfterSec = 0;   // 仅 rateLimited 时有意义(0 = 服务端没给这个头)
    std::string code;        // 服务端的 error.code(分派依据;空 = 响应体不是那套 JSON)
    std::string error;
};

// 传输层接口:上层只按服务端给的 mode 分派,两条流程不搅在一起。
class CloudUploadTransport
{
public:
    virtual ~CloudUploadTransport() = default;
    virtual const char* mode() const = 0;
    // 传第 sliceNo 片(从 **1** 起)。first/len 是它在整包里的位置。
    // partIndex == 0 ⇒ 旧的整份端点(退化单卷);>0 ⇒ /parts/{index}/... (SPEC §16.4)
    virtual SliceOutcome uploadSlice(const std::string& baseUrl, const std::string& token,
                                    const std::string& id, int partIndex, int sliceNo,
                                    long long first, long long len, long long total,
                                    const std::string& bytes,
                                    const std::atomic<bool>* cancel) = 0;
};

// proxy:PUT /api/v1/backups/{id}/content(服务端转存;本地 localdisk 联调也走它)。
class CloudProxyTransport : public CloudUploadTransport
{
public:
    const char* mode() const override { return "proxy"; }

    SliceOutcome uploadSlice(const std::string& baseUrl, const std::string& token,
                             const std::string& id, int partIndex, int /*sliceNo*/, long long first,
                             long long len, long long total, const std::string& bytes,
                             const std::atomic<bool>* cancel) override
    {
        SliceOutcome out;
        const std::string chunkSha = sha256HexOfBytes(bytes.data(), bytes.size());
        if (chunkSha.empty()) {
            out.error = "sha256 of chunk failed";
            out.retryable = false;
            return out;
        }
        std::vector<CloudHeader> headers = authHeaders(token);
        // ⚠ **X-Chunk-Sha256 必须走【请求头】集合**(修 1.0.0.334 真机验收里 100% 的
        //   上传失败:每个分片 PUT 都被真服务端 400 missing_chunk_sha 拒掉)。
        //   判据(构建机 SDK 10.0.26100.0 的 winrt\Windows.Web.Http.Headers.h):
        //   · `IHttpContentHeaderCollection` 的类型化属性表 = 内容头**全集**:
        //     ContentDisposition / ContentEncoding / ContentLanguage / ContentLength /
        //     ContentLocation / ContentMD5 / **ContentRange** / ContentType / Expires /
        //     LastModified。`X-Chunk-Sha256` **不在其中** ⇒ 附加进内容头集合会失败
        //     (返回值 false),返回值被吞掉就成了"头静默消失、请求照发"。
        //   · `IHttpRequestHeaderCollection` 的类型化表(Accept…UserAgent)之外的
        //     名字就是**自定义请求头**,能附加、也能上线路 —— 同仓实证:`Range`(同样
        //     不在那张类型化表里)走 msg.Headers() 确实到了服务端(下载续传用例一直在
        //     断言 206 与 stub 收到的 range);构建机探针亦实测
        //     `msg.Headers().TryAppendWithoutValidation('X-Chunk-Sha256')` → true 且
        //     ContainsKey → true(H10-winrt-content-header-test.txt)。
        //   服务端契约(SPEC-API.md:PUT …/content 要 Content-Range + X-Chunk-Sha256,
        //   缺头即 400 missing_chunk_sha)是**不许放宽**的 ⇒ 只能把客户端放对。
        headers.push_back({ "X-Chunk-Sha256", chunkSha });
        std::vector<CloudHeader> contentHeaders;
        // Content-Range 反过来:**它是注册过的内容头**(类型化属性 ContentRange)⇒ 留在
        // 内容头集合。实测:把它放进请求头集合,服务端收到的是空值(⇒ 400 bad_range)。
        contentHeaders.push_back({ "Content-Range", "bytes " + std::to_string(first) + "-"
                                                       + std::to_string(first + len - 1) + "/"
                                                       + std::to_string(total) });
        const std::string path = partIndex > 0
            ? ("/backups/" + id + "/parts/" + std::to_string(partIndex) + "/content")
            : ("/backups/" + id + "/content");
        const CloudHttpReply p = cloudHttpSend("PUT", apiUrl(baseUrl, path), headers, bytes,
                                              "application/octet-stream", kChunkSendTimeoutMs,
                                              cancel, contentHeaders,
                                              CloudRequestOwner::OwnApi,
                                              EndpointBase::Transfer); // T1:PUT …/content
        if (!p.transportOk) {
            out.error = p.error;
            out.cancelled = p.error == "用户取消";
            out.retryable = !out.cancelled;
            return out;
        }
        if (p.status == 200 || p.status == 201 || p.status == 204) {
            out.ok = true;
            return out;
        }
        // ---- 非 2xx:**按服务端 code 分类**(不再各条分支硬编码英文串)----
        // 旧实现:401/403 用 cloudHttpErrorText,413 一律 quotaExceeded、由上层硬编码
        // "quota exceeded (413)"(英文且语义错:退化单卷超单卷上限时服务端发的是
        // part_too_large,Details 里带 remedy:"split_into_parts" ⇒ 那句话把可行动信息全丢了),
        // 429 落到"默认可重试 + 固定 2s"⇒ 在 30/min 的降级桶下三次全撞墙。
        const CloudErrorInfo info = cloudParseError(p);
        out.code = info.code;
        out.retryAfterSec = p.retryAfterSec;
        if (p.status == 401 || p.status == 403) {
            out.unauthorized = true;
            out.retryable = false;
            out.error = cloudHttpErrorText(p);
        } else if (p.status == 413) {
            // 413 有**多种**语义(part_too_large / quota_exceeded / chunk_too_large /
            // storage_quota_exceeded …):文案与是否可重试都由 cloudTooLargeText 按 code 说。
            out.quotaExceeded = true; // 保留既有字段名(上层控制流用它"立刻失败不重试")
            out.retryable = false;
            out.error = cloudTooLargeText(p, partIndex, len);
        } else if (p.status == 429) {
            out.rateLimited = true;
            out.retryable = true; // 限流**可**重试,但必须等(见 cloudPlanRetryWait)
            out.error = cloudRateLimitText(p.retryAfterSec, 0, false);
        } else if (p.status == 409 && info.code == "chunk_conflict") {
            out.chunkConflict = true;
            out.retryable = false;
            out.error = cloudConflictText(p, partIndex);
        } else {
            out.error = cloudHttpErrorText(p);
        }
        return out;
    }
};

// direct:每片**临用临取**一次性预签名地址再 PUT(绝不复用旧地址重试)。
class CloudDirectTransport : public CloudUploadTransport
{
public:
    const char* mode() const override { return "direct"; }

    // ⚠ 形参名:第 6 次构建把 `len` **从注释里拿回来**(下面 413 分支要把它作为
    //    "本次声明的字节数"传给 cloudTooLargeText)。原先是 `long long /*len*/` ——
    //    若在函数体里引用一个被注释掉的形参名就是 C2065(undeclared identifier),
    //    本机没有 MSVC,所以这类错误只能靠人工逐行复核 + param-lint 兜底(见
    //    fix-errdispatch/param-lint.txt)。first/total 仍未用,保持注释形态。
    SliceOutcome uploadSlice(const std::string& baseUrl, const std::string& token,
                             const std::string& id, int partIndex, int sliceNo, long long /*first*/,
                             long long len, long long /*total*/, const std::string& bytes,
                             const std::atomic<bool>* cancel) override
    {
        SliceOutcome out;
        // 1) 取该片的预签名地址(带我们的 Bearer;地址本身不写日志)。
        //
        // 直传能力由服务端 mode 决定；预签名地址不写入日志。
        json body;
        body["sliceNo"] = sliceNo;
        const std::string pfx = partIndex > 0
            ? ("/backups/" + id + "/parts/" + std::to_string(partIndex))
            : ("/backups/" + id);
        const CloudHttpReply u = cloudHttpSend(
            "POST", apiUrl(baseUrl, pfx + "/slice/" + std::to_string(sliceNo) + "/url"),
            jsonHeaders(token), body.dump(), "application/json; charset=utf-8",
            kJsonRequestTimeoutMs, cancel);
        if (!u.transportOk) {
            out.error = u.error;
            out.cancelled = u.error == "用户取消";
            out.retryable = !out.cancelled;
            return out;
        }
        if (u.status != 200) {
            // 与 proxy 通道同一套分类(限流可重试但必须等;413 按 code 说)。
            const CloudErrorInfo info = cloudParseError(u);
            out.code = info.code;
            out.retryAfterSec = u.retryAfterSec;
            if (u.status == 401 || u.status == 403) {
                out.unauthorized = true;
                out.retryable = false;
                out.error = cloudHttpErrorText(u);
            } else if (u.status == 413) {
                out.quotaExceeded = true;
                out.retryable = false;
                out.error = cloudTooLargeText(u, partIndex, len);
            } else if (u.status == 429) {
                out.rateLimited = true;
                out.retryable = true;
                out.error = cloudRateLimitText(u.retryAfterSec, 0, false);
            } else {
                out.error = cloudHttpErrorText(u);
            }
            return out;
        }
        const std::string url =
            jget(parseJsonOrEmpty(u.body), "url", std::string());
        if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
            out.error = "slice url missing";
            out.retryable = false;
            return out;
        }
        // 2) PUT 到预签名地址:**只带 Content-Type**,不带 Authorization/Platform;
        //    HTTP 200 即成功(响应体为空,不做任何解析)。
        // ⚠ 第三方签名 URL:显式声明归属(不是"看着像不像自家基址"),保证"只带
        //    Content-Type"(不多带 Cache-Control/Pragma/_ts,也不改写 URL)。
        const CloudHttpReply p = cloudHttpSend("PUT", url, std::vector<CloudHeader>(), bytes,
                                              "application/octet-stream", kChunkSendTimeoutMs,
                                              cancel, std::vector<CloudHeader>(),
                                              CloudRequestOwner::ThirdParty);
        if (!p.transportOk) {
            out.error = p.error;
            out.cancelled = p.error == "用户取消";
            out.retryable = !out.cancelled;
            return out;
        }
        if (p.status != 200 && p.status != 201 && p.status != 204) {
            // 地址可能已过期/被绑定:重试会**重新取地址**(不复用旧 URL)。
            // 429/503(平台侧限流/暂时不可用)是可重试类,退避策略由上层统一执行。
            out.retryAfterSec = p.retryAfterSec;
            if (p.status == 429 || p.status == 503) {
                out.rateLimited = p.status == 429;
            }
            out.error = "presigned put HTTP " + std::to_string(p.status);
            return out;
        }
        // 3) (可选)上报该片已完成 —— 失败不影响"这片已传成功"的事实。
        // ⚠ 与上面 1) 同一条不可达说明:该路由在服务端未注册(123pan 方案已移除),
        //   生产上永远走不到;自测 stub 仍提供它(direct 档断言依赖 done 上报计数)。保留 + 注明。
        json done;
        done["sliceNo"] = sliceNo;
        (void)cloudHttpSend("POST",
                            apiUrl(baseUrl, pfx + "/slice/" + std::to_string(sliceNo) + "/done"),
                            jsonHeaders(token), done.dump(), "application/json; charset=utf-8",
                            kJsonRequestTimeoutMs, nullptr);
        out.ok = true;
        return out;
    }
};

std::vector<int> jsonIntArray(const json& j, const char* key)
{
    std::vector<int> out;
    if (j.is_object() && j.contains(key) && j[key].is_array()) {
        for (const auto& v : j[key]) {
            if (v.is_number_integer()) {
                const int n = v.get<int>();
                if (n > 0) {
                    out.push_back(n);
                }
            }
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// 找一条可续传的分片元数据:路径 + 大小 + 整包 sha256 三者都一致才算同一次上传
// (换了内容就没法续了 —— 服务端已收的前缀字节对不上)。
std::string findResumableUploadId(const std::string& zipPath, long long size,
                                 const std::string& sha256)
{
    for (const auto& id : cloudListUploadMetaIds()) {
        json meta;
        if (!cloudReadUploadMeta(id, meta)) {
            continue;
        }
        if (jget(meta, "path", std::string()) != zipPath) {
            continue;
        }
        if (jget(meta, "sizeBytes", 0LL) != size) {
            continue;
        }
        if (jget(meta, "sha256", std::string()) != sha256) {
            continue;
        }
        return id;
    }
    return std::string();
}

} // namespace

// ---------------------------------------------------------------- 上传编排

UploadResult uploadBackupFileWithDigests(const std::string& zipPath,
                                        const std::string& serverName,
                                        const std::string& displayName,
                                        const std::string& sha256, const std::string& md5,
                                        CloudProgress progress, const std::atomic<bool>* cancel)
{
    UploadResult res;
    try {
        const auto cancelled = [cancel]() { return cancel != nullptr && cancel->load(); };

        const std::string baseUrl = resolvedBaseUrl();
        // 两个基址(SPEC §17):**只有上传/下载的字节路径**走 transfer 域;
        // 元数据(GET /backups/{id} 的水位读取)与账号动作留在 account 域。
        const std::string transferBaseUrl = resolvedTransferBaseUrl();
        const std::string token = resolvedToken();
        if (baseUrl.empty() || transferBaseUrl.empty()) {
            res.error = "cloud base url not configured";
            return res;
        }
        if (token.empty()) {
            res.error = "not logged in";
            return res;
        }
        const long long size = fileSize(zipPath);
        if (size <= 0) {
            res.error = "backup file missing or empty";
            return res;
        }
        std::string sha = sha256;
        std::string md5Hex = md5;
        if (sha.empty() || md5Hex.empty()) {
            notify(progress, "hash", 0, "digests");
            const FileDigests d = fileSha256AndMd5(zipPath); // 一趟同时算两个
            if (sha.empty()) {
                sha = d.sha256;
            }
            if (md5Hex.empty()) {
                md5Hex = d.md5;
            }
            if (sha.empty()) {
                res.error = "sha256 failed";
                return res;
            }
        }

        std::string id = findResumableUploadId(zipPath, size, sha);
        std::string mode = "proxy";
        long long sliceSize = kDefaultChunkBytes;
        long long uploaded = 0;
        std::vector<int> doneSlices;

        if (!id.empty()) {
            // 续传:服务端的 uploadedBytes / uploadedSlices 是唯一权威
            // (本地 meta 只用来认领同一个 id)。
            const CloudHttpReply g = cloudHttpSend("GET", apiUrl(baseUrl, "/backups/" + id),
                                                   // 续传水位是**元数据** ⇒ 基址 A(account)
                                                   // (SPEC §17 归属表 #7:roleMeta 归 A)
                                                   jsonHeaders(token), std::string(),
                                                   std::string(), kJsonRequestTimeoutMs, cancel);
            if (g.transportOk && g.status == 200) {
                const json j = parseJsonOrEmpty(g.body);
                mode = jget(j, "mode", std::string("proxy"));
                uploaded = jget(j, "uploadedBytes", 0LL);
                if (!resolveSliceBytes(jget(j, "sliceSize", jget(j, "chunkSize", kDefaultChunkBytes)),
                                       sliceSize, res.error)) {
                    res.uploadedBytes = uploaded;
                    return res;
                }
                doneSlices = jsonIntArray(j, "uploadedSlices");
                if (uploaded < 0 || uploaded > size) {
                    uploaded = 0;
                    doneSlices.clear();
                }
                res.id = id;
                CCGSLLogger::instance().info(
                    "cloud upload resume id=" + cloudShortId(id) + " mode=" + mode + " offset="
                    + std::to_string(uploaded) + "/" + std::to_string(size) + " slices="
                    + std::to_string(doneSlices.size()));
            } else {
                // 记录已不在(过期/被删):丢掉本地元数据,重新初始化。
                cloudRemoveUploadMeta(id);
                id.clear();
            }
        }

        if (id.empty()) {
            json init;
            init["server"] = serverName;
            init["name"] = displayName;
            init["sizeBytes"] = size;
            init["sha256"] = sha;
            init["md5"] = md5Hex; // 123pan file/create 的 etag = 文件 MD5
            const CloudHttpReply p = cloudHttpSend("POST", apiUrl(transferBaseUrl, "/backups"),
                                                   // T2:初始化上传会在平台侧建对象 ⇒ 基址 T
                                                   // (SPEC §17 归属表 #10:roleUpload)
                                                   jsonHeaders(token), init.dump(),
                                                   "application/json; charset=utf-8",
                                                   kJsonRequestTimeoutMs, cancel, {},
                                                   CloudRequestOwner::OwnApi,
                                                   EndpointBase::Transfer);
            if (!p.transportOk) {
                res.error = "init failed: " + cloudHttpErrorText(p);
                return res;
            }
            if (p.status == 413) {
                // 413 在退化单卷 init 上承载**两种**语义(服务端 internal/cloudsave/parts.go
                // 的 normalizeParts):`part_too_large`(sizeBytes > partBytes 时**直接 413**,
                // Details 带 remedy:"split_into_parts"/maxParts/maxBackupBytes)与
                // `quota_exceeded`。旧实现两处都硬编码英文 "quota exceeded (413)":
                // 语义错(明明是分卷超限却说是配额)、语言错、且**比服务端改造前更差**
                // (以前拒在 complete,由 cloudHttpErrorText 转述服务端原话)。
                // 现在统一走 cloudTooLargeText():按 code 分派 + 用 Details 里的数字。
                res.error = cloudTooLargeText(p, 0, size);
                return res;
            }
            if (p.status != 200 && p.status != 201) {
                res.error = cloudHttpErrorText(p);
                return res;
            }
            const json j = parseJsonOrEmpty(p.body);
            id = jget(j, "id", std::string());
            if (!cloudSafeId(id)) {
                res.error = "server returned invalid id";
                return res;
            }
            mode = jget(j, "mode", std::string("proxy"));
            uploaded = jget(j, "uploadedBytes", 0LL);
            if (!resolveSliceBytes(jget(j, "sliceSize", jget(j, "chunkSize", kDefaultChunkBytes)),
                                   sliceSize, res.error)) {
                return res;
            }
            doneSlices = jsonIntArray(j, "uploadedSlices");
            if (uploaded < 0 || uploaded > size) {
                uploaded = 0;
                doneSlices.clear();
            }
            res.id = id;
            json meta;
            // **v2 meta 只服务 N==1 的旧路径**(SPEC §16.6:R3 逐字节兼容):
            // 多分卷的续传元数据是 v3,唯一写点在 CCGSLCloudParts.cpp 的
            // cloudWritePartsMeta(裁决:全局只有一个 v3 写点)。
            meta["version"] = 2;
            meta["id"] = id;
            meta["path"] = zipPath;
            meta["server"] = serverName;
            meta["name"] = displayName;
            meta["sizeBytes"] = size;
            meta["sha256"] = sha;
            meta["md5"] = md5Hex;
            meta["mode"] = mode;
            meta["sliceSize"] = sliceSize;
            meta["uploadedBytes"] = uploaded;
            meta["doneSlices"] = doneSlices;
            cloudWriteUploadMeta(id, meta);
        }

        // 分片表:片号从 1 起;第 n 片 = [ (n-1)*sliceSize, min(n*sliceSize,total) )。
        const int sliceCount = static_cast<int>((size + sliceSize - 1) / sliceSize);
        // 本地 meta 记的已完成片与服务端返回的取并集。**用字节偏移反推的片**
        // 只在 proxy 模式用(direct 模式服务端以片号记账)。
        {
            json meta;
            if (cloudReadUploadMeta(id, meta) && meta.contains("doneSlices")
                && meta["doneSlices"].is_array()) {
                for (const int n : jsonIntArray(meta, "doneSlices")) {
                    doneSlices.push_back(n);
                }
                std::sort(doneSlices.begin(), doneSlices.end());
                doneSlices.erase(std::unique(doneSlices.begin(), doneSlices.end()),
                                 doneSlices.end());
            }
        }
        if (mode != "direct") {
            // proxy 用字节偏移续传:把"已收字节数"折成"已完成片"。
            // ⚠ 第 16 次构建(纪律 43):这段折算是**旧路径早就有的不变量**,现在抽成
            // 唯一实现 `cloudSlicesFromWatermark`(定义在 CCGSLCloudUploadDetail.h),
            // 与多分卷路径(uploadOnePart)**共用同一个来源** —— 多分卷路径以前只认
            // 服务端从不发的 `uploadedSlices`,于是"新路径漏抄旧路径"⇒ 被中断的分卷
            // 整卷重传。以后新增路径只要需要"已完成片",都必须走这一个函数。
            doneSlices = cloudSlicesFromWatermark(uploaded, sliceSize, sliceCount);
        }

        CloudProxyTransport proxyTransport;
        CloudDirectTransport directTransport;
        CloudUploadTransport& transport = (mode == "direct")
            ? static_cast<CloudUploadTransport&>(directTransport)
            : static_cast<CloudUploadTransport&>(proxyTransport);

        const auto reportProgress = [&](long long done, const std::string& phase) {
            const int percent = size > 0 ? static_cast<int>(done * 100 / size) : 0;
            notify(progress, phase, percent,
                   "bytes=" + std::to_string(done) + "/" + std::to_string(size));
        };
        reportProgress(uploaded, "upload");

        long long doneBytes = uploaded;
        for (int sliceNo = 1; sliceNo <= sliceCount; ++sliceNo) {
            const long long first = static_cast<long long>(sliceNo - 1) * sliceSize;
            const long long len = std::min(sliceSize, size - first);
            const bool already =
                std::find(doneSlices.begin(), doneSlices.end(), sliceNo) != doneSlices.end();
            if (already) {
                doneBytes = std::max(doneBytes, first + len);
                continue;
            }
            if (cancelled()) {
                res.error = "用户取消";
                res.uploadedBytes = doneBytes;
                return res;
            }
            std::string chunk;
            if (!cloudReadFileRange(zipPath, first, len, chunk)) {
                res.error = "read backup slice failed";
                res.uploadedBytes = doneBytes;
                return res;
            }

            bool sliceOk = false;
            std::string lastError;
            int waitedTotalMs = 0; // 这一片累计等过多少毫秒(进用户可见文案)
            for (int attempt = 0; attempt < kChunkRetries && !sliceOk; ++attempt) {
                if (cancelled()) {
                    res.error = "用户取消";
                    res.uploadedBytes = doneBytes;
                    return res;
                }
                const SliceOutcome outcome = transport.uploadSlice(transferBaseUrl, token, id, 0,
                                                                  sliceNo,
                                                                  first, len, size, chunk, cancel);
                if (outcome.ok) {
                    sliceOk = true;
                    break;
                }
                lastError = outcome.error;
                if (outcome.cancelled) {
                    res.error = "用户取消";
                    res.uploadedBytes = doneBytes;
                    return res;
                }
                if (outcome.unauthorized) {
                    res.error = lastError;
                    res.uploadedBytes = doneBytes;
                    return res;
                }
                if (outcome.quotaExceeded) {
                    // 413:文案由传输层按服务端 code 分派(part_too_large ≠ quota_exceeded),
                    // 这里**不再**硬编码 "quota exceeded (413)"(旧实现的那句把语义说反了)。
                    res.error = lastError.empty() ? std::string("HTTP 413") : lastError;
                    res.uploadedBytes = doneBytes;
                    return res;
                }
                if (outcome.chunkConflict) {
                    // 409 chunk_conflict:**不可自动恢复** —— 云端已落的区间不可覆盖,
                    // 同一区间重传同样的字节会被同样拒掉(旧实现当可重试 ⇒ 2s×3 全撞同一堵墙)。
                    // 唯一可行动作在 lastError 里(先删除该备份再重新上传),立刻交给用户。
                    res.error = lastError;
                    res.uploadedBytes = doneBytes;
                    return res;
                }
                if (!outcome.retryable) {
                    break;
                }
                // ---- 退避(指数 + 抖动;429 且服务端给了 Retry-After 时以服务端为准)----
                {
                    const CloudRetryPlan plan =
                        cloudPlanRetryWait(attempt, outcome.retryAfterSec,
                                           retryJitterSeed(attempt, sliceNo));
                    if (plan.giveUp) {
                        lastError = cloudRateLimitText(outcome.retryAfterSec, waitedTotalMs, true);
                        break;
                    }
                    if (attempt + 1 < kChunkRetries && plan.waitMs > 0) {
                        // 用户可见:让任务中心那行进度说出"在等服务端"以及等多少秒。
                        notify(progress, "retry", size > 0 ? static_cast<int>(doneBytes * 100 / size) : 0,
                               "bytes=" + std::to_string(doneBytes) + "/" + std::to_string(size)
                                   + " retryAfterSec=" + std::to_string(plan.waitMs / 1000));
                        if (!cloudSleepInterruptible(plan.waitMs, cancel)) {
                            res.error = "用户取消";
                            res.uploadedBytes = doneBytes;
                            return res;
                        }
                        waitedTotalMs += plan.waitMs;
                    }
                }
            }
            if (!sliceOk) {
                res.error = "slice " + std::to_string(sliceNo) + " upload failed: " + lastError;
                res.uploadedBytes = doneBytes;
                // 失败保留分片元数据:下次从服务端 uploadedSlices/uploadedBytes 续传。
                json meta;
                if (cloudReadUploadMeta(id, meta)) {
                    meta["uploadedBytes"] = doneBytes;
                    meta["doneSlices"] = doneSlices;
                    meta["mode"] = mode;
                    meta["sliceSize"] = sliceSize;
                    cloudWriteUploadMeta(id, meta);
                }
                return res;
            }
            doneSlices.push_back(sliceNo);
            std::sort(doneSlices.begin(), doneSlices.end());
            doneBytes = std::max(doneBytes, first + len);
            CCGSLLogger::instance().info("cloud upload slice no=" + std::to_string(sliceNo)
                                        + " mode=" + mode + " bytes=" + std::to_string(len));
            {
                json meta;
                if (cloudReadUploadMeta(id, meta)) {
                    meta["uploadedBytes"] = doneBytes;
                    meta["doneSlices"] = doneSlices;
                    meta["mode"] = mode;
                    meta["sliceSize"] = sliceSize;
                    cloudWriteUploadMeta(id, meta);
                }
            }
            reportProgress(doneBytes, "upload");
        }

        if (cancelled()) {
            res.error = "用户取消";
            res.uploadedBytes = doneBytes;
            return res;
        }

        json completeBody;
        completeBody["sha256"] = sha;
        completeBody["md5"] = md5Hex;
        const CloudHttpReply c = cloudHttpSend(
            "POST", apiUrl(transferBaseUrl, "/backups/" + id + "/complete"),
            // T3:整份完成属于上传字节路径(SPEC §17 归属表 #12:roleUpload)
            jsonHeaders(token),
            completeBody.dump(), "application/json; charset=utf-8", kJsonRequestTimeoutMs,
            cancel, {}, CloudRequestOwner::OwnApi, EndpointBase::Transfer);
        if (!c.transportOk) {
            res.error = "complete failed: " + c.error;
            res.uploadedBytes = doneBytes;
            return res; // meta 保留
        }
        if (c.status == 409) {
            // 服务端 409 家族有多种(sha_mismatch / parts_incomplete / completed_size_mismatch /
            // incomplete / part_state / session_lost / chunk_conflict …)。旧实现一律写成
            // "sha256 mismatch (server 409)" ⇒ 把一个"还有分卷没传完"说成"整包 sha 不符",
            // 用户按完全错误的方向排查。现在按 code 分派(未知 code 也原样带出服务端 message)。
            // **不删**本地分片元数据(负数对照断言的就是这一条:保留分片供续传)。
            res.error = cloudConflictText(c, 0);
            res.uploadedBytes = doneBytes;
            return res;
        }
        if (c.status != 200) {
            res.error = cloudHttpErrorText(c);
            res.uploadedBytes = doneBytes;
            return res;
        }
        const json cj = parseJsonOrEmpty(c.body);
        if (cj.is_object() && cj.contains("ok") && cj["ok"].is_boolean() && !cj["ok"].get<bool>()) {
            res.error = "server reported complete failed";
            res.uploadedBytes = doneBytes;
            return res;
        }

        cloudRemoveUploadMeta(id);
        res.ok = true;
        res.uploadedBytes = doneBytes;
        notify(progress, "done", 100, "bytes=" + std::to_string(size) + "/" + std::to_string(size));
        CCGSLLogger::instance().info("cloud upload ok id=" + cloudShortId(id) + " mode=" + mode
                                     + " bytes=" + std::to_string(size));
    } catch (const winrt::hresult_error& e) {
        res.error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        res.error = e.what();
    } catch (...) {
        res.error = "未知异常";
    }
    return res;
}

namespace {

// 服务端 detail/POST 里的每一卷视图(SPEC §16.5.1/§16.5.7)。
struct RemotePartView {
    int index = 0;
    std::string remoteName;
    std::string state;
    long long sizeBytes = 0;
    long long uploadedBytes = 0;
    std::vector<int> uploadedSlices;
};

std::vector<RemotePartView> parseRemoteParts(const json& j)
{
    std::vector<RemotePartView> out;
    if (!j.is_object() || !j.contains("parts") || !j["parts"].is_array()) {
        return out;
    }
    for (const auto& v : j["parts"]) {
        if (!v.is_object()) {
            continue;
        }
        RemotePartView p;
        p.index = jget(v, "index", 0);
        p.remoteName = jget(v, "remoteName", std::string());
        p.state = jget(v, "state", std::string());
        p.sizeBytes = jget(v, "sizeBytes", 0LL);
        p.uploadedBytes = jget(v, "uploadedBytes", 0LL);
        p.uploadedSlices = jsonIntArray(v, "uploadedSlices");
        if (p.index > 0) {
            out.push_back(p);
        }
    }
    std::sort(out.begin(), out.end(),
              [](const RemotePartView& a, const RemotePartView& b) { return a.index < b.index; });
    return out;
}

} // namespace

PartsUploadSession beginPartsUpload(const std::string& serverName, const std::string& displayName,
                                    long long totalBytes,
                                    const std::vector<BackupPartUpload>& parts,
                                    const std::atomic<bool>* cancel)
{
    PartsUploadSession session;
    try {
        // 本函数只发 POST /backups(分卷初始化)⇒ 全程基址 T(SPEC §17 归属表 #10)。
        const std::string transferBaseUrl = resolvedTransferBaseUrl();
        const std::string token = resolvedToken();
        if (transferBaseUrl.empty()) {
            session.error = "cloud base url not configured";
            return session;
        }
        if (token.empty()) {
            session.error = "not logged in";
            return session;
        }
        if (parts.empty()) {
            session.error = "no parts";
            return session;
        }
        long long sum = 0;
        for (const auto& p : parts) {
            sum += p.sizeBytes;
        }
        if (sum != totalBytes) {
            // CLIENT-PLAN §1.1 硬约束:sizeBytes 必须**精确等于** Σ 计划值
            session.error = "planned sum mismatch (internal): " + std::to_string(sum) + " != "
                + std::to_string(totalBytes);
            return session;
        }
        json init;
        init["server"] = serverName;
        init["name"] = displayName;
        init["sizeBytes"] = totalBytes;
        json planned = json::array();
        for (const auto& p : parts) {
            json e;
            e["index"] = p.index;
            e["sizeBytes"] = p.sizeBytes;
            planned.push_back(e);
        }
        init["parts"] = planned;
        const CloudHttpReply p0 = cloudHttpSend("POST", apiUrl(transferBaseUrl, "/backups"),
                                               // T4:分卷初始化 ⇒ 基址 T(SPEC §17 归属表 #10)
                                               jsonHeaders(token), init.dump(),
                                               "application/json; charset=utf-8",
                                               kJsonRequestTimeoutMs, cancel, {},
                                               CloudRequestOwner::OwnApi,
                                               EndpointBase::Transfer);
        if (!p0.transportOk) {
            session.error = "init failed: " + cloudHttpErrorText(p0);
            return session;
        }
        if (p0.status == 413) {
            // 分卷计划的 POST /backups 也会 413:parts_too_many(Details 带 maxParts)或
            // 某卷 part_too_large,或 quota_exceeded ⇒ 同一份按 code 分派的文案。
            session.error = cloudTooLargeText(p0, 0, totalBytes);
            return session;
        }
        if (p0.status != 200 && p0.status != 201) {
            session.error = cloudHttpErrorText(p0);
            return session;
        }
        const json j0 = parseJsonOrEmpty(p0.body);
        session.id = jget(j0, "id", std::string());
        if (!cloudSafeId(session.id)) {
            session.error = "server returned invalid id";
            return session;
        }
        session.mode = jget(j0, "mode", std::string("proxy"));
        std::string sliceErr;
        if (!resolveSliceBytes(jget(j0, "sliceSize", jget(j0, "chunkSize", 0LL)),
                               session.sliceSize, sliceErr)) {
            session.error = sliceErr;
            return session;
        }
        for (const auto& rp : parseRemoteParts(j0)) {
            session.remoteIndexes.push_back(rp.index);
        }
        session.ok = true;
        CCGSLLogger::instance().info("cloud parts init id=" + cloudShortId(session.id) + " parts="
                                     + std::to_string(parts.size()) + " bytes="
                                     + std::to_string(totalBytes));
        return session;
    } catch (const winrt::hresult_error& e) {
        session.error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        session.error = e.what();
    } catch (...) {
        session.error = "未知异常";
    }
    return session;
}

bool uploadOnePart(const PartsUploadSession& session, const BackupPartUpload& part,
                   CloudProgress progress, long long doneTotalBefore, long long totalBytes,
                   long long& partUploadedBytes, std::string& error,
                   const std::atomic<bool>* cancel, PartInitReceipt* receipt)
{
    partUploadedBytes = 0;
    error.clear();
    const auto cancelled = [cancel]() { return cancel != nullptr && cancel->load(); };
    try {
        // 本函数只发分卷上传的字节路径(parts/{i}/init|complete + PUT content)
        // ⇒ 全程基址 T(SPEC §17 归属表 #13/#14/#15)。
        const std::string transferBaseUrl = resolvedTransferBaseUrl();
        const std::string token = resolvedToken();
        if (!session.ok || transferBaseUrl.empty() || token.empty()) {
            error = session.ok ? "not logged in" : session.error;
            return false;
        }
        const auto report = [&](const std::string& phase, long long partDone,
                                long long partTotal) {
            if (!progress) {
                return;
            }
            const int percent = totalBytes > 0
                ? static_cast<int>((doneTotalBefore + partDone) * 100 / totalBytes)
                : 0;
            // P1 契约(必须与 ui/Pages/CloudUiHelpers.h 的 cloudParsePartProgress 对齐):
            // 该函数**只认** "part=<i>/<N>" —— 只有 "part=3" 而没有 "/N" 会被当成"缺失"
            // (它明确不做 "第 3/0 卷" 这种显示)。
            // N 取**服务端确认的分卷序号数**(session.remoteIndexes:beginPartsUpload 之后即固定,
            // 不是"可能要重新规划"的值);取不到(N==0)时退回旧写法 "part=<i>",保持向后兼容。
            const size_t partCount = session.remoteIndexes.size();
            try {
                progress(phase, percent,
                         "bytes=" + std::to_string(partDone) + "/" + std::to_string(partTotal)
                             + " part=" + std::to_string(part.index)
                             + (partCount > 0 ? ("/" + std::to_string(partCount)) : std::string()));
            } catch (...) {
            }
        };
        // ---- 该卷 init(带该卷 size/sha256/md5)----
        json pi0;
        pi0["sizeBytes"] = part.sizeBytes;
        pi0["sha256"] = part.sha256;
        if (!part.md5.empty()) {
            pi0["md5"] = part.md5;
        }
        const CloudHttpReply rInit = cloudHttpSend(
            "POST", apiUrl(transferBaseUrl, "/backups/" + session.id + "/parts/"
                                       + std::to_string(part.index) + "/init"),
            // T5:分卷初始化 ⇒ 基址 T(SPEC §17 归属表 #13)
            jsonHeaders(token), pi0.dump(), "application/json; charset=utf-8",
            kJsonRequestTimeoutMs, cancel, {}, CloudRequestOwner::OwnApi,
            EndpointBase::Transfer);
        if (!rInit.transportOk) {
            error = "part " + std::to_string(part.index) + " init failed: " + rInit.error;
            return false;
        }
        if (rInit.status == 413) {
            // 该卷 init 的 413:服务端 checkPartLimit 发 part_too_large(Details:sizeBytes/
            // partBytes/partIndex);quota_exceeded 也可能在这里出现 ⇒ 按 code 分派。
            // **这里本来就给中文文案**(旧代码的写法对),本次把它接到唯一实现上并补上
            // Details 里的 partBytes(有则用)。
            error = cloudTooLargeText(rInit, part.index, part.sizeBytes);
            return false;
        }
        if (rInit.status == 409) {
            // 该卷 init 的 409(第 12 次构建):服务端形态 2a —— 已有上传字节 + 新声明不同 ⇒
            // `part_size_conflict`(Details: declaredBytes/requestedBytes/uploadedBytes)。
            // **不可重试**:重发同一份 init 只会再被拒一次,所以这里不重试、直接分派文案。
            // 其余 409 码(incomplete/session_lost/chunk_conflict/…)也走同一份按 code 分派的文案。
            error = cloudConflictText(rInit, part.index);
            return false;
        }
        if (rInit.status != 200 && rInit.status != 201) {
            error = "part " + std::to_string(part.index) + " init: " + cloudHttpErrorText(rInit);
            return false;
        }
        const json jInit = parseJsonOrEmpty(rInit.body);
        // ---- 回执(只读):调用方据此把"服务端是否已握有本卷声明"落到本地清单 ----
        PartInitReceipt rec;
        rec.ok = true;
        rec.declaredBytes = part.sizeBytes;
        if (jInit.is_object() && jInit.contains("sizeBytes") && jInit["sizeBytes"].is_number()) {
            rec.sizeEchoPresent = true;
            rec.sizeEchoBytes = jget(jInit, "sizeBytes", 0LL);
        }
        rec.sessionExisted = jInit.is_object() && jInit.contains("sessionExisted")
            && jInit["sessionExisted"].is_boolean() && jInit["sessionExisted"].get<bool>();
        // "该卷已重置"的**明确**证据(服务端形态 2b):三个名字认一个就够。
        //
        // ⚠ 判据必须是**值**,不是"键在不在"(第 16 次构建修 A1)。缺陷原文:
        //   第三个析取项是 `jInit.contains("resetBytes")` —— 一个**存在性测试**。
        //   而真服务端 `internal/api/backups.go:811` 在**这个端点上恒发** `resetBytes`
        //   (未重启时值是 0;见 internal/cloudsave/parts.go 的 Restarted/ResetBytes 语义)
        //   ⇒ 该析取项**恒真** ⇒ `resetEvidence` 恒真 ⇒ 下面那段"重置"分支把服务端
        //   如实上报的水位 `partDone` **强制归零**,被中断的分卷因此从第 0 片重传。
        //   为什么这个缺陷能活到真机:自测桩当时**漏发** `resetBytes`(只有"明确重置"
        //   开关才发)⇒ 存在性测试在自测里恒假、在真机上恒真,两个世界完全相反。
        //   现在三条件全是**按值**判:`restarted === true` / `reset === true` /
        //   `resetBytes` 是数字且 **> 0**(服务端契约:重启时它 = 被丢弃的旧布局字节,
        //   未重启时恒 0 ⇒ 0 不是"重置"的证据)。
        rec.resetEvidence = (jInit.is_object())
            && ((jInit.contains("restarted") && jInit["restarted"].is_boolean()
                 && jInit["restarted"].get<bool>())
                || (jInit.contains("reset") && jInit["reset"].is_boolean()
                    && jInit["reset"].get<bool>())
                || (jInit.contains("resetBytes") && jInit["resetBytes"].is_number()
                    && jInit["resetBytes"].get<long long>() > 0));
        // 裁决 §7-M9:每卷以**该卷 init** 的 mode + sliceSize 为准
        const std::string mode = jget(jInit, "mode", session.mode);
        long long sliceSize = 0;
        std::string sliceErr;
        if (!resolveSliceBytes(jget(jInit, "sliceSize", jget(jInit, "chunkSize", session.sliceSize)),
                               sliceSize, sliceErr)) {
            rec.declarationEffective = false;
            if (receipt != nullptr) {
                *receipt = rec;
            }
            error = sliceErr;
            return false;
        }
        const bool reuse = jInit.contains("reuse") && jInit["reuse"].is_boolean()
            && jInit["reuse"].get<bool>();
        rec.reused = reuse;
        long long partDone = jget(jInit, "uploadedBytes", 0LL);
        rec.uploadedBytes = partDone;
        // 该卷片数(片号从 1 起;第 n 片 = [(n-1)*sliceSize, min(n*sliceSize, size))。
        // ⚠ 必须在这里就算出来:**已完成片的折算**(下面那一行)与后面的上传循环共用它。
        const int sliceCount = static_cast<int>(
            (part.sizeBytes + sliceSize - 1) / (sliceSize > 0 ? sliceSize : 1));
        // ---- "已完成片"的**唯一来源**(纪律 43):字节水位折算 ----
        //
        // ⚠ 第 16 次构建修 A2(两批审计核对到代码):这里以前只有
        //   `std::vector<int> doneSlices = jsonIntArray(jInit, "uploadedSlices");` ——
        //   而真服务端在 `parts/{i}/init` 上**从不发** `uploadedSlices`
        //   (`PartInitResult` 里没有这个字段,全服务端无写入者;权威 SPEC §16.5.2 也没承诺)
        //   ⇒ `doneSlices` **恒空** ⇒ 被中断的分卷**整卷重传**。
        //   同仓的 N=1 老路径(本文件的 uploadBackupFile)早就会把字节水位折成已完成片 ——
        //   "新路径漏抄旧路径的不变量"。现在两条路径共用 `cloudSlicesFromWatermark`。
        // 正确口径:`k = floor(uploadedBytes / sliceSize)`,重传片数 = sliceCount − k。
        std::vector<int> doneSlices = cloudSlicesFromWatermark(partDone, sliceSize, sliceCount);
        if (mode == "direct") {
            // direct 模式服务端以**片号**记账(且真服务端已随 123pan 方案移除 direct:
            // ModeFor 恒 proxy)⇒ 保留"并上回执里的片号"这条兼容行为,避免老服务端上
            // 把已经传过的片重传一遍。
            for (const int n : jsonIntArray(jInit, "uploadedSlices")) {
                doneSlices.push_back(n);
            }
            std::sort(doneSlices.begin(), doneSlices.end());
            doneSlices.erase(std::unique(doneSlices.begin(), doneSlices.end()), doneSlices.end());
        }
        // ---- ★★ 首次声明不变式:发任何分片**之前**的闸门(第 12 次构建)----
        // 三条判据(与 CCGSLCloudUploadDetail.h 的 judgePartDeclaration / PartInitReceipt 对齐):
        //   ① 回执里 echo 的 sizeBytes 与本次计划不同 ⇒ 服务端手上仍是**另一个**声明 ⇒ 停下
        //      (第 11 次构建的真机形态若将来加了这个 echo,这一条就会先拦住);
        //   ② 水位比本卷大小还大 ⇒ 服务端的账目与我们的计划无关 ⇒ 停下(旧实现会静默清零重传);
        //   ③ part.expectsRestart(重新声明)但回执**没有任何采纳证据** ⇒ 停下,一个分片都不发
        //      —— 第 11 次构建的真机回执 `{"chunkSize":262144,"sessionExisted":true,
        //      "sliceSize":262144,"state":"uploading","uploadedBytes":262144}` 正是这一条
        //      (既没 sizeBytes echo、也没重置标记),旧实现直接按新声明发了 3 次 PUT 全 400。
        if (rec.sizeEchoPresent && rec.sizeEchoBytes != part.sizeBytes) {
            rec.declarationEffective = false;
            if (receipt != nullptr) {
                *receipt = rec;
            }
            error = cloudPartDeclChangedText(part.index, rInit, rec, part.sizeBytes);
            CCGSLLogger::instance().warning(
                "cloud part " + std::to_string(part.index)
                + " init sizeBytes echo mismatch: server=" + std::to_string(rec.sizeEchoBytes)
                + " planned=" + std::to_string(part.sizeBytes) + " ⇒ no slice sent");
            return false;
        }
        if (partDone > part.sizeBytes) {
            rec.declarationEffective = false;
            if (receipt != nullptr) {
                *receipt = rec;
            }
            error = cloudPartDeclChangedText(part.index, rInit, rec, part.sizeBytes);
            CCGSLLogger::instance().warning(
                "cloud part " + std::to_string(part.index)
                + " init uploadedBytes=" + std::to_string(partDone)
                + " > planned=" + std::to_string(part.sizeBytes) + " ⇒ no slice sent");
            return false;
        }
        if (part.expectsRestart && !partInitAdoptedDeclaration(rec, part.sizeBytes)) {
            rec.declarationEffective = false;
            if (receipt != nullptr) {
                *receipt = rec;
            }
            error = cloudPartDeclChangedText(part.index, rInit, rec, part.sizeBytes);
            CCGSLLogger::instance().warning(
                "cloud part " + std::to_string(part.index)
                + " re-declared to " + std::to_string(part.sizeBytes)
                + " but server kept its old declaration (uploadedBytes="
                + std::to_string(partDone) + ", sessionExisted="
                + (rec.sessionExisted ? "true" : "false") + ") ⇒ no slice sent");
            return false;
        }
        rec.declarationEffective = !reuse;
        if (rec.resetEvidence) {
            // 服务端形态 2b:它**明确**重置了这一卷 ⇒ 旧水位/旧分片表全部作废,按新声明从第 0 片重传。
            // (第 16 次构建:这里与"已完成片的唯一来源"同一个口径 —— 水位归零 ⇒
            //  `cloudSlicesFromWatermark(0, …)` 就是空表;显式 clear 保持可读。)
            partDone = 0;
            doneSlices = cloudSlicesFromWatermark(partDone, sliceSize, sliceCount);
            rec.uploadedBytes = 0;
            CCGSLLogger::instance().info("cloud part " + std::to_string(part.index)
                                         + " reset by server ⇒ re-upload from slice 1 ("
                                         + std::to_string(part.sizeBytes) + " bytes)");
        }
        if (receipt != nullptr) {
            *receipt = rec;
        }
        if (partDone < 0) {
            partDone = 0;
            doneSlices = cloudSlicesFromWatermark(partDone, sliceSize, sliceCount);
        }
        CCGSLLogger::instance().info("cloud part " + std::to_string(part.index) + " init mode=" + mode
                                     + " sliceSize=" + std::to_string(sliceSize) + " reuse="
                                     + (reuse ? "1" : "0") + " uploaded="
                                     + std::to_string(partDone));

        if (!reuse) {
            CloudProxyTransport proxyTransport;
            CloudDirectTransport directTransport;
            CloudUploadTransport& transport = (mode == "direct")
                ? static_cast<CloudUploadTransport&>(directTransport)
                : static_cast<CloudUploadTransport&>(proxyTransport);
            // sliceCount 已在函数上方算过一次(与"已完成片"的折算共用同一个值)——
            // 这里**不再**重复声明(重复声明会遮蔽外层变量:MSVC C4456)。
            report("upload", partDone, part.sizeBytes);
            for (int sliceNo = 1; sliceNo <= sliceCount; ++sliceNo) {
                const long long first = static_cast<long long>(sliceNo - 1) * sliceSize;
                const long long len = std::min(sliceSize, part.sizeBytes - first);
                if (std::find(doneSlices.begin(), doneSlices.end(), sliceNo) != doneSlices.end()) {
                    partDone = std::max(partDone, first + len);
                    continue;
                }
                if (cancelled()) {
                    error = "用户取消";
                    partUploadedBytes = partDone;
                    return false;
                }
                std::string chunk;
                if (!cloudReadFileRange(part.localPath, first, len, chunk)) {
                    error = "read part slice failed (part " + std::to_string(part.index) + ")";
                    partUploadedBytes = partDone;
                    return false;
                }
                bool sliceOk = false;
                std::string lastError;
                int waitedTotalMs = 0; // 这一片累计等过多少毫秒(进用户可见文案)
                for (int attempt = 0; attempt < kChunkRetries && !sliceOk; ++attempt) {
                    if (cancelled()) {
                        error = "用户取消";
                        partUploadedBytes = partDone;
                        return false;
                    }
                    const SliceOutcome oc = transport.uploadSlice(transferBaseUrl, token, session.id,
                                                                 part.index, sliceNo, first, len,
                                                                 part.sizeBytes, chunk, cancel);
                    if (oc.ok) {
                        sliceOk = true;
                        break;
                    }
                    lastError = oc.error;
                    if (oc.cancelled) {
                        error = "用户取消";
                        partUploadedBytes = partDone;
                        return false;
                    }
                    if (oc.unauthorized) {
                        error = lastError;
                        partUploadedBytes = partDone;
                        return false;
                    }
                    if (oc.quotaExceeded) {
                        // 413:文案已按服务端 code 分派(旧实现在这里也硬编码过
                        // "quota exceeded (413)" —— 同一处错误有两个副本,现已统一)。
                        error = lastError.empty() ? std::string("HTTP 413") : lastError;
                        partUploadedBytes = partDone;
                        return false;
                    }
                    if (oc.chunkConflict) {
                        // 409 chunk_conflict:不可自动恢复 ⇒ 停止同区间重传,把可行动作交给用户。
                        error = lastError;
                        partUploadedBytes = partDone;
                        return false;
                    }
                    if (!oc.retryable) {
                        break;
                    }
                    // ---- 退避(与整份路径同一份策略:指数 + 抖动;429 以 Retry-After 为准)----
                    const CloudRetryPlan plan =
                        cloudPlanRetryWait(attempt, oc.retryAfterSec,
                                           retryJitterSeed(attempt, part.index * 1000 + sliceNo));
                    if (plan.giveUp) {
                        lastError = cloudRateLimitText(oc.retryAfterSec, waitedTotalMs, true);
                        break;
                    }
                    if (attempt + 1 < kChunkRetries && plan.waitMs > 0) {
                        report("retry", partDone, part.sizeBytes);
                        if (!cloudSleepInterruptible(plan.waitMs, cancel)) {
                            error = "用户取消";
                            partUploadedBytes = partDone;
                            return false;
                        }
                        waitedTotalMs += plan.waitMs;
                    }
                }
                if (!sliceOk) {
                    error = "part " + std::to_string(part.index) + " slice "
                        + std::to_string(sliceNo) + " failed: " + lastError;
                    partUploadedBytes = partDone;
                    return false;
                }
                partDone = std::max(partDone, first + len);
                report("upload", partDone, part.sizeBytes);
            }

            // ---- 该卷 complete(校验该卷 sha256)----
            json pc;
            pc["sha256"] = part.sha256;
            const CloudHttpReply rDone = cloudHttpSend(
                "POST", apiUrl(transferBaseUrl, "/backups/" + session.id + "/parts/"
                                           + std::to_string(part.index) + "/complete"),
                // T6:分卷完成 ⇒ 基址 T(SPEC §17 归属表 #15)
                jsonHeaders(token), pc.dump(), "application/json; charset=utf-8",
                kJsonRequestTimeoutMs, cancel, {}, CloudRequestOwner::OwnApi,
                EndpointBase::Transfer);
            if (!rDone.transportOk) {
                error = "part " + std::to_string(part.index) + " complete failed: " + rDone.error;
                partUploadedBytes = partDone;
                return false;
            }
            if (rDone.status == 409) {
                // 该卷 complete 的 409:incomplete(还差字节 ⇒ 可续传)/ sha_mismatch /
                // part_state / session_lost / chunk_conflict。旧实现一律写 "sha256 mismatch
                // (server 409)"⇒ 把"还没传完"说成"校验不符"。按 code 分派。
                error = cloudConflictText(rDone, part.index);
                partUploadedBytes = partDone;
                return false;
            }
            if (rDone.status != 200) {
                error = cloudHttpErrorText(rDone);
                partUploadedBytes = partDone;
                return false;
            }
        }
        partUploadedBytes = part.sizeBytes;
        report("upload", part.sizeBytes, part.sizeBytes);
        CCGSLLogger::instance().info("cloud part " + std::to_string(part.index) + " done reuse="
                                     + (reuse ? "1" : "0") + " bytes="
                                     + std::to_string(part.sizeBytes));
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

bool completePartsUpload(const PartsUploadSession& session, long long totalBytes,
                         CloudProgress progress, std::string& error,
                         const std::atomic<bool>* cancel)
{
    error.clear();
    try {
        // 分卷整份完成:字节路径 ⇒ 基址 T(SPEC §17 归属表 #12)。
        const std::string transferBaseUrl = resolvedTransferBaseUrl();
        const std::string token = resolvedToken();
        if (!session.ok || transferBaseUrl.empty() || token.empty()) {
            error = session.ok ? "not logged in" : session.error;
            return false;
        }
        if (cancel != nullptr && cancel->load()) {
            error = "用户取消";
            return false;
        }
        // **不声明 sizeBytes**:服务端把 backup.sizeBytes 改写为 Σ 权威大小(SPEC §16.5.6)
        const CloudHttpReply rAll = cloudHttpSend(
            "POST", apiUrl(transferBaseUrl, "/backups/" + session.id + "/complete"),
            jsonHeaders(token),
            "{}", "application/json; charset=utf-8", kJsonRequestTimeoutMs, cancel, {},
            CloudRequestOwner::OwnApi, EndpointBase::Transfer);
        if (!rAll.transportOk) {
            error = "complete failed: " + rAll.error;
            return false;
        }
        if (rAll.status == 409) {
            // 整份 complete 的 409 家族:parts_incomplete(Details.parts[] 列出未完成卷)/
            // completed_size_mismatch / quota_exceeded / part_state / session_lost …
            // 旧实现一律当 parts_incomplete(即使 code 是 completed_size_mismatch)。
            // 现在按 code 分派;**parts_incomplete 的原文案特征("parts_incomplete" 前缀 +
            // 卷号列表)被保留**(既有断言 `err.find("parts_incomplete")` 依赖它)。
            error = cloudConflictText(rAll, 0);
            return false;
        }
        if (rAll.status != 200) {
            error = cloudHttpErrorText(rAll);
            return false;
        }
        const json jAll = parseJsonOrEmpty(rAll.body);
        if (jAll.is_object() && jAll.contains("ok") && jAll["ok"].is_boolean()
            && !jAll["ok"].get<bool>()) {
            error = "server reported complete failed";
            return false;
        }
        if (progress) {
            try {
                progress("done", 100,
                         "bytes=" + std::to_string(totalBytes) + "/" + std::to_string(totalBytes));
            } catch (...) {
            }
        }
        CCGSLLogger::instance().info("cloud parts upload ok id=" + cloudShortId(session.id)
                                     + " bytes=" + std::to_string(totalBytes));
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

UploadResult uploadBackupFile(const std::string& zipPath, const std::string& serverName,
                              const std::string& displayName, const std::string& sha256,
                              CloudProgress progress, const std::atomic<bool>* cancel)
{
    // 冻结签名(SPEC 第 11 节)**不变**:没有 md5 参数 ⇒ 需要时在这里用
    // "一趟同时算两个"的摘要函数补算(runBackup 走带摘要的重载,不会多读一遍)。
    return uploadBackupFileWithDigests(zipPath, serverName, displayName, sha256, std::string(),
                                       progress, cancel);
}

} // namespace cloud
} // namespace ccgsl
