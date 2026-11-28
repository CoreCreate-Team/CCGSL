/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档:服务端基址 / AppKey 的取值来源(SYNC-11 冻结接口)。
 *
 * 取值顺序(与 SPEC 第 11 节一致;**优先级层数不变**,只换了第三层的终值):
 *   1) 运行期配置 Cloud.baseUrl / Cloud.appKey(用户可改,见 CCGSLConfigDefaults.cpp)
 *   2) 编译期 core/CCGSLCloudConfig.local.h(**不跟踪**,构建脚本 scp 注入)
 *   3) **官方域名常量**(kOfficialCloudBaseUrl / kOfficialCloudTransferBaseUrl,本文件)
 *
 * 新语义(云存档改成"用户不需要填服务器地址"之后):
 *   · Cloud.baseUrl = "" **不再**表示"未配置",而是"用官方默认" ⇒ configured() 恒为真;
 *     "未配置时一个字节都不发"那条纪律只在核心里作为**防御性死代码**保留
 *     (core/CCGSLBrowserLogin.cpp / core/CCGSLAuthClient.cpp 的 kNoServerText)。
 *   · 官方域名是**编译期兜底,不露 UI**(设置页云存档分节无地址字段,云存档页也没有
 *     地址框),但仍可被运行期配置 / .local.h 覆盖(联调、换域名、排障用;
 *     配置文件只在启动期装载 ⇒ 改文件要**重启进程**才生效)。
 *
 * 仓库铁律:源码里**不出现任何真实地址/Key**(见 SPEC 第 7 节第 1 条)。
 * 它的适用范围是**按部署实例变化的基址与第三方厂商密钥**;本家官方域名
 * (account.coreyun.net / saves.coreyun.net)与 core/CCGSLLocalAgent.h 的
 * kOfficialAiBaseUrl 同构,属**部署级常量**(下文两处 inline constexpr 定义)。
 * appKey 仍然遵守该铁律:没有兜底,空 = 无。
 *
 * 路径约定:一律 UTF-8 std::string(经 dataPath()/utf8ToWide() 转宽),禁止 path::string()。
 */
#pragma once

#include <string>

namespace ccgsl {
namespace cloud {

// 云存档 clientId:站点(NUXT_LOGIN_CLIENT_ID)与服务端(绑进一次性授权码后
// **逐字节**比对)与客户端三方共用的**身份常量**。默认值**只在这里出现一次**。
// 站点侧同值断言见 ccgsl-account-web/test/config.test.ts:234
// (`DEFAULT_PRIVATE_CONFIG.loginClientId == 'ccgsl-desktop'`);
// 服务端走查原文见 ccgsl-cloudsave/README.md:106,111。三处钉同一个字面量。
inline constexpr char kCloudClientIdDefault[] = "ccgsl-desktop";

// 云存档官方域名(**部署级常量**,两个域名各只在这里出现一次):
//   account  域 —— 登录页(<base>/login)与 /api/v1/auth/*、会话/配额/备份管理/运维详情;
//   transfer 域 —— **只做字节**(上传/下载的分片路径),不承载任何账号动作。
// 用途:endpoints() 的**终值兜底**。用户拍板"ccgsl 只能连官方域"之后,
// **运行期配置不再是地址来源**(老配置里的存量值由 migrateLegacyCloudAddresses()
// 在启动早期改写为官方域),因此这里的常量就是正常运行时的终值。
// 唯一覆盖通道:**编译期 .local.h**(本地调试走它)+ 自测进程内 override;
// 覆盖通道不露 UI(设置页无地址字段,云存档页也没有地址框)。
// 先例:core/CCGSLLocalAgent.h 的 kOfficialAiBaseUrl(官方 AI 域,同构做法)。
inline constexpr char kOfficialCloudBaseUrl[] = "https://account.coreyun.net";
inline constexpr char kOfficialCloudTransferBaseUrl[] = "https://saves.coreyun.net";

// 两个基址的分工(SPEC §17 归属表的客户端侧口径):
//   所有只读元数据与账号动作走基址 A(account);只有"上传/下载字节路径"走基址 T(transfer)。
struct CloudEndpoints {
    std::string baseUrl; // 基址 A:**account 域**(登录/会话/配额/备份管理/运维详情)。
                         // 形如 "https://host:port",**不含**结尾 '/'(规范化后)
    std::string appKey;  // 编译期注入的客户端 AppKey(可为空)
    // 基址 T:**transfer 域**(上传/下载字节路径)。运行期与 .local.h 都为空 ⇒
    // **官方传输域常量** kOfficialCloudTransferBaseUrl;连官方常量也空(只在有人把它
    // 改成空串时才可能)才回退 baseUrl。回退顺序在 endpoints() 里一次做完。
    std::string transferBaseUrl;
    // 三方共用的 clientId。空 ⇒ 回退 kCloudClientIdDefault(**绝不留空**:
    // 空值必然 invalid_grant 且会把短信白花掉)。
    std::string clientId;
};

// 取值链(**用户拍板**:ccgsl 只能连官方域):
//   自测进程内覆盖(仅测试进程,生产不激活)→ 编译期 .local.h → 官方域名常量。
// ⚠ **运行期配置不再是地址来源**:Cloud.baseUrl / Cloud.transferBaseUrl 改不动地址,
//   老配置里的存量值由 migrateLegacyCloudAddresses() 在启动早期改写为官方域。
// 每次都重新求值(配置文件只在启动期装载 ⇒ 改文件要重启进程才生效)。
CloudEndpoints endpoints();

// baseUrl 非空。装上官方兜底之后**恒为真**(保留它:调用点的闸门语义没变,
// 而且把兜底改回空串时这些闸门要能立刻恢复作用)。
bool configured();

// 存量地址一次性迁移:Cloud.baseUrl / Cloud.transferBaseUrl 非空且非官方域 ⇒
// 改写为官方域并落盘(空值不动;幂等;**尽力而为**:失败只记日志、不影响启动)。
// 返回是否真的改写过。调用点:App::initCoreServices() 的云存档初始化旁。
// ⚠ 日志**只写域名**:旧地址是用户手填的自由文本,裁剪口径见 addressHostForLog()。
bool migrateLegacyCloudAddresses();

// 地址形状不可信(裁完为空,或含 host 不该有的字符)时,写进日志的**固定占位符**。
// 有了它,"裁不出 host"这条分支**绝不**回写原文的任何字节。
inline constexpr char kAddressRedactedForLog[] = "<无法解析的地址>";

// **日志脱敏口径**(纯函数,无 IO、不抛异常):把一条地址裁成 host。
// 为什么必须有它:Cloud.baseUrl / Cloud.transferBaseUrl 是**用户手填的自由文本**,
// 存量值的实测形状可以是 `https://user:pass@host:8443/path?token=…#frag` ——
// 原样写进日志等于把 userinfo / 查询串抄进日志文件(日志会被贴进工单/报告)。
// 诊断只需要"从哪个域迁过来的",所以按下面的顺序裁,只留 host:
//   1) 丢 scheme(第一个 "://" 之前的部分);
//   2) 丢 userinfo(按**最后一个** '@' 切 —— 密码里可能含 '@',按第一个切会残留);
//   3) 丢路径 / 查询串 / 片段(第一个 '/', '?' 或 '#' 起全部丢弃);
//   4) 丢端口(IPv6 字面量 `[::1]:8080` ⇒ 留 `[::1]`;裸 IPv6 没有端口可切 ⇒ 原样);
//   5) 白名单校验:结果只允许字母/数字/'.'/'-'/'_'/':'/'['/']',别的字符(空格、
//      换行、引号、控制符)= 形状不可信 ⇒ 占位符(顺带挡掉"塞换行伪造日志行");
//   6) 裁完为空 ⇒ 占位符。
std::string addressHostForLog(const std::string& address);

} // namespace cloud
} // namespace ccgsl
