/*
 * CCGSL - CoreCreateGameServerLauncher
 * 官方 AI 服务凭据:DPAPI 落盘 + 服务端拉取。契约与安全边界见 CCGSLAiAccount.h。
 *
 * 文件布局(与 core/CCGSLCloudAccount.cpp **同构**;8 字节小端定长头 + 全 DPAPI blob):
 *     [0..3]  格式版本(uint32 LE)
 *     [4..7]  blob 字节数(uint32 LE)
 *     [8..]   CryptProtectData 的输出(密文)
 * 头里不放任何"魔数"字面量 —— 理由与云存档那份逐字相同(可在交付件里被字节扫描
 * 到的字面量越少越好);版本 + 长度 + DPAPI 自身的完整性校验三者已足够挡住垃圾文件。
 * 注意:本文件里的版本号头是**两个不同用途**(格式版本 vs 内容),都只是整数。
 *
 * 与云存档的**唯一**差别:文件路径(.bin 名字不同)与 DPAPI 的说明串。其余
 * (原子写 / 坏文件自清 / 三 catch 永不抛 / 只写原因不写内容)一律照抄,不另发明。
 *
 * ⚠ 现在有**两个**凭据文件(需求「用户可以不登陆ccgsl通行证即可享受ai」):
 *     CCGSL/ai_account.bin       —— 通行证账号的凭据(每用户一把,每天 ¥10)
 *     CCGSL/ai_account_anon.bin  —— 免登录的**公共池**凭据(多人共享,每天一份,
 *                                   最多 2 人同时用)⇒ **必须独立文件**:
 *       · 登出会 clearAiAccount()(core/CCGSLAuthClient.cpp 两处),共用文件会把
 *         "免登录体验"一起删掉;
 *       · "换用户必换 Key"的不变量要求账号文件里只有账号凭据。
 *     两个文件用**不同的 DPAPI 说明串**,且解密时**逐字校对**说明串 ⇒ 把两个文件
 *     互换/互拷会解密失败并被当成坏文件丢弃,而不是"池子 Key 被当成账号 Key 用"。
 *     anonymous 标志**按文件定死**(账号文件恒 false、匿名文件恒 true),双保险。
 */

#include "pch.h"
#include "CCGSLAiAccount.h"

#include <chrono>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <mutex>
#include <string>

#include <wincrypt.h>

#include "CCGSLAuthClient.h"    // cloud::apiRequest / EndpointBase
#include "CCGSLCloudAccount.h"  // cloud::loadAccount(登录令牌 = 换 AI 凭据的身份)
#include "CCGSLCommon.h"        // utf8ToWide / trim
#include "CCGSLFileUtils.h"  // dataPath / readFileEx / writeFile
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLThreading.h"  // runDetached

namespace ccgsl {
namespace ai {

namespace {

constexpr uint32_t kFormatVersion = 1;
constexpr size_t kHeaderBytes = 8; // 4 版本 + 4 长度

// DPAPI 说明串:不是"给人看的提示",而是**这个 blob 属于哪个文件**的可校验标记
// (CryptUnprotectData 会把说明串原样还回来,解密后逐字比对 ⇒ 互换文件立刻失败)。
// ⚠ 账号那份**逐字节保持历史值**:改了它,老用户的 ai_account.bin 会被当成坏文件丢掉
//   (后果是"升级后又要重新拉一次凭据",不是数据损坏,但没有理由去制造它)。
constexpr const wchar_t* kAccountDesc = L"CCGSL ai account";
constexpr const wchar_t* kAnonDesc = L"CCGSL ai anon pool key"; // 新增:公共池凭据

// UTF-8 + dataPath(仓库铁律:禁止 std::filesystem::path::string())。
std::string accountFilePath()
{
    return dataPath("CCGSL/ai_account.bin");
}

// 免登录(公共池)凭据:**独立文件**(理由见文件头)。
std::string anonFilePath()
{
    return dataPath("CCGSL/ai_account_anon.bin");
}

std::string tempFilePath(const std::string& path)
{
    return path + ".tmp";
}

void removeQuietly(const std::string& path)
{
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(utf8ToWide(path)), ec);
}

// 原子写:先写 .tmp,再改名覆盖(断电最坏留一个 .tmp,绝不出现"写了一半的密文")。
bool writeRawAtomic(const std::string& path, const std::string& bytes)
{
    const std::string tmp = tempFilePath(path);
    if (!writeFile(tmp, bytes)) {
        removeQuietly(tmp);
        return false;
    }
    std::error_code ec;
    std::filesystem::rename(std::filesystem::path(utf8ToWide(tmp)),
                           std::filesystem::path(utf8ToWide(path)), ec);
    if (ec) {
        removeQuietly(tmp);
        return false;
    }
    return true;
}

void appendU32(std::string& out, uint32_t v)
{
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
}

uint32_t readU32(const char* p)
{
    return static_cast<uint32_t>(static_cast<unsigned char>(p[0]))
         | (static_cast<uint32_t>(static_cast<unsigned char>(p[1])) << 8)
         | (static_cast<uint32_t>(static_cast<unsigned char>(p[2])) << 16)
         | (static_cast<uint32_t>(static_cast<unsigned char>(p[3])) << 24);
}

// DPAPI 加密(当前用户范围;UI_FORBIDDEN = 绝不弹对话框 —— 无头自测里弹窗即挂死)。
bool dpapiProtect(const std::string& plain, const wchar_t* desc, std::string& out)
{
    if (plain.empty()) {
        return false;
    }
    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()));
    in.cbData = static_cast<DWORD>(plain.size());
    DATA_BLOB enc{};
    if (!CryptProtectData(&in, desc, nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &enc)) {
        return false;
    }
    out.assign(reinterpret_cast<const char*>(enc.pbData), enc.cbData);
    SecureZeroMemory(enc.pbData, enc.cbData);
    LocalFree(enc.pbData);
    return true;
}

// 文件被改过 / 换了用户 / 换了机器 ⇒ 这里失败,调用方据此返回空并清文件。
// expectedDesc:解密后**逐字校对**说明串 —— 两个凭据文件互换/互拷会在这里失败
// (不做这一步的话,把匿名文件改名成账号文件就能让"池子 Key"被当成"账号 Key"用)。
bool dpapiUnprotect(const std::string& blob, const wchar_t* expectedDesc, std::string& out)
{
    if (blob.empty()) {
        return false;
    }
    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(blob.data()));
    in.cbData = static_cast<DWORD>(blob.size());
    DATA_BLOB dec{};
    LPWSTR desc = nullptr;
    if (!CryptUnprotectData(&in, &desc, nullptr, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &dec)) {
        if (desc != nullptr) {
            LocalFree(desc);
        }
        return false;
    }
    const bool descOk = (desc != nullptr) && (std::wcscmp(desc, expectedDesc) == 0);
    if (desc != nullptr) {
        LocalFree(desc);
    }
    if (!descOk) {
        SecureZeroMemory(dec.pbData, dec.cbData);
        LocalFree(dec.pbData);
        return false; // 密文属于**另一个**凭据文件:当坏文件丢弃,绝不当成有效凭据
    }
    out.assign(reinterpret_cast<const char*>(dec.pbData), dec.cbData);
    SecureZeroMemory(dec.pbData, dec.cbData); // 明文只活在这块堆内存里
    LocalFree(dec.pbData);
    return true;
}

// 坏文件统一出口:删掉 + 记一行**不含凭据**的日志(只写原因)。
void dropCorruptFile(const std::string& path, const char* reason)
{
    removeQuietly(path);
    removeQuietly(tempFilePath(path));
    try {
        CCGSLLogger::instance().warning(std::string("ai: 本地凭据文件已丢弃(") + reason + ")");
    } catch (...) {
    }
}

long long nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

// 刷新串行化:启动与登录成功都可能触发,两个 worker 同时写盘会互相覆盖
// (后写的赢,但赢的可能是一次更早的响应)。同一把锁 + 一个"正在进行"标志。
std::mutex& refreshMutex()
{
    static std::mutex m;
    return m;
}

// 服务端给的百分比**不信**:自己按同一口径重算(服务端漏字段/给错时,进度条
// 仍必须自洽)。剩余额度信息不全时(virtualKey 在、额度字段缺)按 0% 画。
int percentFromAccount(const AiAccount& a)
{
    return aiPercentRemaining(a.grantedYuan, a.remainingYuan);
}

// 服务端下发的账号层状态 → 结构体字段(**只看机器码**,noticeText 那样的散文一律不解析)。
// PLAN §3 E:state=service_degraded 与 blocked=true 是同一件事的两半,只解析一半会让
// "上游干了"在 UI 上少一个判据(那正是"干了却显示成额度用完"的成因)。
void applyStateFromWire(AiAccount& st, const json& j)
{
    st.anonymous = jget(j, wire::kAnonymous, false);
    st.state = aiAccountStateFromWire(jget(j, wire::kState, std::string()));
    st.pool = aiPoolLevelFromWire(jget(j, wire::kPool, std::string()));
    st.blocked = jget(j, wire::kBlocked, false);
    st.notice = jget(j, wire::kNotice, std::string());
    // `day` 只作诊断(jget 对 JSON null 安全 ⇒ 账号包络里的 null 变成空串)。
    st.day = jget(j, wire::kDay, std::string());
    if (st.state == AiAccountState::ServiceDegraded) {
        st.blocked = true;
    }
}

// 额度字段的**统一归一化**(落盘与读盘都走这里,避免两处口径漂移):
//   缺字段 ≠ 用完 —— 只有在"确实知道赠送额"时,remaining<=0 才能推出 exhausted。
//   契约漏给 remainingYuan 时它会是 0.0,"顺手把它读成用完了"会让一个还有额度的
//   公共池被显示成"今天用完了",而那是用户最该被告知、也最不该被误报的一件事。
void normalizeQuota(AiAccount& st)
{
    st.percentRemaining = percentFromAccount(st);
    st.exhausted = st.exhausted || (st.grantedYuan > 0.0 && st.remainingYuan <= 0.0);
}

// 从**一个**凭据文件读(两个文件共用同一份读法;anonymousFile 决定落回来的模式位,
// 于是"账号文件里的凭据"永远是账号凭据、"匿名文件里的"永远是池子凭据)。
AiAccount loadFromFile(const std::string& path, const wchar_t* desc, bool anonymousFile)
{
    AiAccount st;
    try {
        std::string raw;
        if (!readFileEx(path, raw)) {
            return st; // 没有文件 = 还没拉到过(正常路径,不是错误)
        }
        if (raw.size() < kHeaderBytes) {
            dropCorruptFile(path, "文件太短,连头都不完整");
            return st;
        }
        if (readU32(raw.data()) != kFormatVersion) {
            dropCorruptFile(path, "格式版本不支持");
            return st;
        }
        const uint32_t blobBytes = readU32(raw.data() + 4);
        if (raw.size() != kHeaderBytes + static_cast<size_t>(blobBytes)) {
            dropCorruptFile(path, "长度与实际不符");
            return st;
        }
        std::string plain;
        if (!dpapiUnprotect(raw.substr(kHeaderBytes), desc, plain)) {
            dropCorruptFile(path, "密文解不开(被改过/换了用户或机器/属于另一个凭据文件)");
            return st;
        }
        const json j = json::parse(plain, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
            dropCorruptFile(path, "解密后的内容不是 JSON 对象");
            return st;
        }
        st.virtualKey = jget(j, wire::kVirtualKey, std::string());
        st.baseUrl = jget(j, wire::kBaseUrl, std::string());
        st.model = jget(j, wire::kModel, std::string());
        st.userId = jget(j, wire::kUserId, std::string());
        st.grantedYuan = jget(j, wire::kGrantedYuan, 0.0);
        st.remainingYuan = jget(j, wire::kRemainingYuan, 0.0);
        st.percentRemaining = jget(j, wire::kPercentRemaining, -1);
        st.exhausted = jget(j, wire::kExhausted, false);
        st.fetchedAtMs = jget(j, "fetchedAtMs", static_cast<long long>(0));
        applyStateFromWire(st, j);
        // 老版本落盘的文件里没有 day ⇒ 空串(它不是判据,只是日志里的一列)。
        // 模式位**按文件定死**(不信密文里写的那个):账号文件只能给出账号凭据。
        st.anonymous = anonymousFile;
        if (st.virtualKey.empty()) {
            dropCorruptFile(path, "密文里没有凭据");
            return AiAccount{};
        }
        // percentRemaining 一律本地重算(服务端字段只当输入之一):
        // 老版本落盘的文件里可能没有这个字段,不能因此画出错的条。
        normalizeQuota(st);
        return st;
    } catch (const winrt::hresult_error&) {
        dropCorruptFile(path, "读取异常");
        return AiAccount{};
    } catch (const std::exception&) {
        dropCorruptFile(path, "读取异常");
        return AiAccount{};
    } catch (...) {
        dropCorruptFile(path, "读取未知异常");
        return AiAccount{};
    }
}

// 往**一个**凭据文件写(两个文件共用;anonymousFile 决定模式位)。
bool saveToFile(const std::string& path, const wchar_t* desc, const AiAccount& account,
                bool anonymousFile)
{
    try {
        if (account.virtualKey.empty()) {
            return false; // 空凭据落盘 = "假装开通",不如让调用方知道没存成
        }
        ai::AiAccount st = account;
        st.anonymous = anonymousFile; // 同读侧:模式位由文件决定,不由入参决定
        normalizeQuota(st);
        const json j = {
            { wire::kVirtualKey, st.virtualKey },
            { wire::kBaseUrl, st.baseUrl },
            { wire::kModel, st.model },
            { wire::kUserId, st.userId },
            { wire::kGrantedYuan, st.grantedYuan },
            { wire::kRemainingYuan, st.remainingYuan },
            { wire::kPercentRemaining, st.percentRemaining },
            { wire::kExhausted, st.exhausted },
            { wire::kAnonymous, st.anonymous },
            // state 三取一(与读侧 aiAccountStateFromWire 逐字对称):漏掉 exhausted
            // 会让"跨天重开客户端后公共额度用尽"在落盘/读盘之间丢掉机器码,只剩 bool。
            { wire::kState, st.state == AiAccountState::Ready
                                ? wire::kStateReady
                                : (st.state == AiAccountState::Exhausted
                                       ? wire::kStateExhausted
                                       : (st.state == AiAccountState::ServiceDegraded
                                              ? wire::kStateServiceDegraded
                                              : "")) },
            { wire::kPool, st.pool == AiPoolLevel::Ok
                               ? wire::kPoolOk
                               : (st.pool == AiPoolLevel::Dry ? wire::kPoolDry : "") },
            { wire::kBlocked, st.blocked },
            { wire::kNotice, st.notice },
            { wire::kDay, st.day },
            { "fetchedAtMs", st.fetchedAtMs > 0 ? st.fetchedAtMs : nowMs() },
        };
        std::string blob;
        if (!dpapiProtect(j.dump(), desc, blob)) {
            CCGSLLogger::instance().warning("ai: 凭据加密失败(CryptProtectData)");
            return false;
        }
        std::string bytes;
        bytes.reserve(kHeaderBytes + blob.size());
        appendU32(bytes, kFormatVersion);
        appendU32(bytes, static_cast<uint32_t>(blob.size()));
        bytes += blob;
        const bool ok = writeRawAtomic(path, bytes);
        if (!ok) {
            CCGSLLogger::instance().warning("ai: 凭据写盘失败");
        }
        return ok;
    } catch (const std::exception&) {
        return false;
    } catch (...) {
        return false;
    }
}

bool clearFile(const std::string& path)
{
    removeQuietly(tempFilePath(path));
    removeQuietly(path);
    std::error_code ec;
    return !std::filesystem::exists(std::filesystem::path(utf8ToWide(path)), ec);
}

// 最近一次"匿名凭据获取"的失败态(进程内暂存;见头文件里的说明)。
std::mutex& anonFetchStateMutex()
{
    static std::mutex m;
    return m;
}

AiAnonState& anonFetchStateRef()
{
    static AiAnonState s = AiAnonState::NotAnonymous;
    return s;
}

void setAnonFetchState(AiAnonState s)
{
    std::lock_guard<std::mutex> lock(anonFetchStateMutex());
    anonFetchStateRef() = s;
}

} // namespace

// aiPercentRemaining() 的实现在头文件里(inline):纯算术、可在 macOS 上直接编跑,
// 见 core/CCGSLAiAccount.h 的说明与 scripts/run_pure_logic_ai_quota.sh。

AiAccount loadAiAccount()
{
    // 账号凭据文件(历史那份,逐字节兼容);模式位 false = "这是账号凭据"。
    return loadFromFile(accountFilePath(), kAccountDesc, false);
}

AiAccount loadAnonAiAccount()
{
    // 免登录(公共池)凭据文件;模式位 true = "这是池子凭据"(见 CCGSLAiAccount.h)。
    return loadFromFile(anonFilePath(), kAnonDesc, true);
}

bool saveAiAccount(const AiAccount& account)
{
    return saveToFile(accountFilePath(), kAccountDesc, account, false);
}

bool saveAnonAiAccount(const AiAccount& account)
{
    return saveToFile(anonFilePath(), kAnonDesc, account, true);
}

bool clearAiAccount()
{
    return clearFile(accountFilePath());
}

bool clearAnonAiAccount()
{
    return clearFile(anonFilePath());
}

AiAccount loadEffectiveAiAccount()
{
    // 账号凭据优先(需求「登陆后是每天一个账户10元」):登录后每一次**成功**的账号
    // 凭据都会清掉匿名 blob(见 refreshAiCredentialNow),所以"手上两份都在"只可能
    // 出现在账号凭据这一次没取到的窗口里 —— 那时用公共池把 AI 续上,比让用户对着
    // "凭据没取到"发愣更符合需求(界面会如实显示"你正在用公共额度")。
    AiAccount a = loadAiAccount();
    if (!a.virtualKey.empty()) {
        return a;
    }
    return loadAnonAiAccount();
}

AiCredentialPresence aiCredentialPresence()
{
    AiCredentialPresence p;
    p.account = !loadAiAccount().virtualKey.empty();
    p.anonymous = !loadAnonAiAccount().virtualKey.empty();
    return p;
}

bool isAiAccountReady()
{
    // 只认"有凭据":额度为 0 也算"已开通"(要能进入余额用完的界面分支,
    // 而不是被打回"未登录")。这正是不用 percentRemaining > 0 做判据的原因。
    // ⚠ 现在覆盖**两个**凭据文件:未登录但有公共池凭据 = 就绪(需求
    // 「用户可以不登陆ccgsl通行证即可享受ai」)。名字保持不变 —— 它是既有调用点
    // (aiServiceReady / loginNeed)唯一的"能不能用"判据,改名只会让漏改的点静默失效。
    return !loadEffectiveAiAccount().virtualKey.empty();
}

AiAnonState aiLastAnonFetchState()
{
    std::lock_guard<std::mutex> lock(anonFetchStateMutex());
    return anonFetchStateRef();
}

AiCredentialResult fetchAiCredential(const std::string& bearerToken)
{
    AiCredentialResult out;
    const std::string token = ccgsl::trim(bearerToken);
    if (token.empty()) {
        // **一个字节都不发**:没有通行证令牌就没有身份,发出去只会拿到 401。
        out.error = "尚未登录 CCGSL 通行证,无法获取官方 AI 服务凭据";
        return out;
    }
    try {
        // 归属显式声明为账号基址(与云存档同一套 apiRequest:超时/错误映射/404 归属
        // 全部复用,不新写一份 HTTP 层)。jsonBody 为空 ⇒ 不带请求体。
        const cloud::ApiResponse resp =
            cloud::apiRequest("POST", wire::kCredentialPath, token, std::string(), {},
                              cloud::EndpointBase::Account);
        out.status = resp.status;
        if (!resp.ok) {
            // 两种失败形态都要能读:JSON 包络({ok:false,error:"code"})与
            // 非 JSON 的纯文本(网关的 text/plain 401 就是这种)。
            // **不按 Content-Type 分支**:apiRequest 不暴露它,而且实测同状态
            // 下网关会给出两种完全不同的体,靠 Content-Type 判类型必错。
            const json j = json::parse(resp.body, nullptr, false);
            std::string code;
            if (!j.is_discarded() && j.is_object()) {
                code = jget(j, wire::kError, std::string());
            }
            out.errorCode = code; // 机器码:调用方据此选**状态**与文案(≠ 用户可见文案)
            if (resp.status == 401) {
                out.error = "CCGSL 通行证登录状态已失效,请重新登录后再使用官方 AI 服务"
                            + (code.empty() ? std::string() : "(服务端:" + code + ")");
            } else if (resp.status == 0) {
                // 状态码 0 = 断网/超时/连不上。文案必须能区分"网络不通"与"服务端拒绝"。
                out.error = "无法连接 CCGSL 账号服务(网络不通或超时),请稍后重试"
                            + (resp.error.empty() ? std::string() : ":" + resp.error);
            } else {
                out.error = resp.error.empty()
                                ? ("官方 AI 服务开通失败(HTTP " + std::to_string(resp.status) + ")")
                                : resp.error;
            }
            // 只记状态码与错误码,**绝不记凭据**(这一路还没有凭据)。
            CCGSLLogger::instance().warning("ai: credential fetch failed status="
                                            + std::to_string(resp.status));
            return out;
        }
        const json j = json::parse(resp.body, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
            out.error = "官方 AI 服务返回内容无法解析";
            return out;
        }
        AiAccount a;
        a.virtualKey = jget(j, wire::kVirtualKey, std::string());
        a.baseUrl = jget(j, wire::kBaseUrl, std::string());
        a.model = jget(j, wire::kModel, std::string());
        a.userId = jget(j, wire::kUserId, std::string());
        a.grantedYuan = jget(j, wire::kGrantedYuan, 0.0);
        a.remainingYuan = jget(j, wire::kRemainingYuan, 0.0);
        a.exhausted = jget(j, wire::kExhausted, false);
        // R19:账号层状态此前一个都不解析 ⇒ 干涸的池子只能在 UI 上表现成"额度用完"。
        // 这里一律**只读机器码**(state/pool/blocked/notice);noticeText 那样的散文
        // 永远不参与判定(见 CCGSLAiAccount.h 的说明)。
        applyStateFromWire(a, j);
        a.percentRemaining = percentFromAccount(a);
        a.fetchedAtMs = nowMs();
        if (a.virtualKey.empty()) {
            // 200 但没有凭据 = 契约不成立。宁可当失败,也不要让上层拿着空 Key 去
            // 发请求(那会表现为"请求失败:模型接口错误: Authentication Fails")。
            out.error = "官方 AI 服务未下发凭据(请稍后重试或联系客服)";
            return out;
        }
        out.ok = true;
        out.account = a;
        // 日志只写"成功 + 剩余百分比 + userId",**不写凭据、不写长度、不写前缀**。
        CCGSLLogger::instance().info("ai: credential ok userId=" + a.userId
                                     + " percentRemaining=" + std::to_string(a.percentRemaining)
                                     + " baseUrlHostSet=" + (a.baseUrl.empty() ? "0" : "1"));
        return out;
    } catch (const std::exception& e) {
        out.ok = false;
        out.status = 0;
        out.error = std::string("获取官方 AI 服务凭据失败: ") + e.what();
        return out;
    } catch (...) {
        out.ok = false;
        out.status = 0;
        out.error = "获取官方 AI 服务凭据失败: 未知异常";
        return out;
    }
}

// 匿名(免登录)凭据:POST wire::kAnonCredentialPath,**不带任何 Authorization 头**。
// 这是需求「用户可以不登陆ccgsl通行证即可享受ai」的服务端入口 —— 也是全天候运行、
// 却不属于任何账号的那一份凭据(公共池:多人共享、每天一份、最多 2 人同时用)。
AiCredentialResult fetchAnonAiCredential()
{
    AiCredentialResult out;
    try {
        // bearerToken 传空:cloud::apiRequest 的既有约定是"空 ⇒ 不加 Authorization 头"
        // (core/CCGSLAuthClient.cpp)。带上通行证令牌反而会让服务端走账号路径。
        const cloud::ApiResponse resp =
            cloud::apiRequest("POST", wire::kAnonCredentialPath, std::string(), std::string(), {},
                              cloud::EndpointBase::Account);
        out.status = resp.status;
        if (!resp.ok) {
            // 失败时同样只认**机器码**:error 字段(ai_unavailable / anon_pool_exhausted /
            // anon_pool_degraded …)。服务端原文进日志,不进界面。
            const json j = json::parse(resp.body, nullptr, false);
            std::string code;
            if (!j.is_discarded() && j.is_object()) {
                code = jget(j, wire::kError, std::string());
            }
            out.errorCode = code;
            if (resp.status == 0) {
                out.error = "无法连接 CCGSL 账号服务(网络不通或超时),请稍后重试"
                            + (resp.error.empty() ? std::string() : ":" + resp.error);
            } else if (code == wire::kCodeAnonDisabled) {
                // 冻结契约:免登录体验未开放 = 503 + anon_disabled
                // (服务端的环境变量默认 **off** ⇒ 生产上大概率就是这一种)。
                out.error = "官方 AI 服务的免登录体验当前未开放(服务端:anon_disabled)";
            } else if (code == wire::kCodeRateLimited) {
                out.error = "获取免登录体验凭据太频繁,请稍后再试(服务端:rate_limited)";
            } else if (resp.status == 503) {
                // 其它 503:ai_unavailable / ai_secret_drift … ⇒ **不是**"未开放",
                // 是服务端暂时不可用(两种话不能混:前者重试无意义,后者是"过会儿再来")。
                out.error = "官方 AI 服务暂时不可用"
                            + (code.empty() ? std::string() : "(服务端:" + code + ")");
            } else {
                out.error = "获取官方 AI 服务免登录凭据失败(HTTP "
                            + std::to_string(resp.status) + ")"
                            + (code.empty() ? std::string() : "(服务端:" + code + ")");
            }
            // 只记状态码与机器码;**绝不记凭据**(这一路本来也没有凭据)。
            CCGSLLogger::instance().warning("ai: anon credential fetch failed status="
                                            + std::to_string(resp.status)
                                            + " code=" + (code.empty() ? "(none)" : code));
            return out;
        }
        const json j = json::parse(resp.body, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
            out.error = "官方 AI 服务返回内容无法解析";
            return out;
        }
        AiAccount a;
        a.virtualKey = jget(j, wire::kVirtualKey, std::string());
        a.baseUrl = jget(j, wire::kBaseUrl, std::string());
        a.model = jget(j, wire::kModel, std::string());
        a.userId = jget(j, wire::kUserId, std::string());
        a.grantedYuan = jget(j, wire::kGrantedYuan, 0.0);
        a.remainingYuan = jget(j, wire::kRemainingYuan, 0.0);
        a.exhausted = jget(j, wire::kExhausted, false);
        applyStateFromWire(a, j);
        // 契约要求这条路径一定带 anonymous:true(PLAN §3 A 第 10 步)。服务端漏了也**按
        // 匿名处理** —— 这条请求本身没有身份,拿到的东西不可能是"某个账号的凭据";
        // 反过来把池子 Key 当成账号凭据才是危险的那一侧。
        a.anonymous = true;
        a.percentRemaining = percentFromAccount(a);
        a.fetchedAtMs = nowMs();
        if (a.virtualKey.empty()) {
            out.error = "官方 AI 服务未下发免登录凭据(请稍后重试)";
            return out;
        }
        out.ok = true;
        out.account = a;
        // 日志只写"成功 + 剩余百分比 + 匿名状态",**不写凭据、不写长度、不写前缀**。
        CCGSLLogger::instance().info("ai: anon credential ok percentRemaining="
                                     + std::to_string(a.percentRemaining)
                                     + " state=" + std::to_string(static_cast<int>(aiAnonStateOf(a)))
                                     + " baseUrlHostSet=" + (a.baseUrl.empty() ? "0" : "1"));
        return out;
    } catch (const std::exception& e) {
        out.ok = false;
        out.status = 0;
        out.error = std::string("获取官方 AI 服务免登录凭据失败: ") + e.what();
        return out;
    } catch (...) {
        out.ok = false;
        out.status = 0;
        out.error = "获取官方 AI 服务免登录凭据失败: 未知异常";
        return out;
    }
}

namespace {
// 账号凭据的**同步重取**(返回完整结果;唯一调用方是 refreshAiCredentialNow 与
// ensureOfficialAiCredentialNow)。**不自己加锁** —— 由调用方持有 refreshMutex()。
// 定义在这里(而不是上面那个匿名 namespace 里)只是为了贴着两个调用点;
// 放进匿名 namespace 是为了保持**内部链接**,不往链接面上多丢一个符号。
AiCredentialResult refreshAccountCredentialLocked()
{
    AiCredentialResult r;
    const cloud::AccountState acct = cloud::loadAccount();
    if (acct.token.empty()) {
        // 未登录:什么都不做(也**不**清掉已有凭据 —— 令牌过期期间仍可用缓存,
        // 服务端 401 时再由对话路径报"登录状态已失效")。
        r.error = "尚未登录 CCGSL 通行证,未发起凭据请求";
        return r;
    }
    r = fetchAiCredential(acct.token);
    if (!r.ok) {
        CCGSLLogger::instance().warning("ai: credential refresh skipped: " + r.error);
        return r;
    }
    if (!saveAiAccount(r.account)) {
        CCGSLLogger::instance().warning("ai: credential refresh could not persist");
        r.ok = false;
        r.error = "凭据无法保存到本机";
        return r;
    }
    // ★ 账号凭据到手 ⇒ 公共池凭据**作废**(PLAN §7 C14)。不清的话,登出/取不到账号
    //   凭据时客户端会"悄悄"继续用池子 Key,而界面显示的是登录态 —— 那会让
    //   需求「登陆后即可不受限制」变成一句界面上的谎话。
    clearAnonAiAccount();
    setAnonFetchState(AiAnonState::NotAnonymous); // 这一轮不再有匿名失败态
    return r;
}
} // namespace

bool refreshAiCredentialNow()
{
    std::lock_guard<std::mutex> lock(refreshMutex());
    return refreshAccountCredentialLocked().ok;
}

AiCredentialResult refreshAnonAiCredentialNow()
{
    // 与账号路径**同一把锁**:启动/进入页面/会话准入三处都可能触发,后写的赢但赢的
    // 可能是一次更早的响应(见 refreshMutex() 的说明)。
    std::lock_guard<std::mutex> lock(refreshMutex());
    AiCredentialResult r = fetchAnonAiCredential();
    if (!r.ok) {
        // 失败态**记在进程内**(见 aiLastAnonFetchState):免登录凭据拉不到时本机没有
        // 任何凭据可看,页面就只剩"正在获取…"一句话 —— 而 ai_unavailable(未开放)
        // 这种状态必须说出来,否则用户会一直等一个永远不会来的凭据。
        setAnonFetchState(aiAnonStateForCredentialErrorCode(r.errorCode, r.status));
        return r;
    }
    if (!saveAnonAiAccount(r.account)) {
        CCGSLLogger::instance().warning("ai: anon credential could not persist");
        r.ok = false;
        r.error = "免登录凭据无法保存到本机";
        return r;
    }
    setAnonFetchState(AiAnonState::NotAnonymous); // 成功 ⇒ 清掉失败态
    return r;
}

AiCredentialResult ensureOfficialAiCredentialNow(bool refreshAnonymousAlways)
{
    // ① 已经就绪 ⇒ **一个字节都不发**(这条路径是"尽力弄到一份能用的凭据",不是
    //    "每次都刷新";把它做成无条件刷新会让每次进页面都打一次服务端)。
    //    例外:**公共池凭据 + 调用方要求保鲜** —— 池子 Key 每天轮换,昨天那份今天必然
    //    402;额度条若拿昨天的余额渲染,会说出一句没有证据的话("今天已用完")。
    const AiAccount effNow = loadEffectiveAiAccount();
    if (!effNow.virtualKey.empty()) {
        if (refreshAnonymousAlways && effNow.anonymous) {
            return refreshAnonAiCredentialNow(); // 换掉那把每天轮换的池子 Key
        }
        AiCredentialResult ok;
        ok.ok = true;
        return ok;
    }
    // ② 已登录 ⇒ 先拉**账号**凭据(需求「登陆后是每天一个账户10元」)。这一次没取到 ⇒
    //    退回公共池把 AI 续上:登录不是"必须成功"的门,界面会如实显示
    //    "你正在用公共额度 + 重试获取"。
    if (cloud::isLoggedIn()) {
        AiCredentialResult r;
        {
            std::lock_guard<std::mutex> lock(refreshMutex());
            r = refreshAccountCredentialLocked();
        }
        if (r.ok) {
            return r;
        }
        const AiCredentialResult pool = refreshAnonAiCredentialNow();
        return pool.ok ? pool : r; // 两条都失败 ⇒ 报账号路径的原因(它含通行证状态)
    }
    // ③ 未登录 ⇒ 拉公共池凭据。这就是需求「不登陆就能用 AI」的落地点。
    return refreshAnonAiCredentialNow();
}

AiCredentialResult refetchOfficialAiCredentialNow()
{
    // 402 之后的**强制**重取(跨天轮换 / 池子当日用尽):与 ensureOfficialAiCredentialNow()
    // 的分工是"手上这份已经不认了" vs "尽力弄到一份"。凭据模式按**当前生效的那一份**
    // 决定,不按"有没有通行证"决定 —— 否则会在一份过期的账号凭据上把用户悄悄切到池子。
    const AiAccount eff = loadEffectiveAiAccount();
    if (eff.anonymous) {
        return refreshAnonAiCredentialNow(); // 生效的是公共池凭据 ⇒ 重取池子凭据
    }
    if (cloud::isLoggedIn()) {
        std::lock_guard<std::mutex> lock(refreshMutex());
        return refreshAccountCredentialLocked();
    }
    if (eff.virtualKey.empty()) {
        return refreshAnonAiCredentialNow(); // 手上什么都没有:未登录 ⇒ 池子凭据
    }
    // 生效的是账号凭据、但通行证已过期(或令牌取不到):没有身份可换新凭据。
    // **如实报"没换成"**,不假装拉到了什么(调用方据此给出账号通道的终态文案)。
    AiCredentialResult r;
    r.error = "CCGSL 通行证登录状态已失效,无法刷新官方 AI 凭据";
    return r;
}

void refreshAiCredentialAsync()
{
    runDetached([]() { refreshAiCredentialNow(); });
}

void refreshAnonAiCredentialAsync()
{
    runDetached([]() { refreshAnonAiCredentialNow(); });
}

void ensureOfficialAiCredentialAsync()
{
    runDetached([]() { ensureOfficialAiCredentialNow(); });
}

} // namespace ai
} // namespace ccgsl
