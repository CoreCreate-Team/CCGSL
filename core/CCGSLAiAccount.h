/*
 * CCGSL - CoreCreateGameServerLauncher
 * 官方 AI 服务凭据:登录通行证后由服务端下发,**每用户一把**,不再有编译期共享 Key。
 *
 * 需求背景(为什么这个文件存在):
 *   官方 AI 服务从旧的共享服务(编译期常量 baseUrl + 一把提交进仓库的共享 Key)
 *   换成新的 deepseek-gateway 实例。新实例**按用户**发虚拟 Key(每人赠送 ¥10),
 *   所以客户端不能再"编译期就知道怎么连"——必须:
 *     ① 通行证登录 → 拿到云存档 bearer(已有,core/CCGSLCloudAccount.h);
 *     ② 用该 bearer 调账号站的一条接口换 AI 凭据(本文件 fetchAiCredential);
 *     ③ DPAPI 落盘缓存(本文件 load/save/clearAiAccount);
 *     ④ 对话时从缓存里取 baseUrl/model/virtualKey(core/CCGSLLocalAgent.cpp)。
 *   **用户全程不需要填任何服务器地址**——地址是服务端下发的(与云存档"地址入口
 *   从用户界面移除"同一口径:官方基础设施 = 编译期兜底 + 服务端下发)。
 *
 * 存储(照 core/CCGSLCloudAccount.cpp 的同构做法,独立文件 ai_account.bin):
 *   路径 dataPath("CCGSL/ai_account.bin");内容 = 8 字节头(版本+长度)+
 *   CryptProtectData 密文。**明文 virtualKey 在磁盘上不存在**;整个结构一起加密
 *   (userId/baseUrl/model 也是账号级信息,一个 blob 谁都不用逐字段判断)。
 *   坏文件/换用户/换机器 ⇒ 解不开 ⇒ 返回空结构并删掉坏文件(永不抛异常)。
 *
 * 安全边界(**绝不允许**):
 *   - 凭据**绝不写日志**(连长度/前缀都不写);日志只允许写 userId 与百分比;
 *   - 凭据**绝不进 CCGSL_Config.json** —— 本机任意 MCP 客户端可以通过
 *     ccgsl.get_launcher_settings 读到整份配置(core/CCGSLMcpServerToolsLauncher.cpp),
 *     所以它只走 DPAPI 独立文件;
 *   - 凭据**绝不进 URL**(只进 Authorization 头,由 CCGSLLocalAgent 负责)。
 */

#pragma once

#include <string>

namespace ccgsl {
namespace ai {

// ---------------------------------------------------------------------------
// 服务端契约(唯一一处声明)
//
// 服务端那一半由账号站 BFF 实现(方案:CCGSL-cloudsave-evidence/gateway-integration-plan/
// PLAN.md §2.2 第 ⑦ 步 + §4.2)。**这里的字符串就是契约本身**:服务端改字段名 ⇒
// 只改这一段,不许在解析处散落字面量(散落了就一定会漏一处,而漏掉的那处表现为
// "登录了但没有 AI 凭据"这种最难查的症状)。
//
// 调用形态:
//   POST https://<account 域>/api/ai/credential      ← 路径**不在** /api/v1/ 之下
//   Authorization: Bearer <云存档 token>             ← 与云存档同一个令牌
//   200 { ok, userId, baseUrl, model, virtualKey, grantedYuan, remainingYuan,
//         percentRemaining, exhausted }
//   4xx/5xx { ok:false, error:"<code>" }
// 为什么是 POST:它有"首次开通"这一副作用,POST 才不会被任何预取/缓存碰到。
// ---------------------------------------------------------------------------
namespace wire {

inline constexpr const char* kCredentialPath = "/api/ai/credential";

// 匿名(免登录)凭据路径 —— 需求「用户可以不登陆ccgsl通行证即可享受ai」的服务端入口。
// ⚠ 这条请求**不带任何 Authorization 头**(没有通行证也要能拿到凭据;带了才是缺陷:
//   服务端会把"自带 bearer 的匿名请求"当成账号路径,于是免登录永远拿不到池子 Key)。
inline constexpr const char* kAnonCredentialPath = "/api/ai/anon-credential";

inline constexpr const char* kOk = "ok";
inline constexpr const char* kUserId = "userId";
inline constexpr const char* kBaseUrl = "baseUrl";
inline constexpr const char* kModel = "model";
inline constexpr const char* kVirtualKey = "virtualKey";
inline constexpr const char* kGrantedYuan = "grantedYuan";
inline constexpr const char* kRemainingYuan = "remainingYuan";
inline constexpr const char* kPercentRemaining = "percentRemaining";
inline constexpr const char* kExhausted = "exhausted";
inline constexpr const char* kError = "error";

// ---- 账号层状态(R19:客户端此前**一个都没解析**)-------------------------------
// 契约见 CCGSL-cloudsave-evidence/anonymous-pool-plan/PLAN.md §3 A/C/E 的 200 包络。
// 为什么必须解析:不解析 ⇒ 一个在**干涸的公共池**上的未登录用户会被显示成
// 「您的试用额度用完，请自行配置api以继续使用Agent」—— 对没有账号的人,这句话既不是
// 事实(他没有"试用额度"),也做不到(他不想/不能配 API)。判定**一律用机器码**
// (anonymous/state/pool/blocked/notice),noticeText 是服务端散文,**永不参与判定**。
inline constexpr const char* kAnonymous = "anonymous";
// `day`:服务端算出来的"今天是哪一天"(Asia/Shanghai,`YYYY-MM-DD`;账号包络里是 null)。
// **客户端只把它当诊断信息**:不做任何跨天推导(时区算术放在服务端一处;客户端只通过
// 402 发现"手上这份凭据已经不认了" —— 判据见 CCGSLLocalAgent.h 的 aiQuotaRecoveryFor)。
inline constexpr const char* kDay = "day";
inline constexpr const char* kState = "state";
inline constexpr const char* kPool = "pool";
inline constexpr const char* kBlocked = "blocked";
inline constexpr const char* kNotice = "notice";
inline constexpr const char* kNoticeText = "noticeText";

// `state` 的取值(机器码)。服务端**冻结契约**:ready | exhausted | service_degraded
inline constexpr const char* kStateReady = "ready";
inline constexpr const char* kStateExhausted = "exhausted";
inline constexpr const char* kStateServiceDegraded = "service_degraded";
// `pool`(**上游池子**的状态,与"这个实体当日还剩多少"是两回事)。冻结契约:
//   ok | low | dry | unknown
// ⚠ `low` 对匿名用户是**静默**的(notice 为 null):不许为它编一条消息。
inline constexpr const char* kPoolOk = "ok";
inline constexpr const char* kPoolLow = "low";
inline constexpr const char* kPoolDry = "dry";
inline constexpr const char* kPoolUnknown = "unknown";
// `notice`(匿名通道 200 包络里)与 `error`(拉取失败)里的机器码。**冻结契约**:
inline constexpr const char* kCodeAnonPoolExhausted = "anon_pool_exhausted";
inline constexpr const char* kCodeAnonPoolDegraded = "anon_pool_degraded";
inline constexpr const char* kCodeAnonDisabled = "anon_disabled";    // 503:免登录体验未开放
inline constexpr const char* kCodeRateLimited = "rate_limited";      // 429:拿凭据太频繁
inline constexpr const char* kCodeAiUnavailable = "ai_unavailable";  // 503:服务不可用
inline constexpr const char* kCodeAiSecretDrift = "ai_secret_drift"; // 503:服务端配置漂移
inline constexpr const char* kCodeUnauthorized = "unauthorized";     // 401:这一路不该出现

} // namespace wire

// ---------------------------------------------------------------------------
// 账号层状态(**纯枚举 + 纯映射**:可在 macOS 上单编单跑)
// ---------------------------------------------------------------------------
enum class AiAccountState {
    Unknown = 0,     // 服务端没给/给的是不认识的码:不许猜,按 Unknown 处理
    Ready,           // state == "ready"
    Exhausted,       // state == "exhausted"(这个实体当日额度用完;匿名 ⇒ 公共额度用完)
    ServiceDegraded, // state == "service_degraded"(上游池子干了;对所有人都不行)
};

enum class AiPoolLevel {
    Unknown = 0,
    Ok,
    Low, // pool == "low":上游**偏低**,但对匿名用户**不产生任何提示**(契约:静默)
    Dry, // pool == "dry":上游池子干了 ⇒ service_degraded
};

inline AiAccountState aiAccountStateFromWire(const std::string& value)
{
    if (value == wire::kStateReady) {
        return AiAccountState::Ready;
    }
    if (value == wire::kStateExhausted) {
        return AiAccountState::Exhausted;
    }
    if (value == wire::kStateServiceDegraded) {
        return AiAccountState::ServiceDegraded;
    }
    return AiAccountState::Unknown;
}

inline AiPoolLevel aiPoolLevelFromWire(const std::string& value)
{
    if (value == wire::kPoolOk) {
        return AiPoolLevel::Ok;
    }
    if (value == wire::kPoolLow) {
        return AiPoolLevel::Low;
    }
    if (value == wire::kPoolDry) {
        return AiPoolLevel::Dry;
    }
    if (value == wire::kPoolUnknown) {
        return AiPoolLevel::Unknown;
    }
    return AiPoolLevel::Unknown; // 不认识的码也当"不知道"(绝不猜成 dry)
}

// ---------------------------------------------------------------------------
// 匿名(未登录)公共池通道的状态 —— UI/会话层据此选文案与动作。
// **全部由机器码派生**,不接受任何散文输入(需求:状态由服务端机器码驱动)。
// ---------------------------------------------------------------------------
enum class AiAnonState {
    NotAnonymous = 0, // 手上不是公共池凭据(账号凭据 / 自有服务商 / 还没有凭据)
    Ready,            // 公共池可用
    PoolExhausted,    // 今天的公共额度用完(可能是**别人**用完的)
    PoolDegraded,     // 上游干涸:所有人都用不了(与这个用户的用量无关)
    // ⚠ 下面三个**必须分得开**(服务端把免登录默认关闭:NUXT_AI_ANON_ENABLED 默认 off):
    //   · Disabled    = 这条入口**没开**(anon_disabled):重试再多次也一样,话要这么说;
    //   · Unavailable = 服务**暂时不可用**(ai_unavailable / ai_secret_drift / 未知 5xx):
    //                   过一会儿会好,话要这么说;
    //   · Throttled   = 拿凭据**太频繁**(rate_limited):等一会儿再来。
    Disabled,         // 免登录体验未开放(error code: anon_disabled)
    Unavailable,      // 官方 AI 服务暂时不可用(ai_unavailable / ai_secret_drift …)
    Throttled,        // 拿免登录凭据太频繁(rate_limited)
};

// 从"拉取凭据失败"的服务端机器码派生状态(HTTP 状态码只用来区分"没拿到响应")。
inline AiAnonState aiAnonStateForCredentialErrorCode(const std::string& code, int httpStatus)
{
    if (code == wire::kCodeAnonDisabled) {
        return AiAnonState::Disabled; // 入口没开(服务端默认就是这个状态)
    }
    if (code == wire::kCodeAiUnavailable || code == wire::kCodeAiSecretDrift
        || code == wire::kCodeUnauthorized) {
        return AiAnonState::Unavailable; // 服务不可用 / 服务端配置漂移 / 不该出现的 401
    }
    if (code == wire::kCodeRateLimited) {
        return AiAnonState::Throttled; // 拿凭据太频繁:等一会儿
    }
    if (code == wire::kCodeAnonPoolDegraded) {
        return AiAnonState::PoolDegraded;
    }
    if (code == wire::kCodeAnonPoolExhausted) {
        return AiAnonState::PoolExhausted;
    }
    if (httpStatus == 0) {
        return AiAnonState::NotAnonymous; // 网络不通:不是匿名通道的状态,别假装知道
    }
    // 拿到了响应但机器码不认识 ⇒ 服务端那一侧出了问题(不许猜成"未开放",更不许猜成
    // "你的额度用完了")。这与"网络不通"是两种话。
    if (httpStatus >= 400) {
        return AiAnonState::Unavailable;
    }
    return AiAnonState::NotAnonymous;
}

// 一份"这台机器上这个用户"的 AI 凭据缓存。字段与 §4.2 的响应契约一一对应。
//
// ⚠ 同一份结构承载**两种**凭据(账号的 / 公共池的),靠 `anonymous` 分辨 ——
//   不分成两个结构,是因为额度条、百分比、状态文案全都按同一组字段渲染;分成两个
//   结构会让每个消费者都写一遍"这是哪一种"的分支,而那正是 R19 那类漏字段缺陷的温床。
struct AiAccount {
    std::string virtualKey;  // 网关虚拟 Key(Authorization: Bearer <它>)—— 绝不写日志
    std::string baseUrl;     // 服务端下发;空则用 core/CCGSLLocalAgent.h 的兜底常量
    std::string model;       // 服务端下发;空则用兜底常量
    std::string userId;      // 服务端下发(用于"换用户必换 Key"的日志断言)
    double grantedYuan = 0.0;   // 赠送额(仅参与百分比计算,**不显示给用户**)
    double remainingYuan = 0.0; // 剩余额(仅参与百分比计算,**不显示给用户**)
    int percentRemaining = 0;   // 0..100,进度条直接用它
    bool exhausted = false;     // remainingYuan <= 0:额度用完(UI 要有独立长相)
    long long fetchedAtMs = 0;  // 拉取时刻(仅诊断用;不参与任何鉴权决策)
    // ---- 账号层状态(R19:这些字段此前客户端一个都不解析)-------------------
    // anonymous=true ⇒ 这条凭据是**公共池**的(多人共享、每天一份、最多 2 人同时用),
    // 不是这个用户账号的。凭据**落盘时按文件定死**(账号文件里恒 false、匿名文件里
    // 恒 true)⇒ 池子凭据永远不可能被读成账号凭据("换用户必换 Key"的不变量)。
    bool anonymous = false;
    AiAccountState state = AiAccountState::Unknown; // 服务端 state(机器码)
    bool blocked = false;                          // 服务端 blocked(上游干涸时为 true)
    AiPoolLevel pool = AiPoolLevel::Unknown;       // 服务端 pool(机器码)
    std::string notice;    // 服务端 notice **机器码**(anon_pool_exhausted / anon_pool_degraded…)
    // 服务端算出来的"今天"(Asia/Shanghai,YYYY-MM-DD;账号包络里是 null ⇒ 空串)。
    // **只用于日志/诊断**:客户端不做跨天推导(见 wire::kDay 的说明)。
    std::string day;
    // 说明:契约里还有一个 noticeText(散文本地化句子)。**故意不解析**:状态一律由
    // 机器码判定,散文只会在服务端改文案时让客户端跟着错(需求:机器码驱动)。
};

struct AiCredentialResult {
    bool ok = false;
    int status = 0; // HTTP 状态码;0 = 没拿到响应(断网/超时)
    AiAccount account;
    std::string error; // 可读中文(永不包含凭据)
    // 服务端的**机器码**(error 字段;如 ai_unavailable / anon_pool_exhausted)。
    // 只允许用来选状态/文案,**绝不允许**直接显示给用户(它是内部码)。
    std::string errorCode;
};

// "这台机器上有哪几种凭据"—— 判登录引导/额度条形态的**唯一输入**(一次读两个文件)。
struct AiCredentialPresence {
    bool account = false;   // ai_account.bin(通行证账号的凭据)
    bool anonymous = false; // ai_account_anon.bin(免登录的公共池凭据)
};

// 读不出/解不开/被改过 ⇒ 返回空结构并清掉坏文件(永不抛异常)。
AiAccount loadAiAccount();

// 原子写(临时文件 + 改名);virtualKey 为空 ⇒ 返回 false(不落"空凭据")。
bool saveAiAccount(const AiAccount& account);

// 删本地密文(不存在也算成功 —— 幂等)。登出通行证时调用。
bool clearAiAccount();

// ---- 匿名(公共池)凭据:一份**独立**的 DPAPI 文件 -----------------------------
// 需求「用户可以不登陆ccgsl通行证即可享受ai,未登陆的用户共用未登陆用户池额度」。
// 为什么必须是独立文件(而不是复用 ai_account.bin):
//   · 登出会 clearAiAccount()(core/CCGSLAuthClient.cpp 的两处)—— 共用文件 ⇒
//     登出把"免登录体验"也一起删了,下次未登录还得重新拉;
//   · "换用户必换 Key"的不变量要求账号文件里**只有**账号凭据:池子 Key 混进同一个
//     文件后,换个人登录仍可能读到它,而它是**所有人共用**的(不是隐私,但会让
//     "登录后用账号额度"这条承诺变成假的)。
AiAccount loadAnonAiAccount();
bool saveAnonAiAccount(const AiAccount& account); // 落盘时强制 anonymous=true
bool clearAnonAiAccount();

// 本机是否持有可用的 AI 凭据(virtualKey 非空)。**两个文件任一**都算就绪
// (需求:未登录也要能用官方 AI ⇒ "就绪"不能再等于"登录过")。
bool isAiAccountReady();

// 当前**生效**的凭据:账号凭据优先,没有账号凭据时才回退到公共池凭据。
// 这是"对话到底用哪把 Key"的**唯一判据**(resolveAiEndpoint / 额度条 / 配置页共用)。
// 回退不设"已登录"闸门:登录后每一次**成功**的账号凭据都会清掉匿名 blob,
// 所以"登录了却仍在用池子"只可能发生在账号凭据这一次没取到的那一小段窗口里 ——
// 那时用池子把 AI 续上,比让用户对着"凭据没取到"发愣更符合需求。
AiAccount loadEffectiveAiAccount();

// 两个文件各自的持有情况(登录引导/额度条形态的唯一输入;一次读两个文件)。
AiCredentialPresence aiCredentialPresence();

// ---------------------------------------------------------------------------
// 「官方通道要不要引导用户去登录」的**唯一判据**(纯函数)。
//
// 需求原话「登陆页面在ai开服页面也可以弹窗提示登陆,不用去云存档(且一次登陆,
// 云存档/ai公用)」+ 新一轮「用户可以不登陆ccgsl通行证即可享受ai…登陆后即可不受限制」。
// 这条判据回答的**不是**"能不能用",而是"**该不该**在 AI 开服页给登录入口"。
// 四个状态必须分得开:
//   · None              —— 没有什么要引导的:走自有服务商,或**账号凭据已就绪**
//                          (含额度用尽:那是另一个独立状态,判据是 aiQuotaExhausted,
//                          而它要求 virtualKey 非空 ⇒ 永远不会掉进登录引导里);
//   · Anonymous         —— **未登录但公共池凭据就绪**:这是一个**工作状态**(能用!),
//                          不弹窗、不拦发送,只在顶部显示"升级为账号额度"的**可选**入口。
//                          上一版的 NotLoggedIn 在这里是"挡住"的意思,现在不是了 ——
//                          这一行就是需求「不登陆即可享受 ai」在客户端的落点;
//   · CredentialMissing —— **已登录**但账号凭据没取到(账号层不可达 / 服务退化 / 首次
//                          下发失败):再登录一次解决不了它 ⇒ 给「重试获取」,**不是**登录;
//   · Upgrade           —— 未登录**且**连公共池凭据都还没拿到:给登录入口(它同时是
//                          升级路径;免登录凭据的获取由 ensureOfficialAiCredentialNow()
//                          负责,UI 不把这条说成"必须先登录")。
//
// **故意定义在头里(inline)**:它是纯布尔算术、不碰平台 API/不读盘,于是可以在 macOS 上
// 用 clang 直接编 + 跑(scripts/pure_logic_ai_login_state_test.cpp 覆盖全部 16 种组合),
// 不需要 Windows 构建机。别把它挪进 .cpp —— 那样它就只能在真机上验。
// ---------------------------------------------------------------------------
enum class AiLoginNeed {
    None = 0,
    Anonymous = 1,          // 公共池在用:能用 + 显示"升级为账号额度"(不拦任何东西)
    CredentialMissing = 2,  // 已登录、账号凭据没取到 ⇒ 「重试获取」
    Upgrade = 3,            // 未登录且无凭据 ⇒ 登录入口(= 升级,不是门)
};

inline AiLoginNeed aiLoginNeedOf(bool usingOfficialServer, bool accountCredentialReady,
                                 bool anonymousCredentialReady, bool passportLoggedIn)
{
    if (!usingOfficialServer) {
        return AiLoginNeed::None; // 自有服务商:官方登录与它无关
    }
    if (accountCredentialReady) {
        return AiLoginNeed::None; // 账号凭据已就绪(额度是否用尽是另一条判据)
    }
    if (passportLoggedIn) {
        return AiLoginNeed::CredentialMissing; // 已登录:要的是重取凭据,不是再登录一次
    }
    return anonymousCredentialReady ? AiLoginNeed::Anonymous : AiLoginNeed::Upgrade;
}

// 「这个状态是不是**已经能用**」:能用 ⇒ 发送路径**不许**拦、不许弹"需要登录"窗。
// None(自有服务商 / 账号凭据就绪)与 Anonymous(公共池可用)都是能用的状态。
// 需求「用户可以不登陆ccgsl通行证即可享受ai」在这一行上变成可判定的:
// **Anonymous 是工作状态,不是被挡住的状态**。
inline bool aiLoginNeedIsWorkingState(AiLoginNeed need)
{
    return need == AiLoginNeed::None || need == AiLoginNeed::Anonymous;
}

// ---------------------------------------------------------------------------
// 拉取凭据
// ---------------------------------------------------------------------------
// 账号凭据(走既有 cloud::apiRequest + EndpointBase::Account,复用同一套超时/错误映射;
// **绝不抛异常**)。bearerToken 为空时**一个字节都不发**,直接给可读错误。
AiCredentialResult fetchAiCredential(const std::string& bearerToken);

// 匿名凭据:POST wire::kAnonCredentialPath,**不带任何凭据头**(没有通行证也能拿)。
// 这是需求「不登陆即可享受 ai」的服务端入口;失败时 result.errorCode 里是服务端的
// **机器码**(ai_unavailable / anon_pool_exhausted / anon_pool_degraded…)。
AiCredentialResult fetchAnonAiCredential();

// 便捷:已登录通行证则**同步**拉取并落盘(**阻塞**;只在 worker 线程里调)。
// 未登录 ⇒ 不发任何请求、直接返回 false(调用方据此保持"未开通"形态)。
// 返回 true = 本地凭据已更新。**绝不抛异常**。
bool refreshAiCredentialNow();

// 匿名凭据:同步拉取 + 落盘(阻塞;只在 worker 线程里调)。返回**完整结果**
// (调用方要 errorCode 才能把 ai_unavailable / anon_pool_exhausted 说清楚)。
AiCredentialResult refreshAnonAiCredentialNow();

// 「官方通道现在尽力弄到一份能用的凭据」——UI 与会话层的**唯一入口**(阻塞,worker)。
//   · 已经有生效凭据 ⇒ **一个字节都不发**,直接 ok(不许把它变成"每次刷新都发请求");
//   · 已登录 ⇒ 拉账号凭据(需求「登陆后是每天一个账户10元」);这一次没取到 ⇒ 退回
//     公共池把 AI 续上(界面会如实显示"你正在用公共额度 + 重试获取");
//   · 未登录 ⇒ 拉公共池凭据(需求「不登陆即可享受 ai」的落地点)。
// refreshAnonymousAlways = 页面进入时的**公共池保鲜**:池子 Key 每天轮换,手上这份大概率
// 是昨天的 ⇒ 不换新的话,额度条会拿**昨天的余额**说"今天的额度已用完",而用户一个请求都
// 还没发。账号凭据不轮换 ⇒ 不受这个开关影响(已有就不发请求,省一次往返)。
AiCredentialResult ensureOfficialAiCredentialNow(bool refreshAnonymousAlways = false);

// 同上,但丢进 detached worker(页面进入 / 会话准入用;不阻塞调用方)。
// 重复调用是幂等的(内部互斥串行化:后一次不会覆盖前一次更早的响应)。
void refreshAiCredentialAsync();
void refreshAnonAiCredentialAsync();
void ensureOfficialAiCredentialAsync();

// **402 之后的强制重取**(跨天轮换 / 池子当日用尽):不看"本地已有凭据"这个前置,
// 按**当前生效的那一份凭据的模式**重新拉一次(公共池 ⇒ 池子凭据;账号 ⇒ 账号凭据)。
// 与 ensureOfficialAiCredentialNow() 的分工:"尽力弄到一份" vs "手上这份已经不认了"。
// 调用方(agent 循环)只允许调**一次**,由 aiQuotaRecoveryFor() 那条纯判据钉死。
AiCredentialResult refetchOfficialAiCredentialNow();

// 最近一次"匿名凭据获取"的失败态(进程内暂存;成功或没发起过时为 NotAnonymous)。
// 为什么需要它:免登录凭据**拉不到**时本机没有任何凭据可看(文件是空的),页面就只剩
// "正在获取…"一句话 —— 而 ai_unavailable(免登录体验未开放)这种状态必须说出来,
// 否则用户会一直等一个永远不会来的凭据。
AiAnonState aiLastAnonFetchState();

// 剩余额度 → 进度条百分比(0..100)。
// 口径与 ui/Pages/CloudUiHelpers.h 的 cloudPercent() **同源**(clamp 到 0..100、
// 不除零、向下取整),但**语义相反** —— 云存档条画的是"已用",这条画的是"剩余":
//     满格(剩余 >= 赠送)= 100;花完(剩余 <= 0)= 0;赠送额 <= 0(没有额度信息)= 0。
// 为什么不写成 100 - cloudPercent(已用):取整方向会反过来,出现"只剩 1% 却
// 显示满格"。这里直接算剩余比例,上面三条边界提前返回把 0%/100%/除零全钉死。
//
// **故意定义在头里(inline)**:它是纯算术、不碰平台 API,于是可以在 macOS 上用
// clang 直接编 + 跑(scripts/run_pure_logic_ai_quota.sh 的边界用例就是编这个头),
// 不需要 Windows 构建机。别把它挪进 .cpp —— 那样它就只能等真机才能验。
// 「额度用尽」的**唯一判据**(纯函数:可在 macOS 上单编单跑)。
//   · 未开通(没有凭据)**不是**用尽 ⇒ 引导去登录,而不是说"额度用完";
//   · 第一判据是**服务端下发的状态** `exhausted`(契约字段);
//   · 第二判据是服务端给的额度本身(remainingYuan 归零且我们确实知道赠送额);
//   · **绝不**用 percentRemaining(那是取整后的展示量:取整 0% ≠ 真的用尽)。
inline bool aiQuotaExhausted(const AiAccount& a)
{
    if (a.virtualKey.empty()) {
        return false;
    }
    // ⚠ 公共池凭据的"额度用完"**不是**这个用户自己的额度用完:那条产品定稿文案
    // (「…请自行配置api以继续使用Agent」)对**没有账号**的人既不是事实(他没有试用
    // 额度),也不是他做不到的事里最该做的一件。匿名通道的用尽由
    // aiAnonStateOf() == PoolExhausted 单独表达(R19),文案另有四组
    // (见下面的 kAiAnon* 常量)。这一行是本轮 R19 修复的核心。
    if (a.anonymous) {
        return false;
    }
    if (a.exhausted) {
        return true;
    }
    // 服务端显式说了 state=exhausted ⇒ 也算(只有在 bool 与状态码不一致时才会用到这一条;
    // 复制契约的第三种取值,免得"状态说了用完、界面还说充足")。
    if (a.state == AiAccountState::Exhausted) {
        return true;
    }
    return a.grantedYuan > 0.0 && a.remainingYuan <= 0.0;
}

inline int aiPercentRemaining(double grantedYuan, double remainingYuan)
{
    if (!(grantedYuan > 0.0)) {
        return 0; // 没有额度信息(含 NaN):0 —— 既不假装满格,也不除零
    }
    if (!(remainingYuan > 0.0)) {
        return 0; // 花完(含 NaN 与负数)
    }
    if (remainingYuan >= grantedYuan) {
        return 100; // 满格
    }
    return static_cast<int>(remainingYuan * 100.0 / grantedYuan); // 向下取整
}

// ---------------------------------------------------------------------------
// 公共池:状态派生 + **唯一一份**用户可见文案
//
// 需求原话「未登陆的用户共用未登陆用户池额度(每天10元),且设置最高两个人同时使用,
// 别的要排队,登陆后即可不受限制」。「共用」这个词有两个直接后果,文案必须说出来:
//   ① 额度**可能被别人用掉** ⇒ 用尽时不许暗示"是你花的";
//   ② 上游干涸时**所有人都用不了**,登录也一样 ⇒ 不许把"去登录"说成能解决。
//
// 文案口径(与 core/CCGSLLocalAgent.h 的 kAiQuotaExhaustedText 同一套办法):
//   · 中文原文就是词条 key(core/CCGSLI18nDict.cpp 里 zh_CN = 原文,en_US = 译文);
//   · 每句**全局只有一份定义**(就是下面这些常量),代码里不许再抄字符串;
//   · 额度条铁律「只画条、不显示任何数字」:下面提到 ¥10 的两句只出现在**升级引导**
//     (登录后能领多少是产品事实),额度条与"用尽"句里**不出现任何金额**。
// ---------------------------------------------------------------------------
inline constexpr const char* kAiAnonPoolBarLabel =
    "公共体验额度(多人共享):所有人共用同一份额度,别人在用时会变少;"
    "最多 2 人同时使用,其他人排队。";
inline constexpr const char* kAiAnonUpgradeButton = "登录后每天领 ¥10,且不限并发";
inline constexpr const char* kAiAnonPoolExhaustedText =
    "今天的公共体验额度已用完(多人共享,可能被别人用完)。"
    "登录 CCGSL 通行证后,每个账号每天有自己的额度,且不受并发限制;"
    "公共额度每天 00:00 重置。";
inline constexpr const char* kAiAnonPoolDegradedText =
    "官方 AI 服务当前额度不足,暂时无法使用(与您本人无关,所有人都一样)。"
    "请稍后重试,或登录使用属于你自己的额度。";
inline constexpr const char* kAiAnonDisabledText =
    "官方 AI 服务的免登录体验当前未开放。"
    "登录 CCGSL 通行证后即可继续使用官方 AI 服务;"
    "也可以在「设置 → AI 服务器助手」填写自己的 OpenAI 兼容服务。";
inline constexpr const char* kAiAnonUnavailableText =
    "官方 AI 服务暂时不可用(服务端暂时出了问题),请稍后重试;"
    "也可以登录 CCGSL 通行证或改用自己配置的 OpenAI 兼容服务。";
inline constexpr const char* kAiAnonThrottledText =
    "获取免登录体验凭据太频繁了,请稍等一会儿再试。";
inline constexpr const char* kAiAnonPreparingText =
    "正在获取官方 AI 服务的免登录体验凭据,请稍候再发送一次。";

// 匿名通道的**失败态** ⇒ 文案 key(词条表里的中文原文);没有失败文案时返回空串
// (空串是"这话不存在",调用方不该把它当文案显示;绝不用 nullptr:那会逼出第二份判空)。
inline const char* aiAnonFailureKeyForState(AiAnonState state)
{
    switch (state) {
    case AiAnonState::PoolExhausted:
        return kAiAnonPoolExhaustedText;
    case AiAnonState::PoolDegraded:
        return kAiAnonPoolDegradedText;
    case AiAnonState::Disabled:
        return kAiAnonDisabledText;
    case AiAnonState::Unavailable:
        return kAiAnonUnavailableText;
    case AiAnonState::Throttled:
        return kAiAnonThrottledText;
    case AiAnonState::Ready:
    case AiAnonState::NotAnonymous:
    default:
        return "";
    }
}

// 这句(可能是 agent 循环发来的失败文案)**是不是**匿名通道的文案?
// 用途:失败弹窗据此走"不劝他自己配 API"的那一支 —— 匿名用户没有账号,那条建议对他
// 不成立(需求:不许把"配置自己的 API"当成唯一出路)。
// 直接写在这里而不是散在 UI 里:少一处抄写就少一处会漂的判据。
inline bool aiTextIsAnonymousNotice(const std::string& text)
{
    return text == kAiAnonPoolExhaustedText || text == kAiAnonPoolDegradedText
           || text == kAiAnonDisabledText || text == kAiAnonUnavailableText
           || text == kAiAnonThrottledText;
}

// 从**已落盘/刚拉到**的凭据派生匿名通道状态。纯函数、不抛异常。
// 优先级:上游干涸(pool/blocked/notice) > 当日用尽 —— 干涸时"去登录"也解决不了,
// 文案必须说得出这一点,否则就是把用户引到一条同样打不通的路上。
inline AiAnonState aiAnonStateOf(const AiAccount& a)
{
    if (!a.anonymous) {
        return AiAnonState::NotAnonymous;
    }
    // ⚠ **判据的优先级必须与服务端的取值组合一致**(契约核对发现的真实缺陷,2026-09-25):
    //   服务端 `blocked = state !== 'ready'`(server/utils/ai/credential.ts:249)⇒
    //   **"今天公共额度用完了"时 blocked 也是 true**(实测包络:blocked=true,
    //   state=exhausted, notice=anon_pool_exhausted)。所以 `blocked` **不能**和
    //   state/pool/notice 并列在"干涸"那一支里 —— 那会把"额度用完"读成"上游干了":
    //   额度条换错文案(「所有人都一样,请稍后重试」——而等到明天才有用),
    //   而且 aiCredentialBlocksNewChat() 不再拦新对话,把用户送去网关吃 402。
    //   先认两个**已知理由**,`blocked` 只作"服务端说不能用、却没说为什么"的兜底。
    if (a.pool == AiPoolLevel::Dry || a.state == AiAccountState::ServiceDegraded
        || a.notice == wire::kCodeAnonPoolDegraded) {
        return AiAnonState::PoolDegraded;
    }
    if (a.exhausted || a.state == AiAccountState::Exhausted
        || a.notice == wire::kCodeAnonPoolExhausted
        || (a.grantedYuan > 0.0 && a.remainingYuan <= 0.0)) {
        return AiAnonState::PoolExhausted;
    }
    // 服务端说"现在不能用"(`blocked`)但没有给出任何已知理由(既不是上游干涸、也不是
    // 当日用尽,state/pool/notice 都不认识):保守地说"现在用不了"。这一支排在两个
    // 已知理由**之后**,所以永远不会再把它们遮掉。
    if (a.blocked) {
        return AiAnonState::PoolDegraded;
    }
    // ⚠ pool == Low 落到这里 = **静默**(契约:low 对匿名用户不产生 notice)⇒ Ready。
    //   不许为它编一条消息(那是"发明服务端没说的状态")。
    return AiAnonState::Ready;
}

// 「这条额度条现在该画成"用尽"吗」:匿名条与账号条**口径不同**,必须分开问。
//   · 匿名条:只认机器码/字段派生的 PoolExhausted。**不看** percentRemaining ——
//     契约里 remainingYuan 缺失时它会算成 0%,把"没有信息"画成"用完了"是把用户
//     吓跑的最快办法(公共池用尽是他最该被告知、也最不该被误报的一件事);
//   · 账号条:保持原样(exhausted 或取整 0%),逐字节不动 —— 这条线上已有产品定稿。
inline bool aiCredentialShowsExhausted(const AiAccount& a)
{
    if (a.virtualKey.empty()) {
        return false;
    }
    if (a.anonymous) {
        return aiAnonStateOf(a) == AiAnonState::PoolExhausted;
    }
    return a.exhausted || a.percentRemaining <= 0;
}

// 「换来的这份凭据该不该**拦住新对话**」:只有"当日额度用尽"才拦,而且两种模式
// 各用各自的判据(账号 = aiQuotaExhausted;匿名 = PoolExhausted)。
// 上游干涸(PoolDegraded / service_degraded)**不拦**:那是上游侧、可能随时恢复,
// 拦了会让用户连"再试一次"都做不到,而它本来就有准确的失败文案(5xx 那条路径)。
// 文案由 core/CCGSLLocalAgent.h 的 aiQuotaTerminalTextFor(anonymous) 唯一决定:
// 账号 ⇒ 产品定稿那句(逐字节不变);匿名 ⇒ 公共池那句(R19)。
inline bool aiCredentialBlocksNewChat(const AiAccount& a)
{
    if (a.virtualKey.empty()) {
        return false;
    }
    if (a.anonymous) {
        return aiAnonStateOf(a) == AiAnonState::PoolExhausted;
    }
    return aiQuotaExhausted(a);
}

// 兜底 baseUrl/model(服务端没下发时用)。放在 core/CCGSLLocalAgent.h 里的
// kOfficialAiBaseUrl / kOfficialAiModel —— 那里是"部署级常量"的既有位置
// (先例见 core/CCGSLCloudConfig.h:21)。

} // namespace ai
} // namespace ccgsl
