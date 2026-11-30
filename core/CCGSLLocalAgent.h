#pragma once

#include <functional>
#include <string>
#include <vector>
#include "CCGSLAiAccount.h" // 匿名(公共池)文案常量:aiQuotaTerminalTextFor() 要用
#include "nlohmann/json.hpp"
#include "CCGSLAiSession.h"

namespace ccgsl {

using LocalAgentProgress = std::function<void(const std::string& kind, const std::string& text)>;
using LocalAgentDone = std::function<void(bool ok, const std::string& text, const std::string& err)>;

// 官方服务地址和模型优先采用账户服务下发值。常量仅作缺省回退；
// 用户凭据由 DPAPI 保护，禁止使用编译期共享密钥。
inline constexpr const char* kOfficialAiBaseUrl = "https://deepseekv4.coreyun.net";
// 编译期断言(标准 C++20,不需要额外头文件):编译进去的官方域名**必须**等于真实
// 部署域。换域时这条会**编译失败** ⇒ 改域名必须是一次有意识的改动,而不是静默漂移。
inline constexpr bool aiCStrEq(const char* a, const char* b)
{
    if (a == nullptr || b == nullptr) {
        return false;
    }
    for (;; ++a, ++b) {
        if (*a != *b) {
            return false;
        }
        if (*a == '\0') {
            return true;
        }
    }
}
static_assert(aiCStrEq(kOfficialAiBaseUrl, "https://deepseekv4.coreyun.net"),
              "kOfficialAiBaseUrl 必须等于真实部署域(deepseekv4.coreyun.net):"
              "写成占位名会把用户发到没有实例的主机上,且会与退役旧域名构成后缀关系、"
              "使门禁的新域名判据变成假绿");
// 兜底模型 id:网关实测接受过这个 id(见 win-e2e-live-gateway 的直连探针)。
// 正常路径用服务端下发的 model,换模型不需要发版。
inline constexpr const char* kOfficialAiModel = "deepseek-flash";

// 用户自备 OpenAI 兼容服务但没填地址时的兜底地址(AiDirect.baseUrl 的默认值已改成
// 空串 = "这个键不携带默认域名",此处保留同一个值以免"填了 Key 忘了填地址"
// 从"能用"退化成"端点无效")。
inline constexpr const char* kSelfHostedDefaultBaseUrl = "https://api.deepseek.com";

// 额度用完(HTTP 402 / error.code == "insufficient_balance")的用户可见文案。
// 产品定稿,逐字照写。**唯一一份**:core/CCGSLLocalAgent.cpp 用它作为失败文案,
// ui/Pages/AiServerPage.xaml.cpp 用同一个常量判定"这次失败是额度用完"(据此给出
// 独立的进度条配色与「前往设置」弹窗)—— 两边各写一份字符串,改文案时就会静默错开。
// 拦截新对话(core/CCGSLAiSession.cpp::startChat 与 AiServerPage::sendCurrent)、
// 顶部额度条(AiServerPage::ApplyAiQuota)、失败弹窗三处**共用这一份**;
// 上一轮另立的「拦截专用」常量 kAiQuotaBlockedText **已删除**(它把需求原话里的
// **条件**当成了文案,溯源见本文件下方的「需求溯源」注释块),别再把第二份加回来。
// i18n:中文原文作为 key 进 core/CCGSLI18nDict.cpp(zh_CN 即此句,en_US 另给译文)。
// ⚠ 本轮(匿名公共池)**不动这一句** —— 它只属于**有账号**的用户;没有账号的人拿到的
//   是 core/CCGSLAiAccount.h 的 kAiAnonPoolExhaustedText(见那里的说明:R19)。
inline constexpr const char* kAiQuotaExhaustedText =
    "您的试用额度用完，请自行配置api以继续使用Agent";

// 排队中(HTTP 429 + error.code == "concurrency_limit_exceeded")的用户可见文案。
// 需求原话「…最多两个人同时使用,别的要排队…」:**排队不是失败**。网关的并发闸门
// (公共池 2 个席位)会先按 queue_wait_ms 真的等一轮,等不到才回 429 ⇒ 客户端看到
// 429 时正确的说法是"正在排队",而不是「请求过于频繁(已被限流)」——后者会让一个
// 只发了一次请求的用户以为自己在刷接口。
// ⚠ 429 包络里的 `Retry-After: 1` 是网关**写死的常量**(与 queue_wait_ms 无关,
//   PLAN §4「Retry-After is a lie」):照字面遵守就变成每秒一次的请求风暴。
//   客户端的重试预算由 kAiQueuedRetries 单独限死,与这个头无关。
inline constexpr const char* kAiQueuedText =
    "访客服务已达到同时使用人数上限。请求正在排队。";

struct AiEndpoint {
    std::string baseUrl;
    std::string apiKey;
    std::string model;
    bool official = false; // 使用官方 AI 服务(用户未配置自己的 OpenAI 信息)
    // 官方分支是否**真的**拿到了本机凭据(ai_account.bin 是账号凭据、未登录时是
    // ai_account_anon.bin 那份公共池凭据 —— 见 ai::loadEffectiveAiAccount)。
    // official && !provisioned = "本机还没有任何凭据"(未登录且公共池凭据没取到 /
    // 已登录但账号凭据没取到),UI 要按**具体状态**给动作(拿免登录凭据 / 重试获取),
    // 而不是显示"端点无效"这种让人无从下手的错误。
    bool provisioned = false;
    // 自备通道的 baseUrl 命中"**已下线的自家部署地址**"(判据见本头文件末尾的
    // aiAddressIsObsoleteOwnDeployment)。存量配置里存着旧官方地址时,apiKey 非空
    // 会让这条通道**逐字采用**它 ⇒ 升级后的新客户端会一直打向已下线的旧后端
    // (redteam H1 route 2:源码里没有那个字面量,任何 grep 类检查都看不见)。
    // 端点解析阶段就标出来,Agent 循环据此**拒绝发请求**,而不是等请求失败。
    bool obsoleteBaseUrl = false;
};

// 解析 AI 服务端点:用户未填写自己的 apiKey 时回退官方 AI 服务(凭据来自
// 通行证登录后的下发缓存;没有凭据时 apiKey 为空 + provisioned=false,
// **绝不回退到任何共享 Key**)。
AiEndpoint resolveAiEndpoint();
bool aiUsingOfficialServer(); // 是否将使用官方服务(apiKey 为空)
bool aiServiceReady();        // 官方通道现在能不能用(本机有**生效凭据**:账号或公共池)
bool aiTermsAccepted();       // 《CCGSL AI服务条款》是否已接受
void acceptAiTerms();         // 记录条款接受(官方服务可用)
std::string officialAiModel();
std::string selfHostedDefaultBaseUrl(); // 自备服务商没填地址时的兜底(见上)

// ⚠ 这里**不再有** startOfficialAiKeepAlive()。旧实现是一个 detached 线程,
// 每 4 分 30 秒用**编译期常量 baseUrl + 编译期共享 Key** 发一次探活请求,
// 由 ccgsl/App.xaml.cpp 无条件启动。把它"顺手改成新域"的后果是**每 4.5 分钟
// 烧掉一次每个用户的 ¥10 额度**(该分支只在用户未填自有 apiKey 时生效,而那正是
// 默认状态),而基于 grep 的退役检查会显得一切正常。故整个函数与调用点一并删除;
// 现在没有任何周期性 AI 出站请求 —— 只有用户真的发消息时才发一次。
// 若将来确实需要"服务端模型保活",必须实现成**带用户凭据的按需检查**,
// 且在没有用户凭据时**结构上不可能**发出请求(不得回退到任何共享凭据)。

// 本地 Agent 循环:直连 OpenAI 兼容服务商(自有服务商或官方 AI 服务),
// 在本机完成 function calling 工具循环,工具直接在本机执行
// (含写操作同意门与方案块输出)。官方推理模型的
// reasoning_content 以「思考中」流式展示,思考截断时自动续写要求输出答案。
void runLocalAgentLoop(const std::vector<AiChatMessage>& history,
                       LocalAgentProgress onProgress, LocalAgentDone onDone);

// ---------------------------------------------------------------------------
// 需求溯源:「余额不足时的用户可见文案」——**条件 vs 文案**(逐字留证,勿"改回去")。
//
// 人类原话(逐字照录,连前缀一起留在这里,以便后人核对):
//   「余额不足显示您的试用额度用完，请自行配置api以继续使用Agent」
//
// 正确解析(这是"触发条件 + 要显示的文字",不是一句要照抄的话):
//   · 前五个字是**触发条件**:余额不足时(要)显示 —— 不是正文,不进任何文案;
//   · 要显示的是后半句,即上面 kAiQuotaExhaustedText 的值,逐字:
//     「您的试用额度用完，请自行配置api以继续使用Agent」(无前缀、无句尾句号)。
//
// 上一轮的错误:把**整句**当字面量,另立了一个常量
//   kAiQuotaBlockedText = "余额不足显示您的试用额度用完，请自行配置api以继续使用Agent"
// ⇒ 额度真的用完的用户看到的是把**条件**读成正文的句子(用户可见缺陷)。
// 两位 worker 都碰过这一点:上一轮实现者按字面照抄了整句;另一名 worker 独立指出
// 这是解析错误(条件被当成了文案)。现在:**没有**第二份文案常量,所有展示与拦截
// 路径一律引用 kAiQuotaExhaustedText ⇒ 显示文案全局只有一份定义。
//
// ⚠ 恢复这个前缀 = 恢复该缺陷。上面引用原话时含那五个字是**故意留证**;除本注释块
//   之外,任何代码/词条/UI 里再出现「余额不足显示」都是回归(scripts/
//   ai_swap_wiring_check.py 的 E-no-condition-prefix 会判红)。
// ⚠ 显示文案**不许**把条件并进来;中文词条 key 与 en_US 译文同理。
// ---------------------------------------------------------------------------

// 「已下线的自家地址」被拒绝时给用户看的话(唯一来源:core 与设置页共用)。
inline constexpr const char* kAiObsoleteAddressText =
    "「API 地址」里填的是已下线的官方旧地址,该地址已被拒绝使用。官方 AI 服务请登录"
    " CCGSL 通行证后直接使用(无需填写地址);要使用自己的服务商,请把地址改成服务商"
    "地址(例如 https://api.deepseek.com)。";

// 服务端**自身后端不可用**(网关把上游 401/402 刻意掩码成 HTTP 500 + code:null,
// 128 字节 JSON)与**网络抖动**是两种不同的故障 ⇒ 用户可见文案必须分得开:
// 前者重试网络没有意义,后者才是"检查网络"。两句都不含任何服务端原文/JSON。
inline constexpr const char* kAiBackendUnavailableText =
    "官方 AI 服务后端当前不可用(服务端内部错误),已停止自动重试;请稍后重试。";
inline constexpr const char* kAiNetworkUnreachableText =
    "无法连接官方 AI 服务(网络不可达或连接被中断),请检查网络后重试。";
inline constexpr const char* kAiBackendUnavailableRetryProgress =
    "官方 AI 服务后端暂时不可用,自动重试中…";

// 5xx 中"服务端自身后端不可用"这一种的**有限**重试预算。
// 为什么必须有上限:那是**确定性**故障(上游凭据失效/上游额度空了),不是抖动;
// 旧实现把 `status >= 500` 一律扔进"重试到 kMaxDurationMs(30 分钟)"的循环
// ⇒ 用户先卡 30 分钟,再看到一段原始 JSON(redteam H4)。
// 预算**独立于**整个对话的 kMaxDurationMs:否则长对话末期它早就耗尽,行为会随
// 对话长度漂移(表现为"一次都不重试")。
inline constexpr int kAiBackendUnavailableTries = 3;                  // 首次 + 2 次重试
inline constexpr unsigned long long kAiBackendUnavailableBudgetMs = 90000ull; // 硬上限 90 秒

// ---------------------------------------------------------------------------
// 官方 AI 通道的 HTTP 失败分类(**纯函数**:无 IO、不碰 Win32/WinRT ⇒ 可在 macOS
// 上直接编 + 跑,见脚本里的 pure_logic_ai_failclass 用例)。
// 为什么要它:上一版把 `httpStatus >= 500` 一律当"瞬时抖动",于是网关刻意掩码的
// 500 会进入 30 分钟重试;再叠加"error.code 是 JSON null 时取值抛异常 → catch 用
// 原始响应体当文案",用户最终看到的是服务端的 JSON 包络。
// ---------------------------------------------------------------------------
enum class AiHttpFailure {
    Ok = 0,
    NetworkUnreachable, // 没拿到响应(连接失败/超时)⇒ 网络抖动:保留长期预算重试
    BackendUnavailable, // 5xx 且错误体里**没有**可识别机器码 ⇒ 服务端自身后端不可用
    RetryableFail,      // 5xx 且带可识别机器码(如上游限流)⇒ 保留长期预算重试
    QuotaExhausted,     // 402 / error.code == insufficient_balance ⇒ 不重试
    ClientError,        // 其余 4xx ⇒ 不重试,映射成本地化文案
    // 429 + error.code == "concurrency_limit_exceeded":网关的**并发闸门**拒绝了这次
    // 请求(公共池 2 个席位都占着,且已经等过 queue_wait_ms)。这是**进度状态**,
    // 不是失败 —— 加在**末尾**是为了不动既有枚举值(数值一旦变,任何按值比较/落盘的
    // 地方都会静默错位)。文案见 kAiQueuedText。
    Queued,
};

// 网关并发闸门的**机器码**(放这里而不是散在判断里:它是服务端契约的一部分)。
inline constexpr const char* kAiCodeConcurrencyLimitExceeded = "concurrency_limit_exceeded";

// 429 之后的**排队重试预算**。为什么必须有上限,而且是这么小的数:
//   · 网关已经替我们等过 queue_wait_ms(运维正在把它抬到 30 秒)⇒ 客户端再叠一个
//     大循环,用户看到的将是"卡住很久 + 还是失败";
//   · 429 包络里的 Retry-After 是写死的 1 秒(与真实队列窗口无关),照它重试就是
//     请求风暴(PLAN §4「Retry-After is a lie」)——所以**忽略它**,用自己的固定间隔;
//   · 排队是**临时**状态(别人用完那一次就会释放席位),所以 2 次、间隔 5 秒是
//     "给队列一个机会",不是"替网关排队"。
inline constexpr int kAiQueuedRetries = 2;        // 首次 + 2 次重试
inline constexpr int kAiQueuedRetryBackoffSec = 5; // 固定间隔(不是指数退避:队短)

// 错误体里的机器可读码 `error.code`。
// ⚠ JSON `null` **不是**字符串:nlohmann 的 value("code", std::string()) 会抛
// type_error.302 —— 旧实现就是被这个异常推到 catch 里、把**整段原始 JSON** 当成了
// 用户可见文案。这里按类型判定:null / 缺失 / 非字符串一律给空串(= 服务端没有给出
// 机器码),调用方据此走"不可分类"的分支。全函数不抛异常。
inline std::string aiErrorCodeFromBody(const std::string& body)
{
    const nlohmann::json doc = nlohmann::json::parse(body, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        return std::string();
    }
    const auto err = doc.find("error");
    if (err == doc.end() || !err->is_object()) {
        return std::string();
    }
    const auto code = err->find("code");
    if (code == err->end() || !code->is_string()) {
        return std::string(); // JSON null 落在这里(不抛异常)
    }
    return code->get<std::string>();
}

// 错误体里的**原始**可读细节(只允许进日志,绝不允许进用户可见文案)。
inline std::string aiErrorMessageFromBody(const std::string& body)
{
    const nlohmann::json doc = nlohmann::json::parse(body, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        return std::string();
    }
    const auto err = doc.find("error");
    if (err == doc.end()) {
        return std::string();
    }
    if (!err->is_object()) {
        return err->is_string() ? err->get<std::string>() : err->dump();
    }
    const auto msg = err->find("message");
    return (msg != err->end() && msg->is_string()) ? msg->get<std::string>() : std::string();
}

inline std::string aiFailureCodeFromBody(const std::string& body)
{
    const auto code = aiErrorCodeFromBody(body);
    if (!code.empty()) return code;
    const auto doc = nlohmann::json::parse(body, nullptr, false);
    if (!doc.is_object()) return {};
    const auto err = doc.find("error");
    if (err == doc.end() || !err->is_object()) return {};
    const auto type = err->find("type");
    if (type == err->end() || !type->is_string()) return {};
    // Recognize standard envelope types for user feedback, without changing
    // the gateway code:null 5xx retry classification above.
    return type->get<std::string>();
}

// 体里是否**明确**带着"额度用完"(机器码或裸文本:有些中间层会把 JSON 包络换成
// 纯文本透传,所以两条都扫)。
inline bool aiBodySaysQuotaExhausted(const std::string& body)
{
    const std::string code = aiErrorCodeFromBody(body);
    if (code == "insufficient_balance" || code == "insufficient_quota") {
        return true;
    }
    const auto doc = nlohmann::json::parse(body, nullptr, false);
    if (doc.is_object()) {
        const auto err = doc.find("error");
        if (err == doc.end() || !err->is_object()) return false;
        const auto type = err->find("type");
        return type != err->end() && type->is_string()
            && *type == "insufficient_quota";
    }
    return body.find("insufficient_balance") != std::string::npos;
}

// **失败分类的唯一实现**(纯函数)。httpStatus == 0 = 没拿到响应。
inline AiHttpFailure classifyAiHttpFailure(int httpStatus, const std::string& body)
{
    if (httpStatus == 0) {
        return AiHttpFailure::NetworkUnreachable;
    }
    // 额度用完优先于"5xx 分类":402 与 insufficient_balance 都是确定状态。
    if (httpStatus == 402) {
        return AiHttpFailure::QuotaExhausted;
    }
    // A normal answer can discuss quota error names. Only an actual error
    // envelope (or an unsuccessful plain response) may signal exhaustion.
    if (aiBodySaysQuotaExhausted(body)
        && (httpStatus < 200 || httpStatus >= 300
            || [&body]() {
                const auto doc = nlohmann::json::parse(body, nullptr, false);
                return doc.is_object() && doc.contains("error") && !doc["error"].is_null();
            }())) {
        return AiHttpFailure::QuotaExhausted;
    }
    if (httpStatus >= 200 && httpStatus < 300) {
        return AiHttpFailure::Ok;
    }
    const auto code = aiErrorCodeFromBody(body);
    if (code == "invalid_api_key" || code == "authentication_error"
        || code == "permission_denied" || code == "model_not_found"
        || code == "model_not_available" || code == "context_length_exceeded"
        || code == "max_context_length_exceeded" || code == "invalid_request"
        || code == "invalid_request_error") {
        return AiHttpFailure::ClientError; // A proxy may wrap these in 5xx.
    }
    if (httpStatus >= 500) {
        // 关键分支:掩码 500(code:null)必须落到 BackendUnavailable ——
        // 它**不是**可重试到 30 分钟的抖动。
        return aiErrorCodeFromBody(body).empty() ? AiHttpFailure::BackendUnavailable
                                                 : AiHttpFailure::RetryableFail;
    }
    // ★ 429 **先看机器码**(必须在 4xx 兜底之前):同一状态码下的两种东西天差地别 ——
    //   带 concurrency_limit_exceeded 的是"公共额度满了,你在排队"(进度),其余 429
    //   (例如裸 HTML 的错误页/别家的限流)仍旧是 ClientError(失败)。缺了这条,
    //   排队会被渲染成「请求过于频繁」并把一次正常请求说成用户在刷接口。
    if (httpStatus == 429
        && aiErrorCodeFromBody(body) == kAiCodeConcurrencyLimitExceeded) {
        return AiHttpFailure::Queued;
    }
    return AiHttpFailure::ClientError;
}

// 机器码 → **本地化文案的 key**(返回值一律是词条表里的中文原文,调用方用 trs()
// 取当前语言)。为什么要有这张表:服务端原文是自由文本(可能含内部细节、甚至整段
// JSON),必须映射之后才允许出现在界面上;原始细节只进日志。
inline const char* aiUserMessageKeyForApiCode(const std::string& code)
{
    if (code == "invalid_request_error" || code == "invalid_request") {
        return "AI 请求被服务端拒绝(请求参数不被接受),请重试或换一种问法。";
    }
    // ★ 排队(公共池席位满了)是**进度状态**,不是"请求过于频繁"。
    //   必须排在 rate_limit_exceeded 之前?不必 —— 两者是**不同的**机器码,
    //   网关的并发闸门给的就是 concurrency_limit_exceeded(PLAN §3 B)。
    if (code == kAiCodeConcurrencyLimitExceeded) {
        return kAiQueuedText;
    }
    if (code == "rate_limit_exceeded" || code == "rate_limit") {
        return "AI 服务请求过于频繁(已被限流),请稍后重试。";
    }
    if (code == "authentication_error" || code == "invalid_api_key") {
        return "AI 服务凭据无效,请重新登录 CCGSL 通行证后重试。";
    }
    if (code == "insufficient_balance") {
        return kAiQuotaExhaustedText; // 与 402 分支同一个常量(不另抄一份)
    }
    if (code == "model_not_found") {
        return "AI 服务当前的模型不可用,请稍后重试。";
    }
    return "AI 服务返回了无法识别的错误(详细原因已写入日志),请稍后重试。";
}

// Status and channel are required when a proxy returns HTML/plain text or the
// provider uses a different error schema. Provider prose is never user copy.
inline const char* aiUserMessageKeyForApiFailure(const std::string& code, int status,
                                               bool officialChannel)
{
    if (status == 401 || code == "authentication_error" || code == "invalid_api_key") {
        return officialChannel
            ? "AI 服务凭据无效,请重新登录 CCGSL 通行证后重试。"
            : "API Key 无效或已过期，请在设置中检查自定义服务商的 Key。";
    }
    if (status == 402 || code == "insufficient_balance" || code == "insufficient_quota") {
        return officialChannel ? kAiQuotaExhaustedText
            : "自定义 AI 服务商的余额或额度不足，请检查该服务商账户。";
    }
    if (status == 403 || code == "permission_denied") {
        return officialChannel ? "官方 AI 服务暂时拒绝访问，请稍后重试。"
            : "自定义 AI 服务商拒绝访问，请检查 Key 权限和模型授权。";
    }
    if (code == "context_length_exceeded" || code == "max_context_length_exceeded"
        || status == 413) {
        return "对话内容过长，请新建对话后重试。";
    }
    if (status == 404 || code == "model_not_found" || code == "model_not_available") {
        return officialChannel ? "官方 AI 模型暂时不可用，请稍后重试。"
            : "找不到 AI 接口或模型，请检查设置中的 API 地址和模型名称。";
    }
    if (code == kAiCodeConcurrencyLimitExceeded) return kAiQueuedText;
    if (status == 429 || code == "rate_limit_exceeded" || code == "rate_limit") {
        return "AI 服务请求过于频繁(已被限流),请稍后重试。";
    }
    if (code == "invalid_request" || code == "invalid_request_error") {
        return "AI 服务不接受本次请求，请检查模型是否支持对话和工具调用。";
    }
    if (status >= 500) {
        return officialChannel ? kAiBackendUnavailableText
            : "自定义 AI 服务商暂时不可用，请稍后重试。";
    }
    if (status == 0) {
        return officialChannel ? kAiNetworkUnreachableText
            : "无法连接自定义 AI 服务商，请检查网络、API 地址和端口。";
    }
    if (status == 400 || status == 422 || code == "invalid_request"
        || code == "invalid_request_error") {
        return "AI 服务不接受本次请求，请检查模型是否支持对话和工具调用。";
    }
    return "AI 服务返回异常，请稍后重试或检查服务商设置。";
}

inline bool aiToolCallsMayExecute(bool complete, bool parseOk, const std::string& finish)
{
    // A length/content-filter stop may leave syntactically valid but incomplete
    // arguments. Empty finish is accepted only after a complete [DONE] response.
    return complete && parseOk && (finish.empty() || finish == "stop" || finish == "tool_calls");
}

// ---------------------------------------------------------------------------
// 402 之后的动作(**纯函数**:可在 macOS 上单编单跑,不需要 Windows)
//
// 为什么要有这条判据:公共池的 Key 是**每天轮换**的(PLAN §2)——客户端手里那份
// 昨天的 Key 今天第一次请求会拿到 402 `insufficient_balance`。旧实现把 402 当
// **终态**(「您的试用额度用完…」)并且从不重试,于是"跨天"在用户眼里就是
// "你的额度用完了"(而那个文案对没有账号的人根本不成立)。
// 新语义:**官方通道 + 这次对话还没重取过凭据 ⇒ 重取一次再发一次**;此外一律终态。
//   · 上限是**每次对话一次**(不是每轮一次):把"重取"放在轮次里会让一个长对话
//     反复重取(那是我方服务端的请求风暴),而轮换一天只发生一次;
//   · 转成纯函数是为了能在本机把"恰好一次、绝不循环"这件事**跑**出来 ——
//     写在 if 里就只能靠读代码。
// ---------------------------------------------------------------------------
enum class AiQuotaRecovery {
    Terminal = 0,     // 不重试:按匿名/账号给各自的终态文案
    RefetchAndRetry,  // 重取凭据 + 原样再发一次(**恰好一次**)
};

inline AiQuotaRecovery aiQuotaRecoveryFor(bool officialChannel, bool alreadyRefetched)
{
    if (!officialChannel) {
        return AiQuotaRecovery::Terminal; // 自有服务商的 402 = 他自己的账号没钱,替他重试没意义
    }
    return alreadyRefetched ? AiQuotaRecovery::Terminal : AiQuotaRecovery::RefetchAndRetry;
}

// 402 走到终态时的文案(**唯一一份选择**):
//   · 有账号(账号凭据)⇒ 产品定稿那一句,逐字节不变;
//   · 匿名(公共池凭据)⇒ 匿名那句(「今天的公共体验额度已经用完(多人共享…)」),
//     **绝不**对没有账号的人说「请自行配置api以继续使用Agent」(R19)。
inline const char* aiQuotaTerminalTextFor(bool anonymousCredential)
{
    return anonymousCredential ? ai::kAiAnonPoolExhaustedText : kAiQuotaExhaustedText;
}

// ---------------------------------------------------------------------------
// 自家域名 / 已下线地址的判据(**纯函数**)。
// 为什么**不**把退役域名写成字面量:① 退役门禁 L1-HOST-MUST-DISAPPEAR 禁止源码里
// 出现它(连"用来比较"也不算例外,allowlist 只收 comment/doc);② 写死只挡一个名字,
// 下一次换域就复活(H1 的教训)。改用**形态判据**:自家域名 + 不是当前官方地址
// ⇒ 那就是一个已经下线的自家部署地址(旧官方 AI 域正是这种形态)。
// 用户自己的第三方服务商(api.deepseek.com 等)不落在自家域名尾上 ⇒ **不受影响**,
// 所以"额度用尽后自己配一个 API"的逃生口完好。
// ---------------------------------------------------------------------------
inline char aiLowerAscii(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
}

// 从 URL 取 host(小写;去 scheme/userinfo/路径/端口)。取不出来 ⇒ 空串。
// 与 core/CCGSLConfigManager 的那份同类裁剪**同口径**,但这里必须纯函数(可单跑),
// 而且日志侧也复用它(单实现)。
inline std::string aiHostOfUrl(const std::string& url)
{
    std::string rest = url;
    const size_t scheme = rest.find("://");
    if (scheme != std::string::npos) {
        rest = rest.substr(scheme + 3);
    }
    const size_t cut = rest.find_first_of("/?#");
    if (cut != std::string::npos) {
        rest = rest.substr(0, cut);
    }
    const size_t at = rest.rfind('@'); // userinfo:按最后一个 '@' 切
    if (at != std::string::npos) {
        rest = rest.substr(at + 1);
    }
    if (!rest.empty() && rest.front() == '[') { // IPv6 字面量
        const size_t close = rest.find(']');
        rest = (close == std::string::npos) ? std::string() : rest.substr(0, close + 1);
    } else {
        const size_t colon = rest.find(':');
        if (colon != std::string::npos && colon == rest.rfind(':')) {
            rest = rest.substr(0, colon);
        }
    }
    for (size_t i = 0; i < rest.size(); ++i) {
        rest[i] = aiLowerAscii(rest[i]);
    }
    return rest;
}

// 官方域名的**后缀尾**(从部署常量推导:去掉第一个标签)。
inline std::string aiOfficialDomainTail()
{
    const std::string host = aiHostOfUrl(std::string(kOfficialAiBaseUrl));
    const size_t dot = host.find('.');
    return (dot == std::string::npos) ? std::string() : host.substr(dot);
}

// 「这是不是**我们自己的域名**」(与官方基址同尾)。
inline bool aiHostIsOwnDeployment(const std::string& host)
{
    const std::string tail = aiOfficialDomainTail();
    if (host.empty() || tail.empty() || host.size() <= tail.size()) {
        return false;
    }
    return host.compare(host.size() - tail.size(), tail.size(), tail) == 0;
}

// 「这是一个**已下线的自家部署地址**吗」:自家域名 且 不是当前官方地址。
inline bool aiAddressIsObsoleteOwnDeployment(const std::string& url,
                                            const std::string& currentOfficialUrl)
{
    const std::string host = aiHostOfUrl(url);
    if (!aiHostIsOwnDeployment(host)) {
        return false; // 不是自家域名 ⇒ 用户自己的服务商,一律保留
    }
    const std::string cur = aiHostOfUrl(currentOfficialUrl);
    return cur.empty() || host != cur;
}

// 旧**内部**凭据的形态指纹(不含任何退役字面量):
//   · 含 ':' —— OpenAI 兼容服务商的 Bearer 凭据是**单段令牌**(不含 ':');旧内部
//     推理服务用的是 `id:secret` 这种两段形状;
//   · 长度 8..128(排除手抖粘进来的半截东西);
//   · 不含空白(粘错的整行配置/日志会带空白)。
// ⚠ 调用方只在"地址为空"这种"根本没有第三方服务商指向"的情况下才允许据此清理
//   (见 migrateLegacyAiSettings):有明确第三方地址时,`user:pass` 形状可能是用户
//   自己的网关凭据,绝不能动。
inline bool aiLooksLikeLegacyInternalCredential(const std::string& key)
{
    if (key.size() < 8 || key.size() > 128) {
        return false;
    }
    if (key.find(':') == std::string::npos) {
        return false;
    }
    for (size_t i = 0; i < key.size(); ++i) {
        const char c = key[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// 存量 AI 配置一次性迁移(启动早期调用;幂等)。返回"有没有真的改过"给 UI 提示用。
// 场景:老装机的 CCGSL_Config.json 里 AiDirect.baseUrl 存着**已下线的旧官方地址**
// (或 AiDirect.apiKey 存着旧官方通道的内部凭据),而 AiDirect.apiKey 非空会让
// resolveAiEndpoint() 走"自有服务商"分支、**逐字采用**那个地址 ⇒ 升级到新版后
// 每一次对话都打向已下线的旧后端,且**所有静态检查都看不见**(源码里没有那个字面量,
// 值在用户的配置文件里)。
// 语义:
//   · 地址是"已下线的自家地址" ⇒ 清空 baseUrl + 清空 apiKey + 模型复位为自有通道默认值。
//     baseUrl 清空 = 回到官方通道(apiKey 为空就是官方通道的语义);apiKey 一起清空
//     是因为**凭据离开它的主机毫无意义**,而旧官方通道的共享 Key 正是这样被粘进来的;
//     模型复位:留着旧值会在用户下次填自己的地址时代入一个属于旧后端的模型名。
//   · 地址为空 + 凭据形态是旧内部凭据 ⇒ 只清凭据(否则它会被发往自有通道的兜底地址)。
//   · 用户自己的第三方地址 ⇒ **一律不动**(额度用尽后的唯一出路,任务明确要求保留)。
// ---------------------------------------------------------------------------
struct AiLegacyMigrationResult {
    bool changed = false;                 // 有没有真的改过配置(UI 据此**只提示一次**)
    bool obsoleteAddressCleared = false;  // 清掉的是"已下线的自家地址(+ 绑定凭据)"
    bool legacyCredentialCleared = false; // 只清掉了一个"旧内部形状"的凭据
};
AiLegacyMigrationResult migrateLegacyAiSettings();
// 取走迁移结果(只交出一次;主窗口就绪后用它弹一次性提示)。
AiLegacyMigrationResult takeAiLegacyMigrationResult();

// 编译期负对照:旧官方通道的**编译期共享 Key 常量**名字(kOfficialAiApiKey)已经
// 整行删除。下面用一个**同名的不完整类型**把它占住 —— 谁若把同名变量/常量加回来,
// 编译器立刻报 "redeclared as different kind of symbol";而"把不完整类型当值用"在
// 语法上不可能。于是"官方通道没有编译期共享凭据"这件事由编译器保证,不靠 grep。
struct kOfficialAiApiKey;

} // namespace ccgsl
