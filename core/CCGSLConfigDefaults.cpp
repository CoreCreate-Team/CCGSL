// core/CCGSLConfigDefaults.cpp - 全局配置的默认键表(**纯数据**,75 行)。
//
// F-82:这张表原先埋在 CCGSLConfigManager.cpp 的 initialize() 里(那个函数
// 同时装着「补默认值」与「AIAnalyzer → AiDirect 迁移」两件事)。搬到独立
// TU 后,改默认值不再碰迁移逻辑(变化轴隔离),正文**逐字节搬运**。
//
// 消费者:CCGSLConfigManager::initialize()(启动必跑,AppInit.cpp 调用)。

#include "pch.h"

#include "CCGSLConfigDefaults.h"

#include "CCGSLCloudConfig.h" // kCloudClientIdDefault(唯一默认值处)

namespace ccgsl {
namespace configdetail {

nlohmann::json defaultConfigTable()
{
    const json defaults = {
        {"Server", {
             {"autoRunLastServer", false},
             {"autoStartServers", "[]"},
             {"acceptAllMojangEula", false},
             {"sendStopInsteadOfKill", true},
             {"restartServerWhenCrashed", false},
             {"dirPromptDone", false}, // 首次开服目录选择弹窗是否已完成
         }},
        {"Steam", {
             {"steamGridDbApiKey", ""},
             {"steamCmdPath", ""},
         }},
        {"ConfigureServer", {
             {"newServerType", "Default"},
             {"onlySaveGlobalServerConfig", false},
             {"clearAllNewServerConfigInProgram", false},
         }},
        {"Download", {
             {"downloadSource", "CoreYun"},
             {"useBMCLAPI", true},
             {"useBMCLAPIForForge", true},
             {"useBMCLAPIForNeoForge", true},
             {"alwaysAskSaveDirectory", false},
             {"saveSameFileException", "ask"},
             {"downloadThreads", 16},
             {"forceParallelDownload", false},
         }},
        {"ModpackConverter", {
             {"CurseForgeApiKey", ""},
             {"MirrorBmclapi", true},
             {"FilterHashModrinth", true},
             {"FilterMixin", true},
             {"FilterMcmod", false},
             {"FilterCommunityDb", false},
             {"CommunityDbUrl", ""},
         }},
        {"Console", {
             {"outputDeEncoding", "ansi"},
             {"inputDeEncoding", "follow"},
             {"quickMenu", true},
             {"clearConsoleWhenStopServer", false},
         }},
        {"QFluentWidgets", {
             {"ThemeMode", 2}, // 0=Light 1=Dark 2=System(见 ccgsl::ui::ThemeMode);JSON 仍存 int
             {"ThemeColor", "#19e8a2"},
         }},
        {"Software", {
             {"startOnStartup", false},
             {"language", "zh_CN"},
             {"devMode", false},
         }},
        {"Other", {
             {"enableExperimentalFeatures", false},
             {"lastServer", ""},
             {"oldExecuteable", ""},
             {"updateRepo", "shanghai-xinchuang-and-network/ccgsl"},
             {"updateBase", "https://gitee.com"},
             // 已弹过更新日志的版本号:同一个版本的更新说明只弹一次。
             {"lastShownChangelogVersion", ""},
         }},
        {"MCP", {
             {"enabled", true},
             {"port", 8700},
         }},
        {"AiDirect", {
             // AI 服务器助手有**两条通道**(命名语义不变:apiKey 为空 = 官方通道):
             //   · 官方 AI 服务:登录 CCGSL 通行证后由服务端下发地址/模型/凭据
             //     (core/CCGSLAiAccount.h)。⇒ **本块里没有、也不许有官方域名**:
             //     地址不是可配置项,用户在界面上也不需要知道它;
             //   · 自有 OpenAI 兼容服务:用户在本页填地址/模型/Key。
             // baseUrl 的默认值改成**空串**(照 Cloud.baseUrl 的先例:这个键自身
             // 不再携带任何默认域名)。留空时由 resolveAiEndpoint() 兜到
             // kSelfHostedDefaultBaseUrl(与旧默认值逐字相同 ⇒ 行为零变化)。
             {"baseUrl", ""},
             {"apiKey", ""},
             // 自有服务商的默认模型。官方通道的模型由服务端下发,**不读这个键**
             // (所以服务端换模型不需要发版)。
             {"model", "deepseek-chat"},
             {"prompt", ""},
             // 「官方 AI 服务条款已接受」标记:键名沿用(HISTORY 里的旧名字),
             // 免得为改名写一次配置迁移;语义已从旧官方服务平移到新官方服务。
             {"officialTermsAccepted", false},
         }},
        {"Cloud", {
             // 云存档(SPEC 第 11 节)。键名与 ccgsl::cloud::endpoints() /
             // AutoBackupConfig / BackupSelection 一一对应,C2/C3 直接读这组键。
             //
             // baseUrl 的默认值仍然留空,但**空不再表示"未配置"**:现在等于
             // "用官方默认" —— 空串会被 ccgsl::cloud::endpoints() 兜到
             // core/CCGSLCloudConfig.h 的 kOfficialCloudBaseUrl(官方 account 域;
             // **编译期兜底,不露 UI**:设置页云存档分节无地址字段,云存档页也没有地址框)。
             // 取值顺序:本节的值(运行期覆盖)→ 编译期 .local.h → 官方域名常量。
             // ⚠ 与 appKey 不同:appKey **没有**兜底(空 = 无),仍然遵守
             //    "源码里不出现任何第三方厂商地址/Key"(SPEC 第 7 节第 1 条)。
             {"baseUrl", ""},
             {"appKey", ""},
             // 传输域基址(SPEC §17):上传/下载的**字节路径**走它;留空 ⇒ 先兜到
             // kOfficialCloudTransferBaseUrl(官方 saves 域),该常量也为空才回退 baseUrl
             // (兜底顺序在 ccgsl::cloud::endpoints() 里做一次)。
             {"transferBaseUrl", ""},
             // 三方共用的身份常量(SPEC §17.2):站点 NUXT_LOGIN_CLIENT_ID、服务端
             // 绑进一次性授权码、客户端兑换时回传 —— 三处必须**逐字节**相同。
             // 默认值只有一处定义:core/CCGSLCloudConfig.h 的 kCloudClientIdDefault。
             // 部署级常量:改站点那个键时同步改这里。
             {"clientId", cloud::kCloudClientIdDefault},
             // --- AutoBackupConfig ---
             {"autoBackupEnabled", false},
             {"dailyAt", "04:00"},   // 每日备份时刻(HH:MM,本地时间)
             {"intervalMinutes", 0}, // >0 时按间隔备份;与 dailyAt 同时生效
             {"keepCount", 7},       // 保留份数(0 = 不清理)
             {"servers", "[]"},      // 参与自动备份的服务器名 JSON 数组(空 = 全部)
             // --- BackupSelection(默认勾选 = SPEC 第 6 节的默认包含项)---
             {"includeWorlds", true},
             {"includeMods", true},
             {"includePlugins", true},
             {"includeConfig", true},
             {"includeLibraries", false},
             {"includeVersions", false},
             {"includeCoreJar", false},
             {"includeRunningData", false},
             // 额外包含/排除的相对路径(JSON 数组字符串,与 Server.autoStartServers 同约定)。
             {"extraIncludes", "[]"},
             {"extraExcludes", "[]"},
         }},
    };
    return defaults;
}

} // namespace configdetail
} // namespace ccgsl
