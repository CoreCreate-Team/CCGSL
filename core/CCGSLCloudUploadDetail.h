/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档上传/下载的**内部共享层**(不属于冻结接口,只有本模块的 .cpp 用)。
 *
 * 分轴说明:
 *   CCGSLCloudUpload.cpp        —— HTTP 发送原语 / sha256 / 分片元数据(续传 offset)
 *                                  / 上传编排(uploadBackupFile)
 *   CCGSLCloudUploadPhases.cpp  —— 下载(Range 续传)+ 落盘校验
 */
#pragma once

#include <atomic>
#include <chrono>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

#include <algorithm> // (std::min) 退避步长
#include <thread>         // sleep_for:轮询用短睡眠,不忙等         // sleep_for:轮询用短睡眠,不忙等

#include <winrt/Windows.Foundation.h>

#include "CCGSLAuthClient.h"  // EndpointBase + 404 归属映射(唯一实现;见该头)
#include "CCGSLCloudUpload.h" // FileDigests / CloudProgress(冻结接口类型)

namespace ccgsl {
namespace cloud {

using json = nlohmann::json;

// winrt 异步的等待结果。**必须**区分取消/超时/失败:wait_for 只回一个
// AsyncStatus,而调用方要按"用户取消不重试、超时可重试、Error 直接失败"分派。
enum class CloudWait { Completed, Timeout, Cancelled, Failed };

// 等待的**详情**(可选出参,默认 nullptr ⇒ 上传层 5 个既有调用点零改动)。
// 存在的理由:cloudWaitFor 只回一个枚举,而账号层(G-3 修法)刻意保留
// "Error 状态必须 GetResults() 取真实 HRESULT"这条能力 —— 错误码不许被抹平成
// 布尔/成功失败,否则"连接被立刻拒绝"(Error,约 2 秒)会被报成"请求超时(30 秒)",
// 文案与事实不符。详见 core/CCGSLAuthClient.cpp 的 netRequest()。
struct CloudWaitDetail {
    // HRESULT 用 unsigned 存(不依赖 winrt::hresult_error 的嵌套类型名)。
    unsigned hr = 0;     // Error 状态的真实 HRESULT(仅 hasHr 时有效)
    bool hasHr = false;
    std::string message; // GetResults() 抛出时的人类可读文案
};

// 可取消的有界等待:短睡眠轮询 **Status()**,超时/取消时主动 Cancel()。
//
// ⚠ 为什么**不能**用 C++/WinRT 的 `async.wait_for(...)`(第 13 轮修法)**只陈述已确证的事实**:
//   1) **抛出点**:实测标签落在 `send.wait`(不是 `send.call`),即本函数里的那次 `wait_for`;
//      死端口可**离线确定性**复现;上层看到 `[某个委派在分配时未获得许可。]`(0x80000018)。
//   2) **投影侧行为(一手 SDK 原文)**:`Windows.Foundation.h:5093-5112 wait_for_completed`
//      函数体内**没有任何 Status() 判断**,`:5109` 的 `async.Completed(delegate)` 是**无条件**的;
//      `:5114-5121 wait_for` 同样无判断(且 `:5117` 的 `check_sta_blocking_wait()` 说明 UI 线程
//      阻塞等待会死锁)。`base.h:513` / `:5035-5038` 只把该 HRESULT 翻译成异常 ⇒ 该码**不产生于**投影层。
//   3) **修法有效的判据**:把这条路径上的投影 `wait_for` 拿掉(本函数改为轮询 `Status()`,
//      新实现**完全不赋委派**)后,同一死端口用例的失败**消失**(实测 `step=send.wait/wait(failed)`
//      + `err=连接失败`),⇒ 归因由"实测 + 排除"落地。同一修法对"赋委派"的任何变体都免疫,
//      因为新实现根本不赋委派。
//   ⚠ **仍未闭合**:运行时**确切**的拒绝条件。本文件早先写过"对已经终结的操作赋委派会抛
//      0x80000018" —— 那条**已被我们自己的量测推翻**(`statusAtAttach=3(Error)` 时
//      `attachHr==0x00000000`,没抛),因此**不再声称**该机制;当前首要假设是"赋委派与完成
//      转变**并发**",属**假设**,不是结论。
//
// 语义与旧实现等价(逐个分支对齐):
//   · 操作已终结 ⇒ 立刻返回 Completed / Cancelled / Failed(旧实现靠 wait_for 立即返回);
//   · 取消 ⇒ 先 Cancel() 再返回 Cancelled(旧的顺序是"先看取消再看超时",保持一致);
//   · 超时 ⇒ Cancel() + Timeout,上界 timeoutMs + 一个轮询间隔(旧实现同样有 +100ms 量级);
//   · 轮询用短睡眠(5ms 起、退避到 50ms 封顶),**不忙等**;快操作的最坏额外延迟 ≈5ms。
template <typename TAsync>
CloudWait cloudWaitFor(TAsync& async, int timeoutMs, const std::atomic<bool>* cancel,
                       CloudWaitDetail* detail = nullptr)
{
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + milliseconds(timeoutMs);
    auto interval = milliseconds(5);           // 首轮 5ms:快操作少等;随后退避到 50ms
    const auto intervalMax = milliseconds(50);
    for (;;) {
        const auto status = async.Status();    // 只读状态,不赋委派
        if (status == winrt::Windows::Foundation::AsyncStatus::Completed) {
            return CloudWait::Completed;
        }
        if (status == winrt::Windows::Foundation::AsyncStatus::Canceled) {
            return CloudWait::Cancelled;
        }
        if (status == winrt::Windows::Foundation::AsyncStatus::Error) {
            // 保留"取真实 HRESULT"这条能力(只有调用方要 detail 时才取):
            // 本函数**不**吞错误码,也**不**在这里抛 —— 三 catch 由调用方的
            // GetResults() 侧负责(账号层就是这么做的)。
            if (detail != nullptr) {
                try {
                    async.GetResults(); // Error 状态:这里会抛出真正的 HRESULT
                } catch (const winrt::hresult_error& e) {
                    detail->hr = static_cast<unsigned>(e.code());
                    detail->hasHr = true;
                    detail->message = winrt::to_string(e.message());
                } catch (...) {
                }
            }
            return CloudWait::Failed;
        }
        if (cancel != nullptr && cancel->load()) {
            async.Cancel();
            return CloudWait::Cancelled;
        }
        if (steady_clock::now() >= deadline) {
            async.Cancel();
            return CloudWait::Timeout;
        }
        std::this_thread::sleep_for(interval); // 短睡眠,不忙等
        if (interval < intervalMax) {
            interval = (std::min)(interval * 2, intervalMax);
        }
    }
}

struct CloudHeader {
    std::string name;
    std::string value;
};

// 统一前缀 + 统一认证头(SPEC 4:统一前缀 /api/v1)。
inline std::string cloudApiUrl(const std::string& baseUrl, const std::string& path)
{
    return baseUrl + "/api/v1" + path;
}

inline std::vector<CloudHeader> cloudAuthHeaders(const std::string& token)
{
    return std::vector<CloudHeader>{ { "Authorization", "Bearer " + token } };
}

inline std::vector<CloudHeader> cloudJsonHeaders(const std::string& token)
{
    std::vector<CloudHeader> h = cloudAuthHeaders(token);
    h.push_back({ "Accept", "application/json" });
    return h;
}

// 一次 HTTP 往返的结果。transportOk=false 表示**没拿到响应头**(超时/断网/取消/
// 非法 URL),此时 status=0、error 给原因;transportOk=true 时 status 有效,
// body 是响应体正文(错误响应也读回来 —— 服务端的 {"error":{...}} 要能用)。
struct CloudHttpReply {
    bool transportOk = false;
    int status = 0;
    std::string body;
    std::string error;
    // ---- 404 的归属映射(SPEC §3.4;只增字段,既有控制流不读它)----
    // path = 本次请求的路径(已去 query);base = 调用点显式声明的端点归属。
    // cloudHttpErrorText() 只在 status==404 且 path 是**已知路径**时用它们说
    // "配置错误:…"(与账号层 apiRequest 共用同一份实现,见 CCGSLAuthClient.h)。
    std::string path;
    EndpointBase base = EndpointBase::Account;
    // ---- 诊断仪(第 11 次构建):**只读**字段,生产代码的任何控制流都不读它 ----
    // 用途:钉死"只在慢响应下出现"的 HRESULT(实测 UI 线复现 E_ILLEGAL_DELEGATE_ASSIGNMENT
    // 0x80000018,而同一窗口 /api/v1/me 却是 918ms/200 ⇒ 不是整体连不上,是特定调用点)。
    // failStep:请求"停下/抛出"的位置标签 ——
    //          client / method / uri / headers / content / send / results / stream / read / cancel,
    //          或非异常路径的 wait(failed) / wait(timeout) / wait(cancelled)
    // failHr  :异常路径记 winrt::hresult_error 的码(日志里给 8 位十六进制);非异常路径为 0。
    // ⚠ 只增不改:既有 error 文案与所有分支**一个字都没动**。
    std::string failStep;
    unsigned failHr = 0;
    // ---- 响应头(第 6 次构建):**只读**;transportOk=true 时有效 ----
    // 为什么需要这条:429 会带 `Retry-After`(服务端 internal/api/ratelimit_path.go 的
    // applyPathClassLimit 明确 `w.Header().Set("Retry-After", "10")`),而旧传输层**从不读
    // 任何响应头** ⇒ 只能固定 2s 重发同一区间,与"降级兜底桶 30 请求/分钟"的现实脱节
    // (稳态 1 请求/2s:三次重试挤在 4 秒内 ⇒ 三次全 429)。
    // 只存三个**诊断/退避相关**的名字(响应头里可能有 Set-Cookie/签名类头,不该整份搬运);
    // 名字一律小写存储,取值走 header()。
    // ⚠ 取值方式 = **纯类型化成员**(见 cloudHttpSend 的注释):不依赖 IMap/迭代器/IStringable
    //   任何一处"投影是否暴露"的推断 —— 本机没有 MSVC,这类推断不值得赌一轮构建。
    std::vector<CloudHeader> headers;
    // Retry-After(秒)。两种合法写法都认:秒数增量("10")与 HTTP 日期;缺失/非法 ⇒ 0。
    // 解析用 winrt 的 `response.Headers().RetryAfter()`(见下面的 cloudRetryAfterSecOf),
    // 与账号层 core/CCGSLAuthClient.cpp 的 netRequest() 是同一份写法(那条路径已实测可编译)。
    int retryAfterSec = 0;
    // 响应头取值:名字必须**小写**(见上);缺失 ⇒ 空串(不抛)。
    std::string header(const std::string& lowerName) const
    {
        for (const auto& h : headers) {
            if (h.name == lowerName) {
                return h.value;
            }
        }
        return std::string();
    }
};

// 从**任意** WinRT 响应对象里取 Retry-After 的秒数(缺失/非法/Canceled ⇒ 0)。
// 写成模板的理由:同一个响应对象在两个地方拿到 —— cloudHttpSend(CloudHttpReply)与
// 下载侧的 downloadOnce(原件不换成 CloudHttpReply,免得动它的返回路径)。模板只在调用点
// 实例化,调用点都已包含 pch.h 的 winrt 头 ⇒ 本头不必额外 include。
// 语义(与 CCGSLAuthClient.cpp:301-332 逐条对齐):头缺失 ⇒ 不取数;日期形式 ⇒ 换算成
// 剩余秒数(向上取整,已过期 ⇒ 0);**吞掉**任何异常,绝不因为解析失败打断请求。
template <typename TResponse>
int cloudRetryAfterSecOf(const TResponse& response)
{
    try {
        if (const auto ra = response.Headers().RetryAfter()) {
            long long sec = 0;
            if (const auto delta = ra.Delta()) {
                sec = std::chrono::duration_cast<std::chrono::seconds>(delta.Value()).count();
            } else if (const auto when = ra.Date()) {
                const auto remain = when.Value() - winrt::clock::now();
                const long long s = std::chrono::ceil<std::chrono::seconds>(remain).count();
                sec = s > 0 ? s : 0;
            }
            if (sec > 0 && sec < 86400) {
                return static_cast<int>(sec);
            }
        }
    } catch (...) {
    }
    return 0;
}

// 请求归属:**由调用点显式声明**,不用任何"URL 形态"启发式(前缀 / 参数名都不行)。
//
// 为什么必须显式(复核 R-3):字符串前缀判定有可构造反例 ——
//   http://127.0.0.1:8780@evil.example.com/upload/slice/pre/1
// 前缀命中的是自家基址,真 host 却是 evil.example.com;被判成"自家 API"后会被加上
// 缓存硬化头,GET 还会被追加 _ts(**改写第三方 URL**)。同源反例还有:同机 stub /
// 反向代理下,预签名直传 URL 与自家基址**同 host:port**,前缀与真同源都分不出来。
// 所以归属只能由知道答案的那一方(构造 URL 的调用点)说清楚。
enum class CloudRequestOwner {
    OwnApi,     // 自家服务端 API(默认):加机制级 NoCache + no-store/Pragma,GET 加 _ts
    ThirdParty, // 第三方签名 URL(预签名直传 / CDN 直链):**只带调用方给的头**,
                // 绝不追加任何头、绝不改写 URL(123pan 文档:PUT 只带 Content-Type)
};

// 阻塞式 HTTP 请求(在调用方工作线程上跑)。全程
// HttpCompletionOption::ResponseHeadersRead + 有界读取,任何异常都落地成
// reply.error(三 catch 齐全:hresult_error 不是 std::exception 派生)。
// owner=ThirdParty ⇒ 第三方签名 URL:一律不加 Cache-Control/Pragma、不加 _ts
// 缓存击穿参数(改 URL 会破坏签名)。
// **禁止再用"URL 像不像自家基址/参数里有没有 sig="这类启发式判断请求归属**:
// 反缓存策略的唯一实现在 core/CCGSLHttpPolicy.h,归属由本参数显式给出。
CloudHttpReply cloudHttpSend(const std::string& method, const std::string& url,
                             const std::vector<CloudHeader>& headers, const std::string& body,
                             const std::string& contentType, int timeoutMs,
                             const std::atomic<bool>* cancel,
                             const std::vector<CloudHeader>& contentHeaders = {},
                             CloudRequestOwner owner = CloudRequestOwner::OwnApi,
                             EndpointBase base = EndpointBase::Account);

// 从 reply 里取一行可读错误(优先服务端 {"error":{"message":..,"code":..}})——
// 不打印 token;只写状态码与错误码。**格式保持既有不变**(既有断言依赖它)。
std::string cloudHttpErrorText(const CloudHttpReply& r);

// 错误详情(SPEC §16.7:服务端把机器可读字段**平铺**在 error 对象里)——
// `storage_low_space` 的 freeBytes/requiredBytes、`parts_incomplete` 的未完成卷列表、
// `part_too_large` 的 sizeBytes/partBytes、`completed_size_mismatch` 的 declared/actual。
// 解析失败一律留缺省值(0/空),**绝不抛**。
//
// ⚠ 解析纪律(第 6 次构建;**服务端还会继续扩键**,见下):**按键存在性容错** ——
//   · 只认这张表里确实要用的键;未知键一律忽略(不报错、不猜语义);
//   · 缺失键优雅降级(留 0/空 ⇒ 文案退到通用形态);
//   · **所有分派都以 code 为准**,Details 只用于把文案写得更具体。
//   为什么写这条:服务端同窗口正在给配额/init 类错误再扩一轮 Details(如
//   `reservedByOthersBytes`/`reservedBytes`:"同一用户所有未完成记录的声明大小合起来
//   参与配额判定"),并且 413 的语义已经从"一种"变成多种(quota_exceeded /
//   part_too_large / …)。本结构只增字段,新增键不必让客户端跟改。
struct CloudErrorInfo {
    int status = 0;
    std::string code;
    std::string message;
    long long freeBytes = 0;
    long long requiredBytes = 0;
    long long sizeBytes = 0;
    long long partBytes = 0;
    long long declaredBytes = 0;
    long long actualBytes = 0;
    int maxParts = 0;
    std::vector<int> unfinishedParts;
    // ---- 第 6 次构建新增(全部"有则用、无则退到通用文案")----
    long long usedBytes = 0;        // quota_exceeded:已用
    long long reservedBytes = 0;    // quota_exceeded:其它未完成上传已预留(服务端 S5 起进 Details)
    long long quotaBytes = 0;       // quota_exceeded:配额上限
    long long maxBackupBytes = 0;   // part_too_large:服务级单份上限(= partBytes × maxParts)
    std::string remedy;             // part_too_large:机器可读修法(服务端给 "split_into_parts")
    // ---- 第 12 次构建新增(part_size_conflict 的 Details;同样"有则用、无则退到通用文案")----
    int partIndex = 0;              // part_size_conflict:是第几卷
    long long requestedBytes = 0;   // part_size_conflict:客户端**这次**重新声明的字节数
    long long uploadedBytes = 0;    // part_size_conflict:该卷在服务端已落地的字节数
};
CloudErrorInfo cloudParseError(const CloudHttpReply& reply);

// ---------------------------------------------------------------- 分卷「首次声明」不变式
//
// 为什么需要(第 12 次构建的根因缺陷,真机实测):
//   服务端把 `POST …/parts/{i}/init` 里声明的 `sizeBytes` 记成**该卷的权威长度**,
//   之后每一片 PUT 的 `Content-Range` 总长度都必须与它一致。客户端旧实现每次重打包都拿
//   "这一次的 zip 大小"去 init ⇒ 只要两次打包有任何一字节差别,**第二次的声明就变了**,
//   而服务端仍按第一次的声明校验 ⇒ `400 size_mismatch`
//   (实测:首次 `bytes=700815`、续传 `bytes=700816` ⇒ `Content-Range 里的总长度 700816
//    与该分卷声明的 700815 不一致`;3 次重试全败,记录卡在 `Uploading · done 8 parts`)。
//   所以"重打包结果 == 首次声明"这条不变式**只能由客户端自己守**:服务端在收到 PUT 之前
//   没有任何机会知道客户端换了声明。
//
// 三态判据(纯函数:只读入参、无副作用 ⇒ 自测与离线 harness 都能直接下断言):
//   · Ok          :大小与内容标识都与首次声明一致 ⇒ 正常续传;
//   · SizeDrift   :**大小不同** ⇒ 不许按旧声明发分片。必须问服务端"能不能重置该卷":
//                   回执明确表示已重置 ⇒ 采纳新声明、从第 0 片重传;
//                   否则(409 `part_size_conflict` / 回执与计划不一致)⇒ 明确失败 + 可行动作;
//   · ContentDrift:**大小相同、内容标识不同** ⇒ 服务端从大小上看不出任何异常,而同一区间
//                   用不同字节覆盖会被 409 `chunk_conflict` 拒掉 ⇒ 只能明确失败(不许发)。
struct PartDeclView {
    bool declaredOnServer = false; // 该卷是否**成功**向服务端声明过(init 拿到 200/201)
    long long declaredBytes = 0;   // 首次成功 init 声明的该卷字节数
    std::string declaredSha;       // 首次成功 init 声明的该卷内容标识(卷 zip 的 sha256)
    long long packBytes = 0;       // 本次重新打包出来的字节数
    std::string packSha;           // 本次重新打包出来的内容标识
};

enum class PartDeclVerdict {
    Ok = 0,
    SizeDrift = 1,
    ContentDrift = 2,
};

inline PartDeclVerdict judgePartDeclaration(const PartDeclView& v)
{
    // 服务端从没成功收下过这一卷的声明(例如上一轮 init 就失败)⇒ 这次就是"首次声明",
    // 不存在与谁冲突的问题:重打包后按新值声明是完全安全的。
    if (!v.declaredOnServer) {
        return PartDeclVerdict::Ok;
    }
    if (v.declaredBytes > 0 && v.packBytes != v.declaredBytes) {
        return PartDeclVerdict::SizeDrift;
    }
    if (!v.declaredSha.empty() && !v.packSha.empty() && v.packSha != v.declaredSha) {
        return PartDeclVerdict::ContentDrift;
    }
    return PartDeclVerdict::Ok;
}

// 该卷 init 的**回执**(只读;调用方据此把"服务端是否已握有本卷声明"落到本地清单,
// 并在"重新声明"这条路上判断服务端到底认不认)。
struct PartInitReceipt {
    bool ok = false;                // init 拿到 200/201
    long long declaredBytes = 0;    // 本次 init 声明的字节数(= 计划值)
    bool sizeEchoPresent = false;   // 回执里带 sizeBytes
    long long sizeEchoBytes = 0;    // 回执里的 sizeBytes
    long long uploadedBytes = 0;    // 回执里的该卷水位
    bool resetEvidence = false;     // 回执**明确**表示"该卷已重置"(restarted/reset/resetBytes)
    bool sessionExisted = false;    // 回执说复用了一个已存在的会话(诊断用)
    bool reused = false;            // 回执给了 reuse=true(秒传)
    // 本次声明的**有效性**:只有它为 true 时,调用方才可以把 declaredBytes/declaredSha
    // 更新成"本次"的值 —— 否则服务端手上仍是旧声明,本地清单不许自己改写它。
    bool declarationEffective = false;
};

// ---- 纪律 43:「字节水位 → 已完成片」只能有**一个**来源 ----
//
// 为什么抽成一个函数(第 16 次构建修 A2):
//   多分卷路径曾经**只**从服务端回执里的 `uploadedSlices` 取"已完成片",而
//     · 权威 SPEC(ccgsl-cloudsave-SPEC.md §16.5.2)**从未**在 `parts/{i}/init` 上
//       承诺该字段;服务端 `PartInitResult`(internal/cloudsave/parts.go:54)里
//       **根本没有这个字段**,全服务端**没有任何写入者** ⇒ 该数组恒空;
//     · 而同仓的 N=1 老路径(CCGSLCloudUpload.cpp 的 uploadBackupFile)**早就会**把
//       字节水位折成已完成片:`floor(uploadedBytes / sliceSize)`。
//   结果是"新路径漏抄旧路径的不变量":被中断的分卷**整卷重传**。
//   抽成唯一实现之后,任何**新增**的上传路径只要需要"已完成片"就必须走这里,
//   "漏抄"这件事在代码形状上不再可能发生(这是本次的纪律要求 43)。
//
// 语义(与 N=1 路径逐条一致,不许各自解读):
//   `k = floor(uploadedBytes / sliceSize)`,已完成片 = 1..min(k, sliceCount)。
//   负数/零片大小/零片数的入参一律回空表(绝不回负数片号)。
inline std::vector<int> cloudSlicesFromWatermark(long long uploadedBytes, long long sliceSize,
                                                 int sliceCount)
{
    std::vector<int> out;
    if (uploadedBytes <= 0 || sliceSize <= 0 || sliceCount <= 0) {
        return out;
    }
    const long long whole = std::min<long long>(uploadedBytes / sliceSize, sliceCount);
    for (int n = 1; n <= whole; ++n) {
        out.push_back(n);
    }
    return out;
}

// "重新声明"这条路上"服务端认不认新声明"的判据(纯函数):
//   ① 回执**按值**说这一卷被重置(`restarted === true` 或 `reset === true` 或
//      `resetBytes > 0`)⇒ 认 —— 但要求回执**自洽**:重置必须同时把水位归零
//      (服务端契约:重置后 `uploadedBytes` 就是 0)。自相矛盾的回执不认。
//   ② 没有重置标记 ⇒ 只能由 `sizeBytes` echo 原样报回**本次**声明、且水位为 0 来证明
//      "服务端按本次声明从头开始"。
//   ③ 其余一律**不认** —— 尤其是"回执里没有 sizeBytes、uploadedBytes 仍是旧水位"这种
//      (真机 11:14:22:21 的回执就是 `{"chunkSize":262144,"sessionExisted":true,
//       "sliceSize":262144,"state":"uploading","uploadedBytes":262144}`)
//      ⇒ 调用方必须**停下来**,不许发任何分片。
//
// ⚠ 第 16 次构建修 D3:这里**曾经**第一句就是 `if (r.resetEvidence) return true;`,
//   而 `resetEvidence` 当时是"键在不在"的存在性测试 ⇒ 恒真 ⇒ 本函数恒真 ⇒
//   CCGSLCloudUpload.cpp 的"闸门③"成了**死代码**(永远不拦)。现在两个分支都要求
//   **自洽的值证据**(resetEvidence ⇒ 水位为 0;否则 echo 相等 + 水位为 0),
//   不再可能靠单个键的存在性短路。
inline bool partInitAdoptedDeclaration(const PartInitReceipt& r, long long wantBytes)
{
    if (!r.ok) {
        return false;
    }
    if (r.resetEvidence) {
        // 服务端明确重置了这一卷 ⇒ 它必然按本次声明从 0 开始。要求这条证据自洽:
        // 重置必须伴随水位归零(否则回执自相矛盾,不许当成"采纳")。
        return r.uploadedBytes == 0;
    }
    return r.sizeEchoPresent && wantBytes > 0 && r.sizeEchoBytes == wantBytes
        && r.uploadedBytes == 0;
}

// ---- 错误分派:三个**纯函数**(只读入参、不发请求/不睡眠)----
// 生产侧的唯一实现就是这三个;自测可以直接对它们下断言(不必构造真网络故障)。
// 分派规则(与 reconciliation 的硬要求逐条对齐):
//   1) 以 **code** 为准;Details 只用于增强文案,code 未知时**绝不**凭 Details 猜语义;
//   2) 未知/空 code ⇒ 兜底分支**原样带出服务端 message**(HTTP 状态 + [code] + message)
//      + 中性可行动作(可稍后重试或联系管理员)—— 不许吞掉服务端原话;
//   3) 新增 code/Details 键时**本文件不需要跟改**(见上面的解析纪律)。
//
// cloudTooLargeText:所有 413 入口共用。partIndex>0 ⇒ 是"第 N 卷";0 ⇒ 退化单卷(整份)。
// declaredBytes = 客户端这次声明的字节数(0 ⇒ 不写大小,只给语义)。
std::string cloudTooLargeText(const CloudHttpReply& reply, int partIndex, long long declaredBytes);
// cloudConflictText:所有 409 入口共用(整份 complete / 分卷 complete / 分片 PUT / **分卷 init**)。
std::string cloudConflictText(const CloudHttpReply& reply, int partIndex);
// cloudPartDeclChangedText:"重新打包的卷 ≠ 首次声明"的用户可见文案(第 12 次构建)。
// 两个入口共用:① 服务端 409 `part_size_conflict`;② init 回了 200 但**没有任何重置证据**
// (回执既没重置标记、echo 的 sizeBytes 也与本次计划不符)⇒ 客户端自己停下时的文案。
// 判据:必须给出**唯一可行动作**(「放弃并删除」这份备份 → 重新上传),并按 Details 把三个数字
// 说清楚(服务端记的声明 / 本次重新声明 / 该卷已上传字节)。
std::string cloudPartDeclChangedText(int partIndex, const CloudHttpReply& reply,
                                     const PartInitReceipt& receipt, long long wantBytes);
// cloudRateLimitText:429 的用户可见文案。waitedMs = 已经等过多少毫秒(0 ⇒ 还没等);
// gaveUp=true ⇒ 这轮不再等(要把"建议等待 N 秒"说清楚,而不是静默失败)。
std::string cloudRateLimitText(int retryAfterSec, int waitedMs, bool gaveUp);

// 重试等待计划(**纯函数**,抖动种子可注入 ⇒ 自测可确定性断言):
//   · 服务端给了 Retry-After 且在 kRetryAfterSleepCapSec 以内 ⇒ 等它说的秒数(不叠抖动);
//   · 没给(或非法)⇒ 指数退避 kRetryBackoffBaseMs × 2^attempt,盖上 kRetryBackoffMaxMs,
//     再加 [0, kRetryJitterPercent%] 抖动(多客户端同时被限流时错开,避免同步重撞);
//   · 给的值**超过**上限 ⇒ giveUp=true 且 waitMs=0 —— 那可能是"每日配额重置"级别的小时数,
//     睡过去等于把界面挂死;由调用方把秒数写进用户可见文案交给用户决定。
struct CloudRetryPlan {
    int waitMs = 0;
    bool giveUp = false;
};
CloudRetryPlan cloudPlanRetryWait(int attemptIndex, int retryAfterSec, unsigned jitterSeed);

// 可中断等待(100ms 步进;取消 ⇒ 立刻返回 false)。返回 true = 等满了 ms。
// 为什么抽出来:上传两条重试循环与下载两条重试循环共用同一份"退避期间也要响应取消"。
bool cloudSleepInterruptible(int ms, const std::atomic<bool>* cancel);

// 429 的 Retry-After 可等待上限(秒):超过它就不睡,只把秒数交给用户文案。
// 取值理由:服务端路径类限流的 Retry-After 是固定的 10 秒(ratelimit_path.go),
// 20 秒给它留一倍余量,同时保证"一个分片最多等 3 次"不会把界面挂住超过一分钟。
constexpr int kRetryAfterSleepCapSec = 20;

// 分片元数据(续传 offset)落盘:dataPath("CCGSL/cloud_upload_<id>.meta")。
// 原子写(临时文件 + MoveFileEx REPLACE_EXISTING,同目录同卷)。
std::string cloudUploadMetaPath(const std::string& id);
bool cloudWriteUploadMeta(const std::string& id, const json& meta);
bool cloudReadUploadMeta(const std::string& id, json& meta);
bool cloudRemoveUploadMeta(const std::string& id);
std::vector<std::string> cloudListUploadMetaIds();

// 读取文件的 [offset, offset+len) 区间;长度不符返回 false。
bool cloudReadFileRange(const std::string& path, long long offset, long long len,
                        std::string& out);
// 字节串的摘要(小写 hex);CryptoAPI(SHA-256/MD5),流式无大缓冲。
std::string sha256HexOfBytes(const char* data, size_t len);
// 原始 32 字节 sha256(PKCE 的 S256 challenge 要 base64url,不是 hex)。
// 与 sha256HexOfBytes **共用同一份** CryptoAPI 实现(单一 SHA-256,见 .cpp)。
// 长度不是 32 字节(算法不可用)时返回 false,out 不被改写。
bool sha256BytesOfBytes(const char* data, size_t len, unsigned char out[32]);
std::string md5HexOfBytes(const char* data, size_t len);

// ---- 基址 / Token 的唯一取值点(实现见 CCGSLCloudUpload.cpp)----
// 地址来自 endpoints()，令牌来自当前账户。
std::string resolvedBaseUrl();          // 基址 A:account 域(元数据/账号动作)
std::string resolvedTransferBaseUrl();  // 基址 T:transfer 域(**只有**上传/下载字节路径)
std::string resolvedToken();
bool resolvedLoggedIn();
std::string normalizeBaseUrl(const std::string& baseUrl);

// id 里只允许 [A-Za-z0-9_-]:服务端生成的 id 直接进文件名,必须挡掉路径字符。
bool cloudSafeId(const std::string& id);
// 日志行里出现的服务端 id/token 一律走它(只保留前 12 字符)。
std::string cloudShortId(const std::string& id);

} // namespace cloud
} // namespace ccgsl
