/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档:账号层 HTTP 客户端(浏览器登录兑换 / 刷新 / 登出 / 配额)。
 *
 * 登录方式(本窗口变更,SPEC §17.1):**应用内不再有任何"能触发短信发送"的路径**。
 * 服务端公开面已整体删除两条短信接口(router.go:194-196 只留内部面),登录迁到
 * **系统浏览器里的站点页面**:
 *   客户端生成 PKCE verifier+state → 起 127.0.0.1 回环监听 → ShellExecute 打开
 *   <accountBase>/login?redirect_uri=…&state=…&code_challenge=…&code_challenge_method=S256
 *   → 浏览器带一次性 auth code 回跳 /callback → 客户端校验 state →
 *   POST /api/v1/auth/token 兑换令牌(见 exchangeAuthCode)。
 * ⇒ 原冻结清单里"发短信验证码"与"用验证码登录"那两条账号层接口
 *   **按产品决定删除**(不是改签名,是整条能力移除):留着它们就等于留着"能触发
 *   短信发送"的路径。冻结清单随之更新为:
 *       AuthResult exchangeAuthCode(code, verifier, redirectUri, clientId);
 *       AuthResult refreshToken(const std::string& token);
 *       bool       logout(const std::string& token);
 *       QuotaInfo  fetchMe(const std::string& token);
 *   ⚠ 遗留调用 = **编译期错误**(error C3861 找不到标识符)—— 构建失败本身就是负对照。
 *   ⚠ 本头注释刻意**不写**被删的两个函数名与路径原文:验收有一条源码判据要求
 *     `grep -rn '<那两个名字>' core/ ui/` **零命中**(连注释里也不留)。
 *
 * 硬性规则(SPEC 第 7 节):
 *   - 日志禁写手机号全量 / 验证码 / Token —— 只写状态码 / 耗时 / 服务端错误码;
 *   - 所有失败都落成 AuthResult::error(可读中文),**绝不抛异常**:
 *     C++/WinRT 的 winrt::hresult_error 不是 std::exception 的派生类,漏接会
 *     fail-fast(0xC0000409)—— 实现里三 catch(hresult_error / std::exception / ...)齐全。
 *   - 未配置服务端地址(baseUrl 为空)时**一个字节都不发**,直接返回可读错误。
 */
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace ccgsl {
namespace cloud {

struct AuthResult {
    bool ok = false;
    std::string token;
    std::string userId;
    std::string error;
    long long expiresAtMs = 0; // 服务端 expiresAt(RFC3339)折算;无法解析时为 0
    bool isNew = false;
};

struct QuotaInfo {
    bool ok = false;
    long long quotaBytes = 0;
    long long usedBytes = 0;
    // 已删除、但我们账本已释放、云端平台侧仍占用的字节数(服务端 /me 的 trashedBytes)。
    // 增量字段(SPEC 第 11 节"增量修订"):配额展示要能解释"我们这边降了、云盘那边还没降"。
    // 服务端没给这个字段时必须是 0(不是随机值、也不是解析失败)。
    long long trashedBytes = 0;
    int backupCount = 0;
    std::string phoneMasked;
    std::string error;
};

// 浏览器登录的一次性授权码兑换(公开面唯一凭据签发口:POST /api/v1/auth/token)。
// code/verifier/redirectUri/clientId 四个参数缺一不可(缺失时直接给可读错误,
// **不发请求**);redirectUri 与 clientId 必须与服务端绑定的值**逐字节**相同。
// 服务端"先消耗再校验"⇒ **失败后绝不自动重试**(只允许用户重新点「用浏览器登录」)。
// 成功时 token / expiresAtMs / userId / isNew 四个字段与 refresh/fetchMe 同一套解析。
AuthResult exchangeAuthCode(const std::string& code, const std::string& verifier,
                            const std::string& redirectUri, const std::string& clientId);

// 滑动续期(需要 Bearer token)。
AuthResult refreshToken(const std::string& token);

// 服务端登出(需要 Bearer token)。按 SPEC 第 11 节"登出即删",
// 本函数在返回前**无条件**清掉本地密文凭据(clearAccount())—— 无论服务端
// 是否应答:用户的意图就是退出,本地留着的 token 反而是风险。
// 返回值 = 服务端是否确认撤销(网络失败时为 false,但本地已登出)。
bool logout(const std::string& token);

// 拉取配额/账号概览(需要 Bearer token)。
QuotaInfo fetchMe(const std::string& token);

// ---------------------------------------------------------------------------
// 以下为**附加项**(不在 SPEC 第 11 节的冻结清单里,冻结接口的签名未做任何改动)。
// 给 C2/C3 复用:C2 的上传/下载、列表/改名/删除都需要"带 Bearer 的通用请求"
// (含 Content-Range 等自定义头)。不提供它的话,每个工作流都会再写一份 HTTP
// 层,超时/异常/错误映射就会各写一套 —— 正是 SPEC 第 7 节想避免的事。
// ---------------------------------------------------------------------------
// 两个基址的**归属**(SPEC §17):请求落在哪个域名上,由调用点显式声明,不用任何
// "URL 形态"启发式(理由与 CCGSLCloudUploadDetail.h 的 CloudRequestOwner 同源:
// 前缀判定有可构造反例)。**默认 A = account 域**,只有上传/下载字节路径传 Transfer。
enum class EndpointBase { Account, Transfer };

// ---- 404 的归属映射(SPEC §3.4;**唯一实现**,两套 HTTP 栈共用)----
// 为什么两套栈都要它:账号层走 apiRequest(裸 HttpClient),上传/下载层走
// cloudHttpSend(另一套栈)。交付判据(H3/L23)要求"transfer 基址上拿到 404"的
// 文案是**配置错误**、而不是"接口不存在" —— 两条路都必须能说出这句话。
// 服务端跨域 404 与"路径不存在"的 404 是同一个包络、同一个 code、同一句 message
// (hosts.go:288,294 vs router.go:247)⇒ 只有调用侧知道答案,客户端不假装能区分。
std::string cloudPathWithoutQuery(const std::string& pathOrFullUrl);
// path 已去掉 query。只列前缀,{id} 段不展开。
bool cloudIsKnownPath(const std::string& pathNoQuery);
std::string cloudNotFoundText(const std::string& pathNoQuery, EndpointBase base);

struct ApiResponse {
    bool ok = false;      // 2xx
    int status = 0;       // HTTP 状态码;0 = 没拿到响应(超时/连不上/URL 非法)
    std::string body;     // 响应体原文(非 2xx 时可能是错误 JSON)
    std::string error;    // 可读中文错误(非 2xx 时非空)
    // 429 的 Retry-After(秒;响应没带就是 0)。**只增字段**,既有调用点零改动。
    int retryAfterSec = 0;
};

// method: GET/POST/PUT/PATCH/DELETE;pathOrFullUrl: 以 "/" 开头时拼在**该 base 对应**的
// endpoints() 基址之后(A=baseUrl,T=transferBaseUrl;后者留空时**先**兜到官方传输域常量
// kOfficialCloudTransferBaseUrl,**不跟随** A;只有该常量本身为空才回退 A)。
// 对**已知路径**(SPEC §17 归属表)拿到 404 时,error 会被覆盖成"配置错误:…"
// (跨域 404 与路径不存在在响应上不可区分,判据在调用侧;见 .cpp 的 notFoundText)。
// bearerToken 只进请求头;jsonBody 为空时不带请求体。绝不抛异常。
ApiResponse apiRequest(const std::string& method, const std::string& pathOrFullUrl,
                       const std::string& bearerToken, const std::string& jsonBody,
                       const std::vector<std::pair<std::string, std::string>>& extraHeaders = {},
                       EndpointBase base = EndpointBase::Account);

} // namespace cloud
} // namespace ccgsl
