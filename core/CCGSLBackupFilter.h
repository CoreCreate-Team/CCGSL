/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档 · 备份内容过滤器(W-C1,SPEC 第 11 节冻结接口)
 *
 * 职责:把一个条目(相对路径 + 是文件还是目录)判成「进备份」还是「不进备份」,
 * 并给出能直接显示给用户的原因。相对路径的写法见下方「给 W-C2 的调用约定」。
 *
 * 为什么单独成文件、而且是**纯逻辑**:
 *   1. 规则表本身是最容易出错、也最该被回归的部分 —— SPEC 8:136 要求「备份包
 *      排除规则有夹具断言(放 logs/x.log、session.lock、crash.dmp 必须不出现)」。
 *      把它与 WinRT/DPAPI/网络那一坨隔开,才能在 macOS 上直接
 *      `clang++ -std=c++20` 跑回归(本文件与 .cpp 不 include 任何 winrt/Windows 头)。
 *   2. 打包方和 UI 方共用的只有这一张
 *      规则表 ⇒ 只留一份,谁都不许再抄一遍(抄一份的下场是两处规则漂移,
 *      和 updater/UpdateProtectedPaths.h:1-14 记录的"清单写两遍"是同一个坑)。
 *
 * 为什么这里只用 std::string 字节操作、**不碰 std::filesystem**:
 *   仓库约定进程内所有路径是 UTF-8 std::string(core/CCGSLEncoding.h:22-31),
 *   而 std::filesystem 的窄字符接口在 Windows 上按 CP_ACP 解释 ——
 *   `serverconfig/生存服/` 这类非 ANSI 路径交给 fs::path 会被解析成乱码。
 *   本层只做「比较」不做「拼接」,因此完全不需要 fs;拼接由上层走
 *   ccgsl::fsPath() 同一个入口。
 *
 * 判定用的语义约定(为什么是这些):
 *   - **大小写不敏感**且 '\\' 与 '/' 等价 —— Windows 文件系统语义,写法照抄
 *     updater/UpdateProtectedPaths.h:44-52 的 firstSegmentLower(按 L"\\/" 切段、
 *     比较前一律小写、混合大小写时判为「保守的那一边」)。
 *   - **只认相对路径**:绝对路径('/' 或 '\' 开头、或 'X:' 盘符)、任何含 ".."
 *     的路径、含控制字符的路径一律排除并写明原因(SPEC 5:112 的白名单校验
 *     拒绝项就是 拒绝 '..'、绝对路径、控制字符)。'.' 段与重复分隔符会被
 *     规范化掉(不是拒绝项,只是噪音)。
 *   - 规则表与 SPEC 第 6 节「默认排除」**逐条同形**(13 条),
 *     excludedRuleCount() 就是这 13;每条规则在 .cpp 的表里带出处。
 *
 * 给 W-C2(打包方)的调用约定 —— relativePath 怎么写:
 *   SPEC 6:117 的默认集合其实是**两棵树**,两棵树都写"相对 CCGSL 数据根"的相对路径:
 *     服务器目录里的东西          → "world/level.dat"、"mods/x.jar"、"server.jar"
 *     每服务器配置(兄弟目录)  → "serverconfig/<服务器名>/CCGSLServerConfig.json"
 *   本层不关心这两棵树怎么落进同一个 zip(那是 W-C2 的事),只认 SPEC 第 6 节那套写法:
 *   所以 serverconfig/<name>/<file> 是**按相对路径第 0 段判定**的固定三段形状。
 *   注意 includeConfig 只关「服务器目录里的 config/」(Minecraft 自己的配置目录);
 *   serverconfig/<name>/ 下的 json 属 SPEC 6:117 的默认包含,不在任何开关之下 ——
 *   关掉 includeConfig 不会把它一起关掉(探针 C17 钉的就是这条边界)。
 */
#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "CCGSLJsonSafe.h" // jget:类型不匹配的配置读**永不抛**(纯头,不依赖 Windows)
#include "nlohmann/json.hpp"

namespace ccgsl {
namespace cloud {

enum class CloudUploadMode { Smart, Full, Custom };

const char* cloudUploadModeName(CloudUploadMode mode);
CloudUploadMode cloudUploadModeFromName(const std::string& name);
bool cloudSmartModeSupportsServer(const ccgsl::json& config);

// 用户勾选(SPEC 11:185-189)。默认值就是契约值,不要改:
//   worlds/mods/plugins/config 默认包含;libraries/versions/核心 jar/运行中数据
//   默认不含(SPEC 6:122 把它们列为「用户可选」)。
struct BackupSelection {
    bool includeWorlds = true;
    bool includeMods = true;
    bool includePlugins = true;
    bool includeConfig = true;
    bool includeLibraries = false;
    bool includeVersions = false;
    bool includeCoreJar = false;
    bool includeRunningData = false;
    // 用户自定义的**相对路径**清单(SPEC 11:188)。语义:命中「该条目本身或它的
    // 后代」(写目录名即含其整棵子树,末尾分隔符可有可无);不做通配符 ——
    // 内置规则的通配语义不扩散到用户输入。不合法的条目(含 '..'/绝对路径)被
    // 忽略,因为任何合法条目都已经过了安全检查,不可能命中它们。
    std::vector<std::string> extraIncludes;
    std::vector<std::string> extraExcludes;
    // 旧配置缺少该字段时保持既有目录选择;手动上传会显式选择模式。
    CloudUploadMode cloudUploadMode = CloudUploadMode::Custom;
};

// 模式只决定本次任务的内容,不绕过路径、内置排除或凭据保护。
// Smart 的 extraIncludes 是正向范围;worldDirs 必须来自该服务器真实 level-name。
BackupSelection selectionForUploadMode(CloudUploadMode mode, const BackupSelection& custom,
                                       const std::vector<std::string>& worldDirs);

// reason 是**静态字符串字面量**(生命周期 = 整个进程),UI 可直接显示;
// 它同时是探针的断言依据:排除类原因一律以命中的规则形状开头
// (例如 "logs/(运行期日志;...)"),包含类原因以"默认包含"或"用户"开头。
struct FilterDecision {
    bool include = false;
    const char* reason = "";
};

// 判定一个条目。判定优先级(高 → 低,顺序即实现顺序):
//   0) 安全闸:不是「安全的相对路径」⇒ 排除。任何开关/白名单都翻不动这条。
//   1) sel.extraExcludes 命中 ⇒ 排除(用户显式排除优先于用户显式包含)。
//   2) 内置排除规则表(13 类;其中 session.lock 一条在 includeRunningData=true
//      时不参与判定)⇒ 排除。**这一条不可被用户包含清单覆盖**(§C-7 的收紧,见下)。
//   3) sel.extraIncludes 命中 ⇒ 包含(用户的逃生舱:可以覆盖第 4 步的可选开关组,
//      但**不能**覆盖第 2 步的内置排除)。
//   4) 可选开关关着且命中该组 ⇒ 排除
//      (world* / mods/ / plugins/ / config/ / libraries/ / versions/ / 服务器根 *.jar)。
//   5) 其余 ⇒ 包含(SPEC 6:117「默认 = 整个服务器目录」)。
//
// §C-7 的收紧(与 SPEC 11 的旧判定顺序**有意不同**,SPEC 修订记录里要写这一条):
//   旧顺序是「extraIncludes(2) → 内置排除(3)」⇒ 用户在目录树上勾 `logs/` 就能把
//   日志打进包,与 SPEC 8:136 的夹具断言(放 logs/x.log、session.lock、crash.dmp
//   必须不出现)正面冲突。按 §C-7 选 (c):用户清单只能盖**可选开关组**,
//   盖不动 13 条内置排除。对既有输入的行为只有**这一类**变了:
//   某条目同时命中「内置排除」和「用户 extraIncludes」时,现在归内置排除。
//   (唯一被本仓代码自动塞进 extraIncludes 的是 level-name 家族:world*/mods 这些
//   都不是内置排除项 ⇒ 打包路径零影响。)
// isDir 只在「核心 jar」一条上参与判定:(服务器根下的) *.jar **文件**才算核心 jar,
// 同名的目录不算。其余规则对文件与目录同值 —— 打包时目录本身也是一个条目,
// 目录与其中文件必须同进同出,否则会留下空目录或漏掉整棵子树。
FilterDecision decideEntry(const std::string& relativePath, bool isDir,
                           const BackupSelection& sel);

// 该条目是否命中内置排除表(13 条;includeRunningData=true 时 session.lock 那条不参与)。
// 为什么对外暴露:① 自测/判据要能区分"这一条是被 §C-7 的内置规则收紧的"还是
// "因为别的原因变了";② UI 要能解释"你勾的这一项为什么还是没进包"。
// 规则表只有一份(decideEntry 与它调的是同一个函数);不安全路径(绝对路径/'..'/
// 控制字符)返回 false —— 那是第 0 步的安全闸,不归内置排除表管。
bool builtinExcluded(const std::string& relativePath, bool includeRunningData);

// 内置排除规则的**类数**(= 13,SPEC 第 6 节「默认排除」的条数)。
// 给 UI 显示「当前排除 N 类文件」。默认关闭的可选开关(libraries/versions/
// 核心 jar/运行中数据)不在这里重复计入 —— 它们在 filterSummary() 里以
// 「=关」的形式另行显示,两处加起来才是用户看到的完整画面。
std::size_t excludedRuleCount();

// 一行的可读摘要,给 UI 与自测读(探针按它断言:含「排除 13 类」;
// includeRunningData=true 时必须出现「可能不一致」的显式提示,SPEC 6:122)。
std::string filterSummary(const BackupSelection& sel);

// ============================================================================
// 凭据剥离与形状扫描(SPEC §A7 现存缺陷 / §B9.3 方案 (b) / §B9.4 闸门 / §B11 判据 7b+10a-10h)
// ============================================================================
//
// **为什么和过滤器共用一个头、一个 TU**:
//   §B11 判据 10f 明写「闸门用的正则/清单必须与判据 7b 是同一份实现(不许两处各写一套
//   —— core/CCGSLBackupFilter.h:13-15 的"抄一份就漂")」。所以"敏感键表 + 形状扫描器"
//   只有这一处定义:收集期的**剥离**与打包后的**闸门**都调它,没有第二份清单。
// **为什么放在这个不 include 任何 winrt/Windows 头的文件里**:纯字节逻辑 ——
//   证据链(红/绿)可以在 macOS 上用 clang++ 直接跑,不必等构建机。
//
// 威胁模型(§A7.1,两条都有代码事实的出处,见下面 kSensitiveKeys 的 source 字段):
//   D-1 Minecraft `server.properties` 的 `rcon.password`;
//   D-2 Palworld `PalWorldSettings.ini` 的 `AdminPassword`(**CCGSL 自己生成明文写回**)。
// 服务端零检查、零脱敏(§B12.0 C5)⇒ 客户端是唯一防线。

// 把敏感键的**值**改写成这个占位符,是**用户可见的错误文案**里回显的形态
// (§A7.3:"不得回显凭据原文"⇒ 文案形如 `rcon.password=<已隐藏>`)。
// 也被扫描器当作「已剥离」标记认得(SPEC §B11-7b 的负向断言里已列 `<redacted>`;
// 本仓再补上自己写出去的这一个,否则"剥离"与"扫描"会自相矛盾 —— 见 .cpp 的说明)。
extern const char* const kRedactedPlaceholder;

// 值的形态(决定"值"这一段怎么取边界):
//   KvEol      = `Key=值`,值到行尾(一行一键:server.properties)
//   KvIni      = `Key=值`,值以 ',' 或 ')' 或行尾终止(一行多键:Palworld 的 OptionSettings=(...))
//   XmlElement = `<Key>值</Key>`(ARK 的 serverconfig.xml 是 XML,不是 key=value)
enum class ValueForm { KvEol, KvIni, XmlElement };

// 一个「已知会承载明文凭据的键」。fileBase 是**文件末段名**(ASCII 小写、精确匹配);
// 不写路径:同一份配置文件换个目录(插件自带副本)一样危险。
struct SensitiveKey {
    const char* fileBase; // 文件末段名(小写)
    const char* key;      // 键名(小写,ASCII;匹配时不区分大小写)
    ValueForm form;       // 值的形态
    const char* keyDisplay; // 命中形状(用户可见的键名/形状 token,例:"rcon.password";
                            // 文案统一拼成「<条目名> 里的 <keyDisplay>」,不含凭据原文)
    const char* source;   // 出处(代码事实优先;外部事实显式标注)
};

// 敏感键表(自测直接遍历它断言"表里每条都能被剥离/被扫到")。
const SensitiveKey* sensitiveKeyTable(std::size_t& count);

// 该条目是否"可能承载凭据"(按末段名)。收集期用它决定"必须走复制"而不是硬链接:
// 改写**硬链接**会连带改掉用户的原始文件 —— 这是 §C-10 点名的技术难点。
bool isCredentialBearingFile(const std::string& relativePath);

// 收集期剥离(§B9.3 方案 (b),"改写副本"):把已知敏感键的**值**清空,
// **只动值、不动键名与文件其它字节**(CRLF / 编码 / BOM 一律原样保留)。
// 返回 true = 内容确实被改过 ⇒ 调用方必须**写一个新文件**进 staging(不许硬链接)。
// notes 追加人类可读的"剥离了什么"(不含凭据原文;给日志与 UI 用)。
bool redactCredentialsInText(const std::string& relativePath, std::string& text,
                             std::vector<std::string>& notes);

// 一次命中。**用户可见部分不含凭据原文** —— entry 是条目名,shape 是键/形状名,
// 两者都不含值(SPEC §7.3 的日志纪律:只写掩码/长度/状态码)。
struct CredentialHit {
    std::string entry; // 包内条目名(相对路径)
    std::string shape; // 命中形状
    long long line = 0;// 1 起(同一个条目里的第几行)
};

// fail-closed 闸门的扫描器(流式:块进块出,不整包进内存)。
// 与 redactCredentialsInText **共用**敏感键表与形状判定(判据 10f)。
class CredentialScanner
{
public:
    void beginEntry(const std::string& entryName);
    void feed(const char* data, std::size_t len);
    void endEntry();
    bool hit() const { return !m_hits.empty(); }
    const std::vector<CredentialHit>& hits() const { return m_hits; }

private:
    void processLine(const char* begin, const char* end, bool truncated);
    void flushPending(bool eof);

    std::string m_entry;
    std::string m_pending;   // 跨块的半行
    long long m_line = 0;
    bool m_binary = false;   // 该条目看起来是二进制(见 .cpp 的说明:只影响"通用形状")
    long long m_seen = 0;    // 该条目已喂字节数(判"看起来是二进制"只看开头)
    std::vector<CredentialHit> m_hits;
};

// 命中时的错误串前缀(结构化判定;UI/自测按它分派,不靠中文子串猜)。
extern const char* const kCredentialBlockedPrefix; // "credential_blocked:"

// 用户可见文案(判据 10b = 10g 三要素,缺一不可):
//   ① 哪一项(**文件名 + 命中形状**) ② 已中止上传 ③ "不会被上传"的明确承诺;
// 且**不含凭据原文**。多卷命中时另有"整份已放弃并删除"的说法(§C-18(b));
// **不许**出现"已删除/未上传任何内容"这类在 (a) 口径下不准确的说法(判据 10h)。
std::string credentialBlockedMessage(const std::vector<CredentialHit>& hits);

// 多卷命中闸门时的补充文案(§C-18(b) 已裁定:整份放弃并删除)。
// **cloudDeleted 是真话参数**:DELETE 失败时不许说"云端已一并删除"(判据 10h 的红线:
// 文案必须与实际发生的事一致),那时要给用户一个可执行动作。
std::string credentialAbandonNote(bool cloudDeleted);

// 「恢复后需要重设 RCON」的指引。**判据**就在这个字符串上:负控制(把 RCON 密码
// 剥成空之后服务器还能不能起)的结论无论哪一边,恢复侧都必须显示这一句,
// 不许让它静默变成一个起不来的服务器。
extern const char* const kRestoreGuidanceRcon;

// ============================================================================
// 每服务器「备份内容选择」:持久化 + 与冻结接口的合并(SPEC §B8.3 / §B8.5 / §B8.6,P2)
// ============================================================================
//
// **落点**:serverconfig/<name>/CCGSLServerConfig.json 的 extra_data.backup_content。
// 为什么是这里(SPEC §B8.3 给的三个代码事实,逐条能查):
//   1. 它天然是「每服务器」的,而且**已经在备份范围内**(收集的第二棵树,
//      core/CCGSLCloudBackup.cpp:578-592)⇒ 选择自己会随备份上云,换设备后自动回来,
//      不需要为它单独设计传输。
//   2. extra_data 是自由 json 对象,ServerConfig::toJson/fromJson 对它**整体透传**
//      (core/CCGSLServerManager.cpp:33,60-62)⇒ 加一个键不用改任何序列化代码,
//      也不会被 normalizeServerDefaults(只补 icon/memory_unit)碰到。
//   3. 不会被别的写者冲掉(写者都是 read → 改 → write)—— 但**有一条不变量**:
//      任何"改服务器设置"的路径**不许**从零构造 ServerConfig 再写,那会整份替换
//      extra_data(用户的选择、external_dir、server_id 一起丢)。由
//      extraDataPreserved() 判定 + CCGSLServerManager::writeServerConfig 的响亮告警钉住。
//
// **为什么这些函数也放在这个"不依赖 Windows"的文件里**:
//   §H.3 明写"backup_content → BackupSelection 的合并可以在 macOS 上先钉住"。
//   本层只做 json ⇄ 结构体 + 判定:不碰 std::filesystem、不碰 winrt(与 decideEntry
//   同一条纪律)。真正的读/写文件是 core/CCGSLBackupContentStore.h(Windows 侧薄适配层)
//   调 CCGSLServerManager::readServerConfig/writeServerConfig 完成的。
//
// **backup_content 的形态**(SPEC §B8.3 的 5 个键 + 本仓的 1 个可选扩展):
//   { "version":1, "mode":"dirs", "include":[...], "exclude":[...], "updatedAt":"...",
//     "migratedFrom":"auto.sel",       // 一次性迁移标记(§C-6)
//     "switches":{ 8 个开关 } }        // ← 本仓扩展,见下
// 为什么需要 switches(请评审):§B8.3 让迁移把 8 开关"展开成目录名",但展开
// **表达不了**两件事:① 根 `*.jar` 是通配,而用户清单语义**不支持通配符**(本文件
// :66-69),只能换成具体的 core_file_name,"根下所有 jar"这个语义就丢了;
// ② 开关为**关**时,展开只能靠"不加进 include"来表达 ⇒ 等价性反而依赖"第 4 步的
// 开关仍然关着"。于是迁移产物把 8 开关**原样**带上(switches),同时按 §B8.3 展开
// include/exclude —— 展开是给目录树 UI 读的可读投影,**权威是 switches**。
// 不带 switches 的内容(= 目录树勾出来的新内容)走 dirsModeSwitchBaseline()。
//
// **与 SPEC §B8.5 第 3 条的偏离(已核对,理由如下,请评审)**:
//   SPEC 写"includeXxx 开关 = 全部 true(让第 2 步 extraIncludes 决定)"。照字面做
//   会**同时**撞上两件事:
//     a) 开关全 true ⇒ 用户**没勾**的 config/、libraries/、versions/、根 *.jar 会从
//        第 4 步漏到第 5 步被"默认包含" ⇒ 与 §B11 判据 8②「解开 zip ⇒ 包内**只有**
//        world/ 与 mods/(+ 必要根文件)」正面冲突;
//     b) 开关全 false 也不行:收集阶段按 includeWorlds 决定把 level-name 家族塞进
//        include 还是 **extraExcludes**(core/CCGSLCloudBackup.cpp:146-158
//        applyWorldNameGap;core/CCGSLCloudParts.cpp:487-493 有一份同形的副本)
//        ⇒ includeWorlds=false 会把用户勾的 world/ **反向排除**,同样撞判据 8②。
//   ⇒ 目录模式(dirs)的开关基线 = **只有 includeWorlds 保持 true,其余可选组一律关**
//     (dirsModeSwitchBaseline())。没勾的留在外面靠第 4 步的开关挡,勾了的靠第 3 步
//     extraIncludes 放行(C-7 保证内置排除不被放行,可选开关可以)。

// 键名/取值(单一来源):UI、自测、迁移、未来 manifest 一律从这里取,不许各写一份字面量。
inline constexpr auto kBackupContentKey = "backup_content";
inline constexpr auto kBackupContentModeDirs = "dirs";
inline constexpr auto kBackupContentMigratedFromAutoSel = "auto.sel";
inline constexpr int kBackupContentVersion = 1;

// 迁移/生成内容时要的几个"目录之外"的输入(纯函数拿不到文件系统,由调用方喂)。
struct MigrationInputs {
    // level-name 家族。空 ⇒ 用 Minecraft 默认的 {"world","world_nether","world_the_end"}
    // (与 core/CCGSLCloudBackup.cpp:136 的缺省一致)。
    std::vector<std::string> worldDirs;
    // ServerConfig 的 core_file_name。根核心 jar 在"用户清单不支持通配符"的前提下
    // 只能按**具体文件名**表达;留空 ⇒ 这一项展开不出来(不报错,只是表达不了)。
    std::string coreJarName;
};

// 一次读的结果。**present=false 表示"json 里没有这一项"**,调用方必须走兜底默认值
// (§B11 判据 8④),**绝不许**把"缺字段"当成"全不选"。
struct BackupContent {
    bool present = false;
    // 形状是否合法。false ⇒ 只读(可按兜底判定),但**不许回写覆盖** ——
    // 损坏的原文留着给人查,也避免把用户的未知选择静默清掉。
    bool wellFormed = true;
    int version = kBackupContentVersion;
    std::string mode; // "dirs";未知值按 dirs 处理(前向兼容:不认识就当目录模式)
    std::vector<std::string> include;
    std::vector<std::string> exclude;
    // 8 开关基线。**只有 hasSwitches=true 时它是权威**(迁移产物与"预设按钮"会带它)。
    bool hasSwitches = false;
    BackupSelection switches;
    std::string migratedFrom;      // "auto.sel" = 由旧全局 auto.sel 迁移而来(一次性标记)
    std::string updatedAt;         // 可空;**迁移产物留空**(不写墙钟 ⇒ 两次迁移字节相同,幂等可验)
    ccgsl::json raw = ccgsl::json::object(); // 原样保留未认识的键:回写时以它为基础
};

// 读 extra_data.backup_content。error 非空 ⇒ 形状损坏(响亮:调用方要显示出来)。
BackupContent readBackupContent(const ccgsl::json& extraData, std::string& error);
// 读整个 serverconfig/<name>/CCGSLServerConfig.json(extra_data 缺失/不是对象 ⇒ present=false)。
BackupContent readBackupContentFromServerConfig(const ccgsl::json& serverConfigJson,
                                                std::string& error);
// 序列化这一项(updatedAt/migratedFrom 为空则**不写那个键**)。
ccgsl::json backupContentToJson(const BackupContent& content);

// **写**:只改 extra_data.backup_content 这一项 + 只改 extra_data 这一层,
// 其余字段(含 extra_data 的其它键)**逐字不动**。返回 true = 真的改了
// (false = 内容本来就一样 ⇒ 调用方**不要**落盘:幂等的实现依据,也是"两次迁移
// 结果一致"与包内确定性的依据)。
bool applyBackupContentToServerConfig(ccgsl::json& serverConfigJson, const BackupContent& content);

// 判据 8① 的比对基准:「除 backup_content 外」的**规范化** JSON(键序归一后 dump)。
// 两次调用结果相等 ⇒ 文件里其余字段一字未变。
std::string serverConfigFingerprintWithoutBackupContent(const ccgsl::json& serverConfigJson);

// 不变量:改配置不许丢 extra_data(§B8.3 点名的唯一风险)。
// onDisk = 落盘前读到的 json,incoming = 即将写回的 json;
// 返回 false 时 lost 填入消失/被改的键(给日志与自测用,不含凭据)。
bool extraDataPreserved(const ccgsl::json& onDisk, const ccgsl::json& incoming, std::string& lost);

// 该条目是否命中**用户的显式清单**(extraIncludes 语义:命中"该条目本身或它的后代",
// 末尾分隔符可有可无,不做通配符)。**单一实现**:decideEntry 的第 3 步与包内清单
// (P3)的 explicit 标记都走它 —— 不许在别处抄第二份匹配规则(抄一份就漂)。
bool listedAsUserEntry(const std::vector<std::string>& list, const std::string& relativePath);

// 8 开关 + 两个清单的 JSON 快照(键名与落盘/迁移/调度器**同一张表**)。
// 用途:P3 包内清单要记录"本次生效的选择"(含 switches 若存在)而不另造一套键名。
ccgsl::json backupSelectionToJson(const BackupSelection& sel);
// 反向:从快照读回(malformed = 形状不符:非对象/键值不是布尔/清单里有非字符串)。
BackupSelection backupSelectionFromJson(const ccgsl::json& v, bool& malformed);

// dirs 模式的开关基线(见文件头「与 SPEC §B8.5 第 3 条的偏离」)。
BackupSelection dirsModeSwitchBaseline();

// 内容 ⇒ 直接喂 decideEntry 的 BackupSelection(§B8.5 的合并,**唯一实现**)。
// 注意:content.include/exclude 是**权威**;hasSwitches=true 时开关也来自内容。
// content.present==false(没有这一项)⇒ 返回 SPEC 契约默认值,**不是「全不选」**。
BackupSelection selectionFromBackupContent(const BackupContent& content);

// 旧 8 开关 ⇒ 每服务器的 dirs 内容(§B8.3 的迁移展开,单向)。
// 语义与 core/CCGSLCloudBackup.cpp:146-158 applyWorldNameGap 逐条对齐:
//   includeWorlds=true ⇒ level-name 家族进 include,false ⇒ 进 exclude。
// 关着的开关**绝不**展开成 exclude(否则 C-7 收紧后第 1 步会把用户 extraIncludes
// 想救的目录排掉,与旧行为不等价)。
BackupContent backupContentFromSelection(const BackupSelection& sel, const MigrationInputs& inputs);

// 从 serverconfig/<name>/CCGSLServerConfig.json 取迁移输入(纯读取:core_file_name)。
MigrationInputs migrationInputsFromServerConfig(const ccgsl::json& serverConfigJson);

// 旧全局 cloud_backups.json(整个文件的**原文**)里 auto.sel 的状态。
enum class LegacyAutoSelState {
    Missing,     // 文件不存在(原文为空串)⇒ 没有旧数据要迁
    Unreadable,  // 文件在但解析不了/形状坏 ⇒ **响亮**:不许用默认值去覆盖任何服务器配置
    NoSelection, // 文件在、根是对象,但没有 sel 对象 ⇒ 今天的调度器也是用契约默认值
    Readable,    // 有 sel:按它迁移(= 旧用户既有选择)
};
LegacyAutoSelState readLegacyAutoSelection(const std::string& cloudBackupsJsonText,
                                           BackupSelection& out, std::string& detail);

// 两个真相源的权威排序(§B8.6)在这里落地(唯一实现)。
enum class SelectionSource {
    BackupContent,       // 该服务器自己的 extra_data.backup_content(权威)
    LegacyAutoSelection, // 旧全局 auto.sel(只在 backup_content 缺失时兜底)
    ContractDefaults,    // SPEC 第 11 节的冻结默认值(§B11 判据 8④)
};

struct SelectionResolution {
    BackupSelection sel; // 直接喂 decideEntry 的那一份
    SelectionSource source = SelectionSource::ContractDefaults;
    BackupContent content;        // source==BackupContent/LegacyAutoSelection 时有效
    bool needsPersist = false;    // true ⇒ 调用方应把 content 写回该服务器(一次性迁移,§C-6(a))
    bool legacyUnreadable = false;// 旧文件损坏:必须显示 detail,**且不写任何配置**
    bool contentCorrupt = false;  // 该服务器的 backup_content 形状坏:只读、不回写,必须显示 detail
    // ★ 缺口修复(2026-09-22):磁盘上那份配置**读不出来**(解析失败/根不是对象),
    //   于是这份解析结果来自"回退拷贝"。此时:
    //     ① UI 必须显示 configFileDetail(响亮);
    //     ② **禁止回写**(allowWriteBack=false / needsPersist=false)。
    bool configFileUnreadable = false;
    bool allowWriteBack = true;
    std::string configFileDetail; // 响亮文案(可显示;不含凭据)
    std::string detail;           // 可显示的原因(不含凭据;空 = 无异常)
};

// ===== 缺口修复:磁盘配置读不出来 ⇒ 响亮 + 禁止回写(纯逻辑,可判) =====
//
// 真机实测:把某服务器配置写成非法 JSON 时,readServerConfig() 会静默回退到全局列表
// 里的同一份拷贝 ⇒ 卡片正常显示、没有只读提示,且下一次保存会把回退内容写回磁盘。
// 下面这个函数把"读磁盘那一步"的结论并进解析结果:
//   ① configFileUnreadable=true + configFileDetail 填成**响亮的人话**;
//   ② allowWriteBack=false,并把 needsPersist 清掉(回退内容绝不许覆盖用户文件)。
// 返回 false = 这一份结果**不允许写回**(调用方必须放弃 save)。
bool markSelectionConfigUnreadable(SelectionResolution& out, const std::string& detail);

// 解析权威选择:
//   1. backup_content 存在且形状合法 ⇒ 权威(§B8.6 第一行),needsPersist=false;
//   2. backup_content 形状坏 ⇒ **不回写**;auto.sel 可读则按它、否则按契约默认值,
//      两者都把 contentCorrupt=true + detail 填上;
//   3. backup_content 缺失:auto.sel 可读 ⇒ 生成迁移内容(migratedFrom="auto.sel")
//      且 needsPersist=true;auto.sel 缺失/无选择 ⇒ 契约默认值,不写;
//      auto.sel 损坏 ⇒ 契约默认值 + legacyUnreadable=true + detail,**不写**
//      (「响亮处理,不静默清空用户选择」:损坏时绝不用默认值去覆盖任何服务器配置)。
SelectionResolution resolveBackupSelection(const ccgsl::json& serverConfigJson,
                                           const std::string& cloudBackupsJsonText,
                                           const MigrationInputs& inputs);

// "这台服务器已经迁过了吗":该校自己已经有 backup_content 就算迁过
// (标记就落在内容自己身上,migratedFrom 说明它从哪来)。
// 为什么不做"全局迁移标记":cloud_backups.json 是**整文件重写**的
// (core/CCGSLCloudBackupStore.cpp:179-190),往里加顶层键属于第二个真相源,
// 且迁移本身不需要写它 ⇒ 一次迁移只碰该服务器自己的配置文件。
bool backupContentMigrationDone(const ccgsl::json& serverConfigJson);

} // namespace cloud
} // namespace ccgsl
