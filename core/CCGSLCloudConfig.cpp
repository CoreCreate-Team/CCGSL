/*
 * CCGSL - 云存档端点。
 * 地址仅来自编译期本机头文件和官方常量；运行期配置不能更改地址。
 * appKey/clientId 保留配置取值，日志只记录经过裁剪的域名。
 */

#include "pch.h"
#include "CCGSLCloudConfig.h"

#include <cctype> // std::isalnum(地址脱敏的白名单校验)

#include "CCGSLConfigManager.h"
#include "CCGSLLogger.h" // 迁移日志(只写域名,不写任何令牌)

#if __has_include("CCGSLCloudConfig.local.h")
#include "CCGSLCloudConfig.local.h" // 本机注入的基址/AppKey(不进仓库)
#endif

namespace ccgsl {
namespace cloud {

namespace {

// 编译期注入的基址;未注入时是空串(不是 nullptr —— 调用方只认 std::string)。
std::string builtinBaseUrl()
{
#ifdef CCGSL_CLOUD_BASE_URL
    return std::string(CCGSL_CLOUD_BASE_URL);
#else
    return std::string();
#endif
}

std::string builtinAppKey()
{
#ifdef CCGSL_CLOUD_APP_KEY
    return std::string(CCGSL_CLOUD_APP_KEY);
#else
    return std::string();
#endif
}

// 编译期注入的**传输域**基址(照 builtinBaseUrl 的写法,同一个 .local.h)。
std::string builtinTransferBaseUrl()
{
#ifdef CCGSL_CLOUD_TRANSFER_BASE_URL
    return std::string(CCGSL_CLOUD_TRANSFER_BASE_URL);
#else
    return std::string();
#endif
}

// 去掉结尾 '/'。用户手填的 baseUrl 很容易写成 "https://host/" —— 再拼 "/api/v1/..."
// 就会出 "//api/v1",部分反代会 404。这里统一在**唯一取值处**规范化一次。
std::string stripTrailingSlashes(std::string s)
{
    while (!s.empty() && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

} // namespace

CloudEndpoints endpoints()
{
    CloudEndpoints ep;
    // 1) **地址不取运行期配置**(用户拍板:ccgsl 只能连官方域;老配置里的旧地址由
    //    migrateLegacyCloudAddresses() 一次性改写)。⚠ appKey / clientId **不是地址**,
    //    它们的取值逻辑一字未动(仍是"配置 → .local.h → 常量")。
    ep.appKey = CCGSLConfigManager::instance().value("Cloud", "appKey", "");
    ep.clientId = CCGSLConfigManager::instance().value("Cloud", "clientId", "");
    // 编译期本机头文件提供可选配置。
    if (ep.baseUrl.empty()) {
        ep.baseUrl = builtinBaseUrl();
    }
    if (ep.appKey.empty()) {
        ep.appKey = builtinAppKey();
    }
    if (ep.transferBaseUrl.empty()) {
        ep.transferBaseUrl = builtinTransferBaseUrl();
    }
    // 未注入地址时使用官方域名，不读取运行期地址配置。
    if (ep.baseUrl.empty()) {
        ep.baseUrl = kOfficialCloudBaseUrl;
    }
    if (ep.transferBaseUrl.empty()) {
        ep.transferBaseUrl = kOfficialCloudTransferBaseUrl;
    }
    // clientId 没有"编译期注入"这一层:默认值就是 kCloudClientIdDefault 这一个常量。
    if (ep.clientId.empty()) {
        ep.clientId = kCloudClientIdDefault;
    }
    // 5) 规范化**只在这唯一取值处做一次**(调用点不要再各写一遍)。
    ep.baseUrl = stripTrailingSlashes(ep.baseUrl);
    ep.transferBaseUrl = stripTrailingSlashes(ep.transferBaseUrl);
    // 6) 末层保险,**非常规路径**:只在**官方传输域常量本身**被改成空串时才轮到它。
    //    常规兜底是上面第 4 层("一律官方域",**不跟随** account 域);这里不是那条路。
    //    **注意 configured() 的语义不变**:只看 baseUrl(transfer 空不是"未配置")。
    if (ep.transferBaseUrl.empty()) {
        ep.transferBaseUrl = ep.baseUrl;
    }
    return ep;
}

// ---------------------------------------------------------------------------
// 存量地址一次性迁移(用户拍板的"自动改写"):
//   老机器的 CCGSL_Config.json 里可能落着**非官方域**的 Cloud.baseUrl /
//   Cloud.transferBaseUrl(例如自建服务器)。既然地址已不再来自运行期配置,
//   留着它只会误导诊断,所以启动早期把它**改写为官方域并落盘**。
//
// 边界(必须遵守):
//   · **空值不动**(零配置本来就对,不动它 ⇒ 不产生无意义的写盘);
//   · 只改这两个键,**绝不碰** appKey/clientId(它们不是地址,而且 appKey 是凭据形状);
//   · **尽力而为**:任何失败只记日志,绝不影响启动、绝不抛异常;
//   · 日志里**只写域名**,不写任何令牌(本函数根本不读凭据)。
// 返回是否真的发生了改写(自测用它判"没动"与"动了"两条路)。
// ---------------------------------------------------------------------------

// 见头文件声明处的口径说明(6 步裁剪 + 白名单 + 占位符)。故意不引 URL 解析库:
// 老配置可能被手改坏,这段代码要"任何输入都不抛异常、不依赖网络栈"。
std::string addressHostForLog(const std::string& address)
{
    std::string rest = address;
    // 1) scheme:第一个 "://" 之前的部分全丢(没有它 ⇒ 整串就当 authority)。
    const auto scheme = rest.find("://");
    if (scheme != std::string::npos) {
        rest = rest.substr(scheme + 3);
    }
    // 2) userinfo:按**最后一个** '@' 切(密码里可能含 '@',按第一个切会残留)。
    const auto at = rest.rfind('@');
    if (at != std::string::npos) {
        rest = rest.substr(at + 1);
    }
    // 3) 路径 / 查询串 / 片段:第一个 '/', '?' 或 '#' 起全丢。
    const auto cut = rest.find_first_of("/?#");
    if (cut != std::string::npos) {
        rest = rest.substr(0, cut);
    }
    // 4) 端口(只留 host)。IPv6 带方括号 ⇒ 留括号内;不带方括号且有多个 ':'
    //    ⇒ 它本身就是裸 IPv6(没有端口可切),原样保留。
    if (!rest.empty() && rest.front() == '[') {
        const auto close = rest.find(']');
        rest = (close == std::string::npos) ? std::string() : rest.substr(0, close + 1);
    } else {
        const auto colon = rest.find(':');
        if (colon != std::string::npos && colon == rest.rfind(':')) {
            rest = rest.substr(0, colon);
        }
    }
    // 5) 形状白名单:host 只可能是字母/数字/'.'/'-'/'_'/':'/'['/']'。别的字符
    //    (空格、换行、引号、控制符、非 ASCII 字节…)= 形状不可信 ⇒ 占位符。
    //    这一条同时挡住"配置里塞换行伪造日志行"的注入面。
    for (const char c : rest) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) == 0 && c != '.' && c != '-' && c != '_' && c != ':'
            && c != '[' && c != ']') {
            return std::string(kAddressRedactedForLog);
        }
    }
    // 6) 裁完为空(空串 / 只有路径 / 只有 scheme…)⇒ 固定占位符:
    //    绝不把原文的任何字节回写进日志。
    if (rest.empty()) {
        return std::string(kAddressRedactedForLog);
    }
    return rest;
}

bool migrateLegacyCloudAddresses()
{
    bool changed = false;
    std::string detail;
    try {
        auto& cfg = CCGSLConfigManager::instance();
        const std::pair<const char*, const char*> pairs[] = {
            {"baseUrl", kOfficialCloudBaseUrl},
            {"transferBaseUrl", kOfficialCloudTransferBaseUrl},
        };
        for (const auto& p : pairs) {
            const std::string cur = stripTrailingSlashes(cfg.value("Cloud", p.first, ""));
            if (cur.empty() || cur == stripTrailingSlashes(std::string(p.second))) {
                continue; // 空 = 零配置;已是官方域 = 幂等(重复启动不写盘)
            }
            cfg.setString("Cloud", p.first, p.second);
            changed = true;
            if (!detail.empty()) {
                detail += "; ";
            }
            // ⚠ 这里**只能**写 addressHostForLog() 的结果:`cur` 是用户手填的自由
            //    文本(实测形状可以是 https://user:pass@host:8443/path?token=…#frag),
            //    原样拼进来就等于把 userinfo / 查询串抄进日志文件。细节口径见该函数。
            detail += std::string("Cloud.") + p.first + " 旧域=" + addressHostForLog(cur);
        }
        if (changed) {
            // 注:setString 自己就会落盘("Sets and persists"),不需要也不允许再调
            // CCGSLConfigManager::save()(它是 private)。
            CCGSLLogger::instance().info(
                std::string("cloud address migration: 检测到非官方域存量地址,已改写为官方域"
                            "(旧地址只记域名:")
                + detail + ") -> Cloud.baseUrl=" + kOfficialCloudBaseUrl
                + " Cloud.transferBaseUrl=" + kOfficialCloudTransferBaseUrl);
        }
    } catch (...) {
        // 迁移失败不是启动失败的原因:只出声,不打断。
        try {
            CCGSLLogger::instance().warning("cloud address migration failed (ignored)");
        } catch (...) {
        }
    }
    return changed;
}

bool configured()
{
    return !endpoints().baseUrl.empty();
}

} // namespace cloud
} // namespace ccgsl
