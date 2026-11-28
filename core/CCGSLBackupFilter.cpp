/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档 · 备份内容过滤器实现(W-C1)。头文件里写了「为什么」,这里写「依据哪一条」。
 *
 * 硬约束:本文件不 include 任何 winrt/Windows 头(连 pch.h 也不含 —— 工程对它单独
 * 用 <PrecompiledHeader>NotUsing</PrecompiledHeader>,理由见下),也不碰
 * std::filesystem —— 过滤规则本身必须能在 macOS 上单独编译回归。
 *
 * 规则表的**唯一权威**是 ccgsl-cloudsave-SPEC.md 第 6 节(默认排除清单)与
 * 第 11 节(冻结接口);每条规则的出处写在 $kExclusionRules 的 source 字段里,
 * 照 scripts/build_windows.ps1:437-440 的「表里每一条都要有出处,不凭印象加」。
 */

// 纯逻辑模块不包含 Windows/PCH 头。MSVC 项目须使用 NotUsing，
// 不能通过条件包含 pch.h 兼容不同平台，否则 /Yu 会跳过条件指令。

#include "CCGSLBackupFilter.h"


#include <algorithm>
#include <cstddef>
#include <cctype>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace ccgsl {
namespace cloud {
namespace {

// ===== 一、路径规范化与安全检查 =============================================

// 规范化 + 安全检查一次做完。key 只在 safe==true 时有效。
// 拒绝项(SPEC 5:112「拒绝 '..'、绝对路径、控制字符」+ 空路径):
//   - 空串 / 规范化后为空(例如 "." 或 "./")
//   - '\\' 或 '/' 开头(绝对路径,也涵盖 \\server\share 与 \\?\C:\)
//   - 'X:' 盘符开头
//   - 任何一段是 ".."
//   - 任何字节 < 0x20 或 == 0x7F(控制字符)
// 只是噪音、不算拒绝项的:"." 段、重复分隔符、末尾分隔符、反斜杠。
struct Analyzed {
    std::string key;
    bool safe = false;
};

Analyzed analyze(const std::string& raw)
{
    Analyzed out;
    if (raw.empty()) {
        return out; // 空路径不是合法条目
    }
    for (const char ch : raw) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u < 0x20 || u == 0x7F) {
            return out; // 控制字符(SPEC 5:112)
        }
    }

    std::string slashed;
    slashed.reserve(raw.size());
    for (const char ch : raw) {
        slashed.push_back(ch == '\\' ? '/' : ch);
    }
    // 绝对路径 / UNC:任何以分隔符开头的东西(比较必须在折叠分隔符之前做,
    // 否则 "/abs/path" 会被折叠成 "abs/path" 而丢掉"绝对"这个事实)。
    if (slashed.front() == '/') {
        return out;
    }
    if (slashed.size() >= 2 && slashed[1] == ':' &&
        ((slashed[0] >= 'a' && slashed[0] <= 'z') || (slashed[0] >= 'A' && slashed[0] <= 'Z'))) {
        return out; // 盘符路径(SPEC 5:112 绝对路径)
    }

    std::string key;
    key.reserve(slashed.size());
    std::size_t pos = 0;
    while (pos <= slashed.size()) {
        const std::size_t slash = slashed.find('/', pos);
        const std::size_t end = (slash == std::string::npos) ? slashed.size() : slash;
        const std::string seg = slashed.substr(pos, end - pos);
        if (seg == "..") {
            return out; // '..' 一律拒绝,不做"抵消上一段"的聪明处理
        }
        if (!seg.empty() && seg != ".") {
            if (!key.empty()) {
                key.push_back('/');
            }
            key.append(seg);
        }
        if (slash == std::string::npos) {
            break;
        }
        pos = slash + 1;
    }
    if (key.empty()) {
        return out; // 例如 "." 或 "./"
    }

    // ASCII 小写(Windows 大小写不敏感;与 UpdateProtectedPaths.h:44-52 同一套做法)。
    // 逐字节安全:UTF-8 多字节序列的每个字节都 >= 0x80,不会被 'A'..'Z' 命中,
    // 所以「生存服」这类段不会被破坏。
    for (std::size_t i = 0; i < key.size(); ++i) {
        if (key[i] >= 'A' && key[i] <= 'Z') {
            key[i] = static_cast<char>(key[i] - 'A' + 'a');
        }
    }
    out.key = std::move(key);
    out.safe = true;
    return out;
}

// "a/b/c" 的末段。
std::string baseName(const std::string& key)
{
    const std::size_t slash = key.rfind('/');
    return (slash == std::string::npos) ? key : key.substr(slash + 1);
}

bool endsWith(const std::string& s, const std::string& suffix)
{
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool startsWith(const std::string& s, const std::string& prefix)
{
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

// key 就是该目录本身,或在该目录里(按**段**比较,"logs2/x" 不命中 "logs")。
bool underDir(const std::string& key, const std::string& dir)
{
    if (key == dir) {
        return true;
    }
    return key.size() > dir.size() && key.compare(0, dir.size(), dir) == 0 &&
           key[dir.size()] == '/';
}

// key 的首段以 prefix 开头(用于 world* / world_nether / world_the_end)。
bool firstSegmentStartsWith(const std::string& key, const std::string& prefix)
{
    const std::size_t slash = key.find('/');
    const std::string first = (slash == std::string::npos) ? key : key.substr(0, slash);
    return startsWith(first, prefix);
}

// 服务器根目录下的 *.jar(核心 jar):没有 '/' 且以 .jar 结尾。
bool isRootJar(const std::string& key)
{
    return key.find('/') == std::string::npos && endsWith(key, ".jar");
}

// ===== 二、内置排除规则表(13 条,SPEC 第 6 节默认排除清单逐条对齐)========

enum class RuleKind {
    DirPrefix,       // a = 目录名;该目录本身或其后代命中
    SuffixOnName,    // a = 后缀(比较整条相对路径,故 logs/x.LOG 也命中)
    BaseName,        // a = 末段文件名
    BaseAffix,       // a = 末段前缀,b = 末段后缀(hs_err_pid*.log 这类)
    Shape,           // list = 若干后缀,任一命中(按"形状"兜底)
    ServerConfigFile // a = 末段文件名;形状必须是恰好 serverconfig/<name>/<file>
};

struct ExclusionRule {
    RuleKind kind;
    const char* pattern;             // UI/摘要里显示的形状,与 SPEC 6:120 逐条同形
    const char* a;                   // 主匹配载荷
    const char* b;                   // 次匹配载荷(仅 BaseAffix)
    const char* const* list;         // 仅 Shape
    std::size_t listSize;            // 仅 Shape
    const char* reason;              // 显示给用户的原因(以 pattern 形状开头)
    const char* source;              // 出处(不许凭印象加,照 build_windows.ps1:437-440)
    // 只有 session.lock 一条为 true:勾了「包含运行中数据」时它**不参与判定**
    // (SPEC 6:122 的复选框)。做成表里的标志位而不是在循环里比对字符串,
    // 是为了让例外只有一处、且每次判定不分配。
    bool runningDataGated = false;
};

// 形状兜底的两个后缀组:与 scripts/build_windows.ps1:459 的
// $runtimeShapePat = '(?i)\.(dmp|log|old|parts|tmp|bak)$' 同族,只是这里按
// SPEC 第 6 节把 *.log/*.log.gz/*.dmp 与 *.tmp|*.old|*.bak|*.parts 分开成两条规则。
const char* const kResidueSuffixes[] = {".tmp", ".old", ".bak", ".parts"};

// 表序 = 判定顺序(首个命中即出结论)。与 SPEC 第 6 节的**集合**逐条一致,
// 只是把更具体的规则排在更宽的规则前面 —— 这样原因说的是最贴切的那条
// (hs_err_pid123.log 报 "hs_err_pid*.log",而不是笼统的 "*.log";
//  logs/latest.log 报 "logs/",而不是 "*.log")。
const ExclusionRule kExclusionRules[] = {
    {RuleKind::DirPrefix, "logs/", "logs", nullptr, nullptr, 0,
     "logs/(服务器运行日志目录,每次启动重写)",
     "SPEC 6:120 + .gitignore:21(Logs/)+ scripts/build_windows.ps1:446($runtimeStateDirs 含 'Logs')"},

    {RuleKind::DirPrefix, "crash-reports/", "crash-reports", nullptr, nullptr, 0,
     "crash-reports/(服务端崩溃报告目录)",
     "SPEC 6:120 + scripts/build_windows.ps1:446($runtimeStateDirs 含 'crash')+ core/CCGSLCrashReporter.cpp:33(kCrashDir=\"CCGSL\\\\crash\" 同类运行期崩溃产物)"},

    {RuleKind::BaseAffix, "hs_err_pid*.log", "hs_err_pid", ".log", nullptr, 0,
     "hs_err_pid*.log(JVM/HotSpot 致命错误日志)",
     "SPEC 6:120"},

    {RuleKind::BaseAffix, "replay_pid*.log", "replay_pid", ".log", nullptr, 0,
     "replay_pid*.log(JVM 崩溃重放日志)",
     "SPEC 6:120"},

    {RuleKind::SuffixOnName, "*.log.gz", ".log.gz", nullptr, nullptr, 0,
     "*.log.gz(轮转压缩日志)",
     "SPEC 6:120 + scripts/build_windows.ps1:459($runtimeShapePat 形状兜底同族)"},

    {RuleKind::SuffixOnName, "*.log", ".log", nullptr, nullptr, 0,
     "*.log(日志文件)",
     "SPEC 6:120 + .gitignore:34(*.log)+ scripts/build_windows.ps1:459($runtimeShapePat)"},

    {RuleKind::SuffixOnName, "*.dmp", ".dmp", nullptr, nullptr, 0,
     "*.dmp(崩溃转储)",
     "SPEC 6:120 + .gitignore:14(*.dmp)+ scripts/build_windows.ps1:459($runtimeShapePat)"},

    {RuleKind::BaseName, "session.lock", "session.lock", nullptr, nullptr, 0,
     "session.lock(服务器运行中持续改写的世界锁,拷进包里等于拷一个中间态)",
     "SPEC 6:120;现存逻辑 core/CCGSLServerManager.cpp:587-632 backupWorldSaves() 整目录 copyPath **不过滤** session.lock —— 本轮修的正是这条",
     true},

    {RuleKind::BaseName, "usercache.json", "usercache.json", nullptr, nullptr, 0,
     "usercache.json(可重建的玩家 UUID/名字缓存)",
     "SPEC 6:120"},

    {RuleKind::BaseName, "usernamecache.json", "usernamecache.json", nullptr, nullptr, 0,
     "usernamecache.json(可重建的玩家 UUID/名字缓存)",
     "SPEC 6:120"},

    {RuleKind::ServerConfigFile, "serverconfig/<name>/ai_tasks.json", "ai_tasks.json", nullptr, nullptr, 0,
     "serverconfig/<name>/ai_tasks.json(AI 开服任务记录)",
     "SPEC 6:120 + core/CCGSLAiTaskStore.h:5 + core/CCGSLAiTaskStore.cpp:19(kFileName)"},

    {RuleKind::ServerConfigFile, "serverconfig/<name>/scheduler_config.json", "scheduler_config.json", nullptr, nullptr, 0,
     "serverconfig/<name>/scheduler_config.json(计划任务配置)",
     "SPEC 6:120 + core/CCGSLScheduler.cpp:20-26 + updater/UpdateProtectedPaths.h:28-34(serverconfig = 每服务器配置的唯一权威位置)"},

    {RuleKind::Shape, "*.tmp|*.old|*.bak|*.parts", nullptr, nullptr, kResidueSuffixes,
     sizeof(kResidueSuffixes) / sizeof(kResidueSuffixes[0]),
     "*.tmp|*.old|*.bak|*.parts(临时文件/旧版残留/分片中间物)",
     "SPEC 6:120 + scripts/build_windows.ps1:459($runtimeShapePat = '(?i)\\.(dmp|log|old|parts|tmp|bak)$')"},
};

// SPEC 第 6 节「默认排除」的条数。谁往表里加一条而没同步改这里,编译就断 ——
// excludedRuleCount() 是直接显示给用户的数字,不能悄悄漂。
constexpr std::size_t kSpecSection6ExclusionBullets = 13;
static_assert(sizeof(kExclusionRules) / sizeof(kExclusionRules[0]) == kSpecSection6ExclusionBullets,
              "kExclusionRules 必须与 SPEC 第 6 节「默认排除」逐条对齐(13 条)");

bool ruleMatches(const ExclusionRule& r, const std::string& key)
{
    switch (r.kind) {
    case RuleKind::DirPrefix:
        return underDir(key, r.a);
    case RuleKind::SuffixOnName:
        return endsWith(key, r.a);
    case RuleKind::BaseName:
        return baseName(key) == r.a;
    case RuleKind::BaseAffix: {
        const std::string base = baseName(key);
        return startsWith(base, r.a) && endsWith(base, r.b);
    }
    case RuleKind::Shape:
        for (std::size_t i = 0; i < r.listSize; ++i) {
            if (endsWith(key, r.list[i])) {
                return true;
            }
        }
        return false;
    case RuleKind::ServerConfigFile: {
        // 必须**恰好**是 serverconfig/<name>/<file> 三段:多一层(子目录)或
        // 少一层(serverconfig/<file>)都不是这份配置的权威位置,
        // 见 updater/UpdateProtectedPaths.h:28-34 与 CCGSLAiTaskStore.h:5。
        const std::size_t first = key.find('/');
        if (first == std::string::npos || key.compare(0, first, "serverconfig") != 0) {
            return false;
        }
        const std::size_t second = key.find('/', first + 1);
        if (second == std::string::npos || key.find('/', second + 1) != std::string::npos) {
            return false;
        }
        return key.compare(second + 1, std::string::npos, r.a) == 0;
    }
    }
    return false;
}

// 首个命中的内置排除规则的原因串(nullptr = 没命中)。做成函数(而不是把循环写在
// decideEntry 里)的唯一理由:decideEntry 与对外的 builtinExcluded() 必须是**同一张
// 表、同一段判定**,否则"判据说它归内置规则、过滤器说不是"这类两套真相迟早出现。
const char* builtinExclusionReason(const std::string& key, bool includeRunningData)
{
    for (const ExclusionRule& rule : kExclusionRules) {
        // session.lock 是唯一带条件的规则:勾了「包含运行中数据」(SPEC 6:122 的
        // 复选框)时它不参与判定;此时 filterSummary() 会显式提示"可能不一致"。
        if (rule.runningDataGated && includeRunningData) {
            continue;
        }
        if (ruleMatches(rule, key)) {
            return rule.reason;
        }
    }
    return nullptr;
}

// ===== 三、用户自定义清单 ===================================================
// 用户清单条目:命中「该条目本身或其后代」。按段比较,所以列 "mods" 也能盖住
// "mods/x.jar";末尾写不写分隔符都一样。
bool listedAs(const std::vector<std::string>& list, const std::string& key)
{
    for (const std::string& raw : list) {
        const Analyzed extra = analyze(raw);
        if (!extra.safe) {
            continue; // 非法条目(含 '..'/绝对路径)不可能命中已过安全闸的 key
        }
        if (extra.key == key || (key.size() > extra.key.size() &&
                                 key.compare(0, extra.key.size(), extra.key) == 0 &&
                                 key[extra.key.size()] == '/')) {
            return true;
        }
    }
    return false;
}

// ===== 四、可选开关(SPEC 6:122「用户可选,可取消」)========================

// 开关关着且命中该组 ⇒ 返回原因;否则 nullptr。
// 顺序照 SPEC 11:186-187 的字段序(worlds/mods/plugins/config/libraries/
// versions/coreJar),这样多个开关同时关掉时显示的原因稳定可预期。
const char* gateExclusion(const std::string& key, bool isDir, const BackupSelection& sel)
{
    if (!sel.includeWorlds && firstSegmentStartsWith(key, "world")) {
        return "world*(未勾选「世界存档」;SPEC 6:122)";
    }
    if (!sel.includeMods && underDir(key, "mods")) {
        return "mods/(未勾选「模组」;SPEC 6:122)";
    }
    if (!sel.includePlugins && underDir(key, "plugins")) {
        return "plugins/(未勾选「插件」;SPEC 6:122)";
    }
    if (!sel.includeConfig && underDir(key, "config")) {
        return "config/(未勾选「服务器配置」;SPEC 6:122)";
    }
    if (!sel.includeLibraries && underDir(key, "libraries")) {
        return "libraries/(未勾选「依赖库」;默认不含,可从 Maven 重新拉取;SPEC 6:122)";
    }
    if (!sel.includeVersions && underDir(key, "versions")) {
        return "versions/(未勾选「核心版本文件」;默认不含,可重新下载;SPEC 6:122)";
    }
    // 核心 jar = 服务器根目录下的 *.jar(SPEC 6:122「核心 jar」)。
    // isDir 在这里唯一起作用:同名目录不是 jar 文件,不该被这条吞掉。
    if (!sel.includeCoreJar && !isDir && isRootJar(key)) {
        return "核心 jar *.jar(未勾选「核心 jar」;只指服务器根目录那一个;SPEC 6:122)";
    }
    return nullptr;
}

} // namespace

// ===== 五、对外接口 =========================================================

const char* cloudUploadModeName(CloudUploadMode mode)
{
    switch (mode) {
    case CloudUploadMode::Smart: return "smart";
    case CloudUploadMode::Full: return "full";
    default: return "custom";
    }
}

CloudUploadMode cloudUploadModeFromName(const std::string& name)
{
    if (name == "smart") return CloudUploadMode::Smart;
    if (name == "full") return CloudUploadMode::Full;
    return CloudUploadMode::Custom;
}

bool cloudSmartModeSupportsServer(const ccgsl::json& config)
{
    if (!config.is_object()) return false;
    std::string type = jget(config, "server_type", std::string());
    std::transform(type.begin(), type.end(), type.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static const std::vector<std::string> javaTypes = {
        "minecraft", "vanilla", "paper", "aspaper", "purpur", "spigot", "bukkit", "folia",
        "forge", "neoforge", "fabric", "quilt", "mohist", "arclight", "sponge",
        "catserver", "leaves", "leaf", "pufferfish"
    };
    if (std::find(javaTypes.begin(), javaTypes.end(), type) != javaTypes.end()) return true;
    if (type == "custom") {
        const auto extra = config.value("extra_data", ccgsl::json::object());
        return extra.is_object() && jget(extra, "mc_server", false);
    }
    if (type.empty() || type == "java") {
        auto core = jget(config, "core_file_name", std::string());
        std::transform(core.begin(), core.end(), core.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return core.size() > 4 && core.substr(core.size() - 4) == ".jar";
    }
    return false;
}

BackupSelection selectionForUploadMode(CloudUploadMode mode, const BackupSelection& custom,
                                       const std::vector<std::string>& worldDirs)
{
    if (mode == CloudUploadMode::Custom) {
        BackupSelection out = custom;
        out.cloudUploadMode = CloudUploadMode::Custom;
        return out;
    }
    BackupSelection out;
    out.cloudUploadMode = mode;
    if (mode == CloudUploadMode::Full) {
        out.includeLibraries = true;
        out.includeVersions = true;
        out.includeCoreJar = true;
        return out; // 内置排除与凭据保护照常执行。
    }
    // 固定的必要根配置,不把整个未知目录或机器上的 Java 一起打包。
    out.extraIncludes = { "mods", "plugins", "config", "server.properties", "eula.txt",
                          "ops.json", "whitelist.json", "banned-ips.json", "banned-players.json",
                          "permissions.yml", "bukkit.yml", "spigot.yml", "paper.yml",
                          "server-icon.png" };
    const std::vector<std::string> fallback = { "world", "world_nether", "world_the_end" };
    for (const auto& raw : worldDirs.empty() ? fallback : worldDirs) {
        const auto path = analyze(raw);
        if (path.safe && std::find(out.extraIncludes.begin(), out.extraIncludes.end(), path.key)
                             == out.extraIncludes.end()) {
            out.extraIncludes.push_back(path.key);
        }
    }
    return out;
}

FilterDecision decideEntry(const std::string& relativePath, bool isDir,
                           const BackupSelection& sel)
{
    // 0) 安全闸 —— 最高优先级,任何开关/白名单都翻不动(SPEC 5:112 / 7:124-131)。
    const Analyzed in = analyze(relativePath);
    if (!in.safe) {
        return {false, "不安全路径(空路径/绝对路径/'..'/控制字符):本层只接受服务器根目录下的相对路径;SPEC 5:112"};
    }
    const std::string& key = in.key;

    // 1) 用户显式排除优先于用户显式包含(保守的一边赢)。
    if (listedAs(sel.extraExcludes, key)) {
        return {false, "用户排除清单命中(自定义 extraExcludes;SPEC 11:188)"};
    }

    // 2) 内置排除规则表(**先于**用户包含清单判定 —— §C-7 选 (c) 的收紧)。
    // 为什么把这一步提上来(与 SPEC 11 的旧判定顺序不同,是**有意的契约收紧**):
    //   旧顺序里第 2 步(extraIncludes)在循环之前 ⇒ 用户在目录树上勾了 `logs/`
    //   就能把服务器日志打进包,`logs/x.log` 会因为命中用户清单而绕开日志规则;
    //   而 SPEC 8:136 的夹具断言要求「放 logs/x.log、session.lock、crash.dmp 必须
    //   不出现」⇒ 两条契约正面冲突。§C-7 的裁定是 (c):**用户包含清单只允许覆盖
    //   第 4 步的可选开关组,不允许覆盖 13 条内置排除**;13 条里的 session.lock /
    //   *.dmp / usercache.json 都是"不一致或可重建"语义,被"我想备份整个根目录"
    //   顺手打开是**静默的坏结果**(用户看不到包里多了什么)。
    // 为什么不干脆删掉"逃生舱":那会让用户**失去**"额外包含"的能力 —— 非内置
    //   排除项(例如 libraries/、versions/、某个自定义目录、根核心 jar)仍然必须
    //   能按用户意图进包(第 3 步照旧放行,并把这一条写进原因串方便排查)。
    // 判定顺序(高 → 低,顺序即实现顺序):
    //   0 安全闸 → 1 用户排除 → 2 内置排除(不可覆盖) → 3 用户包含(可覆盖第 4 步,
    //   不可覆盖第 2 步) → 4 可选开关 → 5 默认包含。
    const char* builtinReason = builtinExclusionReason(key, sel.includeRunningData);

    // 智能模式只收明确范围;目录祖先仍需遍历,否则嵌套的 level-name 无法到达。
    if (sel.cloudUploadMode == CloudUploadMode::Smart && !listedAs(sel.extraIncludes, key)) {
        bool ancestor = false;
        if (isDir) {
            for (const auto& raw : sel.extraIncludes) {
                const Analyzed allowed = analyze(raw);
                if (allowed.safe && allowed.key.size() > key.size()
                    && allowed.key.compare(0, key.size(), key) == 0
                    && allowed.key[key.size()] == '/') {
                    ancestor = true;
                    break;
                }
            }
        }
        if (!ancestor) {
            return {false, "智能备份不包含此项"};
        }
    }

    // 3) 用户显式包含 = 逃生舱:能覆盖第 4 步的可选开关组,不能覆盖第 2 步的内置排除。
    if (listedAs(sel.extraIncludes, key)) {
        if (builtinReason != nullptr) {
            // 原因串仍是命中的那条内置规则的原文(以规则形状开头;见头文件对
            // FilterDecision::reason 的约定)—— 不另起一句,否则 UI/自测的
            // 「原因以规则形状开头」这条约定会破。
            return {false, builtinReason};
        }
        return {true, "用户包含清单命中(自定义 extraIncludes;SPEC 11:188)"};
    }

    if (builtinReason != nullptr) {
        return {false, builtinReason};
    }

    // 4) 可选开关。
    if (const char* reason = gateExclusion(key, isDir, sel)) {
        return {false, reason};
    }

    // 5) 默认包含(SPEC 6:117「默认 = 整个服务器目录」)。
    return {true, "默认包含(SPEC 6:117:整个服务器目录)"};
}

bool builtinExcluded(const std::string& relativePath, bool includeRunningData)
{
    const Analyzed in = analyze(relativePath);
    if (!in.safe) {
        return false; // 不安全路径是第 0 步的安全闸,不归内置排除表管
    }
    return builtinExclusionReason(in.key, includeRunningData) != nullptr;
}

std::size_t excludedRuleCount()
{
    return sizeof(kExclusionRules) / sizeof(kExclusionRules[0]);
}

std::string filterSummary(const BackupSelection& sel)
{
    std::string s = "云存档备份内容:世界存档=";
    s += sel.includeWorlds ? "开" : "关";
    s += " 模组=";
    s += sel.includeMods ? "开" : "关";
    s += " 插件=";
    s += sel.includePlugins ? "开" : "关";
    s += " 服务器配置=";
    s += sel.includeConfig ? "开" : "关";
    s += " 依赖库=";
    s += sel.includeLibraries ? "开" : "关";
    s += " 核心版本=";
    s += sel.includeVersions ? "开" : "关";
    s += " 核心jar=";
    s += sel.includeCoreJar ? "开" : "关";
    s += " 运行中数据=";
    s += sel.includeRunningData ? "开" : "关";

    s += " | 排除 ";
    s += std::to_string(excludedRuleCount());
    s += " 类:";
    for (std::size_t i = 0; i < excludedRuleCount(); ++i) {
        if (i != 0) {
            s += ", ";
        }
        s += kExclusionRules[i].pattern;
    }

    s += " | 自定义 +";
    s += std::to_string(sel.extraIncludes.size());
    s += "/-";
    s += std::to_string(sel.extraExcludes.size());

    // SPEC 6:122 要求勾了「包含运行中的数据」时**提示可能不一致**;这里让摘要
    // 自己带上这个提示,UI 与自测读同一句话,不存在"UI 忘了提示"的可能。
    if (sel.includeRunningData) {
        s += " | 警告:包含运行中数据(session.lock 等),恢复时可能不一致";
    } else {
        s += " | 运行中数据已排除(session.lock 不打包)";
    }
    return s;
}

// ============================================================================
// 凭据剥离与形状扫描(SPEC §A7 / §B9.3 (b) / §B9.4 / §B11 判据 7b + 10a-10h)
// ============================================================================
//
// 三条设计约束,都是从规格与代码事实推出来的,不是偏好:
//
// ① **只有一份清单**。判据 10f:「闸门用的正则/清单必须与判据 7b 是同一份实现」。
//    ⇒ 敏感键表(kSensitiveKeys)与形状判定(scanLine)只在本文件里出现一次;
//      收集期的剥离与打包后的闸门都调它们。
//
// ② **与形状 7b 的占位符口径必须自洽**。SPEC §B11-7b 的通用形状是
//       (?i)(password\s*[=:]\s*(?!\*{3,}|<redacted>|$)\S{6,})
//    而 §B9.3(b)/§A7.3/判据 10b 又要求把命中处显示成 `rcon.password=<已隐藏>`。
//    若按 7b 的负向断言**字面**执行,那句显示文本自己就会被判成一次命中
//    ⇒ "剥离"与"扫描"互相打架(绿→红)。本实现的处理:认得的"已隐藏形态"
//    除了规格列的 `***…` / `<redacted>` / 空值,再补上本仓自己写出去的两个
//    (kRedactedPlaceholder 与它去掉尖括号的形式)。**这是有意的口径补充**,
//    理由如上;补的方向是"更宽地承认已隐藏",不会放宽对真凭据的判定。
//
// ③ **通用形状只对"看起来是文本的条目"生效**。规格的通用形状
//    `password\s*[=:]\s*\S{6,}` 扫的是**解压后**的字节;而备份包里必然有大量
//    二进制(region 文件、mods/*.jar、*.dat)。一个 mod jar 里自带的默认配置写成
//    `password=changeme` 就会让这份备份**永远打不出来**,而用户没有任何可行动的修法
//    (那不是他的凭据,只是第三方二进制里的一段字节)。⇒ 二进制条目(开头 8 KiB 内有
//    0x00)不参与**通用**形状;具名形状(rcon.password / AdminPassword /
//    ServerAdminPassword / ServerPassword / client_secret / api_key / bearer /
//    PRIVATE KEY)对**所有**条目照常生效 —— 那几条才是 §A7.1 的实际威胁面(明文文本文件)。
//    **代价(写进交付说明的"未覆盖")**:藏在二进制里的凭据不会被这一层拦住。
//
// 判定顺序(高 → 低):具名键(限定文件) → 具名键(任意文件) → PRIVATE KEY →
//   bearer → api_key → client_secret → 通用 password。首个命中即出结论,
//   这样报出来的是**最贴切的那个形状**(与 §B11-7b「把命中文件+行号报出来」一致)。

const char* const kRedactedPlaceholder = "<已隐藏>";
const char* const kCredentialBlockedPrefix = "credential_blocked:";
const char* const kRestoreGuidanceRcon =
    "恢复后的服务器没有 RCON 密码(备份里已剥离),RCON 已被关闭;"
    "需要 RCON 的话请在 server.properties 里重设 rcon.password 并把 enable-rcon 改回 true"
    "(Palworld 在 PalWorldSettings.ini 的 OptionSettings 里重设 AdminPassword;"
    "用 CCGSL 启动时它会自动补一个新密码)。";

namespace {

// ---- 已知会承载明文凭据的键(每条都必须有出处;表里每一条都会被自测遍历) ----
const SensitiveKey kSensitiveKeys[] = {
    {"server.properties", "rcon.password", ValueForm::KvEol,
     "rcon.password",
     "SPEC §A7.1 D-1:D-1 的三条事实都在本仓代码里可查 —— "
     "core/CCGSLBackupFilter.cpp:198-252(13 条内置排除无一条命中 .properties)、"
     ":323-349(12 个可选开关没有一条覆盖它)、ui/Pages/ServerOverviewPageDetail.h:100(界面上的键名)"},

    {"palworldsettings.ini", "adminpassword", ValueForm::KvIni,
     "AdminPassword",
     "SPEC §A7.1 D-2:core/CCGSLRconClient.cpp:313-327(缺 AdminPassword 时 CCGSL 生成 "
     "\"ccgsl-\"+GetTickCount64() 明文写回)、core/CCGSLSteamEggData.cpp:162(文件位置)"},

    {"palworldsettings.ini", "serverpassword", ValueForm::KvIni,
     "ServerPassword",
     "与 AdminPassword 同一段 OptionSettings:core/CCGSLRconClient.cpp:313-334 就是"
     "CCGSL 重写这一段的地方;键名 ServerPassword 是 Palworld 官方键名(外部事实,非本仓代码事实)"},

    {"serverconfig.xml", "serveradminpassword", ValueForm::XmlElement,
     "ServerAdminPassword",
     "ARK 的配置在服务器目录根:core/CCGSLSteamEggData.cpp:180 用 "
     "-configfile=serverconfig.xml 指定它;`<Key>值</Key>` 的 XML 形态与键名是 ARK 官方形态(外部事实)"},

    {"serverconfig.xml", "serverpassword", ValueForm::XmlElement,
     "ServerPassword",
     "同上(core/CCGSLSteamEggData.cpp:180);键名是 ARK 官方键名(外部事实)"},
};
constexpr std::size_t kSensitiveKeyCount =
    sizeof(kSensitiveKeys) / sizeof(kSensitiveKeys[0]);
static_assert(kSensitiveKeyCount == 5, "敏感键表条数变化必须同步复核 source 字段与交付说明");

// 具名形状的"任意文件"回退(与本表同源:key 名一模一样,只是文件名不限定)。
// 形状串里**不含凭据原文**,形如 `AdminPassword=<已隐藏>`(§A7.3 的文案口径)。
const char* const kAnyFileKeys[][2] = {
    {"rcon.password", "rcon.password"},
    {"adminpassword", "AdminPassword"},
    {"rconpassword", "RCONPassword"},
    {"serverpassword", "ServerPassword"},
    {"serveradminpassword", "ServerAdminPassword"},
};

char asciiLower(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool keyChar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
        || c == '_' || c == '.' || c == '-';
}

// 「复合键名的前一字」:SPEC §B11-7b 的正则**没有**词边界 ⇒ `MY_API_KEY=`、`x.rcon.password=`
// 都该命中。所以只禁止**字母数字**紧贴在前面(那说明是另一个标识符的后半截),
// `_` / `.` / `-` 一律放行(更宽 = 更像规格)。
bool letterOrDigit(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool isSpaceByte(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

// [b,e) 里不区分大小写地找 needle(全 ASCII);找不到返回 nullptr。
const char* findNoCase(const char* b, const char* e, const char* needle)
{
    if (needle == nullptr || *needle == '\0') {
        return nullptr;
    }
    const std::size_t n = std::char_traits<char>::length(needle);
    if (static_cast<std::size_t>(e - b) < n) {
        return nullptr;
    }
    for (const char* p = b; p + n <= e; ++p) {
        std::size_t i = 0;
        while (i < n && asciiLower(p[i]) == asciiLower(needle[i])) {
            ++i;
        }
        if (i == n) {
            return p;
        }
    }
    return nullptr;
}

// 值是不是"已经隐藏了":空 / <已隐藏> / 已隐藏 / <redacted> / redacted / *** 及以上。
bool isHiddenValue(const char* vb, const char* ve)
{
    while (vb < ve && isSpaceByte(*vb)) {
        ++vb;
    }
    while (ve > vb && isSpaceByte(ve[-1])) {
        --ve;
    }
    if (vb == ve) {
        return true; // 空值:形状 `\S+` / `\S{6,}` 都要求至少一个非空白字符 ⇒ 不命中
    }
    std::string v(vb, ve);
    // 去一层引号(ini 的 "值" / json 风格)
    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"')
                          || (v.front() == '\'' && v.back() == '\''))) {
        v = v.substr(1, v.size() - 2);
    }
    if (v.empty()) {
        return true;
    }
    bool stars = true;
    for (const char c : v) {
        if (c != '*') {
            stars = false;
            break;
        }
    }
    if (stars && v.size() >= 3) {
        return true; // ***…(SPEC 7b 的负向断言第一条)
    }
    if (v == "<redacted>" || v == "redacted" || v == "<REDACTED>") {
        return true; // SPEC 7b 的负向断言第二条
    }
    if (v == kRedactedPlaceholder || v == "已隐藏") {
        return true; // 本仓写出去/显示出去的形态(见文件头 ②)
    }
    return false;
}

// 值是不是"疑似凭据"(非空白字符数 ≥ minNonSpace,且不是已隐藏形态)。
bool looksLikeSecret(const char* vb, const char* ve, std::size_t minNonSpace)
{
    if (isHiddenValue(vb, ve)) {
        return false;
    }
    // 只统计到行尾;引号计入长度(与 SPEC 7b 的 `\S{6,}` 同口径:它看的是原始字节)
    std::size_t n = 0;
    for (const char* p = vb; p < ve; ++p) {
        if (!isSpaceByte(*p)) {
            ++n;
        }
    }
    return n >= minNonSpace;
}

// 值的**终止字符集**:
//   "" (空)      ⇒ 到行尾(server.properties 这种"一行一键"的格式)
//   ",)"         ⇒ 逗号/右括号也终止值(Palworld 的 `OptionSettings=(A=1,B=2)` 是**一行多键**;
//                   不这样切的话 `RCONEnabled=True,RCONPort=…` 的值会把后面整行都吃掉)
bool valueEndsHere(char c, const char* terminators)
{
    if (terminators == nullptr || *terminators == '\0') {
        return false;
    }
    return std::char_traits<char>::find(terminators,
                                       std::char_traits<char>::length(terminators),
                                       c) != nullptr;
}

// 在 [b,e) 里找键 key(不区分大小写),要求它是"整键"(前一个字节不是**字母数字**、
// 后一个字节不是键名字符 —— 这样 `passwordx` 不命中,而 `MY_API_KEY` / `x.rcon.password` 命中),
// 然后允许空白 + 分隔符(seps 里的任一个)+ 空白,返回**值**的 [begin,end)。
// 值到行尾或 terminators 里的任一字符为止(去掉尾部空白);若以引号起头且能找到配对的
// 收尾引号,则值就是引号内那一串(Palworld 的 ini 是 `AdminPassword="值"` 这种形状)。
// 为了"改写"要拿到**整段**,额外给出 outer 的 [begin,end)(含引号)与 quoted 标记。
bool findKeyValue(const char* b, const char* e, const char* key, const char* seps,
                  const char* terminators,
                  const char** valBegin, const char** valEnd,
                  const char** outerBegin, const char** outerEnd, bool* quoted)
{
    const std::size_t klen = std::char_traits<char>::length(key);
    for (const char* p = findNoCase(b, e, key); p != nullptr;
         p = (p + 1 <= e) ? findNoCase(p + 1, e, key) : nullptr) {
        if (p > b && letterOrDigit(p[-1])) {
            continue;
        }
        const char* q = p + klen;
        if (q < e && keyChar(*q)) {
            continue;
        }
        while (q < e && isSpaceByte(*q)) {
            ++q;
        }
        if (q >= e || std::char_traits<char>::find(seps, std::char_traits<char>::length(seps),
                                                   *q) == nullptr) {
            continue;
        }
        ++q; // 吃掉分隔符
        while (q < e && isSpaceByte(*q)) {
            ++q;
        }
        const char* const rawBegin = q;
        const char* rawEnd = e;
        const char* innerBegin = rawBegin;
        const char* innerEnd = rawEnd;
        bool isQuoted = false;
        if (rawBegin < e && (*rawBegin == '"' || *rawBegin == '\'')) {
            // 带引号的值(ini 的 `Key="值"`):值的边界就是那一对引号,**不许**跑到行尾。
            // ⚠ 这是第 1 轮构建自测**真红**抓到的缺陷(A1/B5/C1 三条红):
            //   `OptionSettings=(…,AdminPassword="",PublicPort=8211)` 里,若 outer 跑到
            //   行尾,outer 就是 `"",PublicPort=8211)` —— 19 个非空白字符 ⇒ **已剥离的空值**
            //   被当成凭据,闸门把一份干净的备份也拦下(假阳性)。修法:outer 恒等于
            //   `"值"` 这一个 token,内层才是值本身。
            const char quote = *rawBegin;
            const char* close = rawBegin + 1;
            while (close < e && *close != quote && *close != '\n') {
                ++close;
            }
            if (close < e && *close == quote) {
                isQuoted = true;
                innerBegin = rawBegin + 1;
                innerEnd = close;
                rawEnd = close + 1; // outer = 整个带引号的 token
            }
        }
        if (!isQuoted) {
            if (terminators != nullptr && *terminators != '\0') {
                const char* stop = rawBegin;
                while (stop < e && !valueEndsHere(*stop, terminators)) {
                    ++stop;
                }
                rawEnd = stop;
            }
            while (rawEnd > rawBegin && isSpaceByte(rawEnd[-1])) {
                --rawEnd;
            }
            innerBegin = rawBegin;
            innerEnd = rawEnd;
        }
        *valBegin = innerBegin;
        *valEnd = innerEnd;
        *outerBegin = rawBegin;
        *outerEnd = rawEnd;
        if (quoted != nullptr) {
            *quoted = isQuoted;
        }
        return true;
    }
    return false;
}

// `<Key>值</Key>`(ARK 的 serverconfig.xml 是 XML,不是 key=value)。
// 值 = 开始标签的 '>' 到对应的 `</Key>` 之间;找不到配对收尾标签就不算命中
// (宁可漏也不误报:一个没有收尾标签的东西改写了会破坏 XML)。
bool findXmlElementValue(const char* b, const char* e, const char* key,
                         const char** valBegin, const char** valEnd)
{
    const std::size_t klen = std::char_traits<char>::length(key);
    const char* p = findNoCase(b, e, key);
    while (p != nullptr) {
        const bool startsTag = (p > b) && (p[-1] == '<') && (p + klen <= e)
            && (p + klen == e || p[klen] == '>' || isSpaceByte(p[klen]));
        if (startsTag) {
            // 落在 <Key 上:找开始标签的 '>' 与配对的 `</Key`
            const char* gt = p + klen;
            while (gt < e && *gt != '>' && *gt != '\n') {
                ++gt;
            }
            if (gt < e && *gt == '>') {
                const char* vb = gt + 1;
                const char* close = findNoCase(vb, e, key);
                while (close != nullptr) {
                    if (close > vb + 1 && close[-1] == '/' && close[-2] == '<') {
                        const char* ve = close - 2;
                        *valBegin = vb;
                        *valEnd = ve;
                        return true;
                    }
                    close = (close + 1 <= e) ? findNoCase(close + 1, e, key) : nullptr;
                }
            }
            return false; // 有开始标签没有收尾标签:不改写(见上)
        }
        p = (p + 1 <= e) ? findNoCase(p + 1, e, key) : nullptr;
    }
    return false;
}

// 统一的值定位入口(表里的 form 决定走哪条路)。返回 false = 这一行/这段文本里没有该键。
bool locateValue(const char* b, const char* e, const char* key, ValueForm form,
                 const char** valBegin, const char** valEnd,
                 const char** outerBegin, const char** outerEnd, bool* quoted)
{
    if (form == ValueForm::XmlElement) {
        const char* vb = nullptr;
        const char* ve = nullptr;
        if (!findXmlElementValue(b, e, key, &vb, &ve)) {
            return false;
        }
        if (valBegin != nullptr) { *valBegin = vb; }
        if (valEnd != nullptr) { *valEnd = ve; }
        if (outerBegin != nullptr) { *outerBegin = vb; }
        if (outerEnd != nullptr) { *outerEnd = ve; }
        if (quoted != nullptr) { *quoted = false; }
        return true;
    }
    const char* terminators = (form == ValueForm::KvIni) ? ",)" : nullptr;
    return findKeyValue(b, e, key, "=:", terminators, valBegin, valEnd, outerBegin, outerEnd,
                        quoted);
}

std::string lowerAscii(const std::string& s)
{
    std::string out = s;
    for (char& c : out) {
        c = asciiLower(c);
    }
    return out;
}

std::string baseNameLower(const std::string& path)
{
    std::size_t slash = path.find_last_of("/\\");
    const std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    return lowerAscii(base);
}

struct StripRule {
    const char* fileBase;    // 小写末段名
    const char* key;         // 小写键名
    ValueForm form;          // 值的形态(决定怎么定位这一段的边界)
    const char* replacement; // 写进值位置的内容("" = 清空)
    const char* note;        // 给日志/UI 的一句话(不含凭据原文)
};

// 剥离规则(收集期"改写副本")。**值的处置有两个方向,都是有意的**:
//   · 凭据本身 ⇒ 清空(§B9.3(b) 明写"恢复后 rcon.password 为空" ⇒ 不写占位符;
//     写一个固定的占位符等于给每台恢复出来的服务器配同一个众所周知的密码)。
//   · 与之配套的 RCON 开关 ⇒ 关掉。理由是把"启用 RCON 但密码为空"这个**更危险**的
//     中间态排除掉:若服务器真的带着空密码把 RCON 端口开起来,那等于远程无认证执行命令
//     (而这正是本次修复要防的东西)。关掉之后服务器照常启动,只是 RCON 需要用户重设 ——
//     这句指引就是 kRestoreGuidanceRcon,由恢复侧显示。
// 只改**值**,键名与文件其它字节(CRLF/编码/BOM)一律原样保留。
const StripRule kStripRules[] = {
    {"server.properties", "rcon.password", ValueForm::KvEol, "",
     "已剥离 server.properties 的 rcon.password 值(RCON 密码,SPEC §A7.1 D-1)"},
    {"server.properties", "enable-rcon", ValueForm::KvEol, "false",
     "并把 server.properties 的 enable-rcon 置为 false(避免「已启用 RCON 但密码为空」这种更危险的中间态)"},
    {"palworldsettings.ini", "adminpassword", ValueForm::KvIni, "",
     "已剥离 PalWorldSettings.ini 的 AdminPassword 值(SPEC §A7.1 D-2)"},
    {"palworldsettings.ini", "serverpassword", ValueForm::KvIni, "",
     "已剥离 PalWorldSettings.ini 的 ServerPassword 值"},
    {"palworldsettings.ini", "rconenabled", ValueForm::KvIni, "False",
     "并把 PalWorldSettings.ini 的 RCONEnabled 置为 False(CCGSL 下次启动会自动补新密码)"},
    {"serverconfig.xml", "serveradminpassword", ValueForm::XmlElement, "",
     "已剥离 serverconfig.xml 的 ServerAdminPassword 值"},
    {"serverconfig.xml", "serverpassword", ValueForm::XmlElement, "",
     "已剥离 serverconfig.xml 的 ServerPassword 值"},
};
constexpr std::size_t kStripRuleCount = sizeof(kStripRules) / sizeof(kStripRules[0]);

// 逐行切分(不改动文本):回调 (lineBegin, lineEndExclusive, lineNo)。
// **行尾的 '\n' 属于该行范围**(改写时原样写回,才不会把换行吃掉);
// 匹配时尾部 '\r'/'\n' 由 isSpaceByte 去噪(值的 span 天然不含它们)。
template <typename Fn>
void forEachLine(const char* data, std::size_t len, Fn&& fn)
{
    long long lineNo = 1;
    std::size_t start = 0;
    while (start < len) {
        std::size_t nl = start;
        while (nl < len && data[nl] != '\n') {
            ++nl;
        }
        const std::size_t end = (nl < len) ? nl + 1 : len; // 含 '\n'
        fn(data + start, data + end, lineNo);
        ++lineNo;
        start = end;
    }
}

// ---- 形状判定:返回命中的**形状串**(不含凭据原文),没命中返回 nullptr ----

// 通用形状:`password` + 分隔符 + ≥6 个非空白字符(SPEC 7b 的最后一条)。
const char* matchGenericPassword(const char* b, const char* e)
{
    const char* vb = nullptr;
    const char* ve = nullptr;
    const char* ob = nullptr;
    const char* oe = nullptr;
    if (!locateValue(b, e, "password", ValueForm::KvEol, &vb, &ve, &ob, &oe, nullptr)) {
        return nullptr;
    }
    if (!looksLikeSecret(ob, oe, 6)) {
        return nullptr;
    }
    return "password=<已隐藏>";
}

const char* matchPrivateKeyBlock(const char* b, const char* e)
{
    const char* p = findNoCase(b, e, "-----BEGIN ");
    if (p == nullptr) {
        return nullptr;
    }
    if (findNoCase(p, e, "PRIVATE KEY-----") == nullptr) {
        return nullptr;
    }
    return "-----BEGIN … PRIVATE KEY-----";
}

const char* matchBearer(const char* b, const char* e)
{
    const char* p = findNoCase(b, e, "bearer");
    while (p != nullptr) {
        if ((p == b || !keyChar(p[-1]))) {
            const char* q = p + 6;
            if (q < e && isSpaceByte(*q)) {
                while (q < e && isSpaceByte(*q)) {
                    ++q;
                }
                std::size_t n = 0;
                const char* r = q;
                while (r < e && (keyChar(*r) || *r == '.')) {
                    ++n;
                    ++r;
                }
                if (n >= 20) {
                    return "bearer <已隐藏>";
                }
            }
        }
        p = (p + 1 <= e) ? findNoCase(p + 1, e, "bearer") : nullptr;
    }
    return nullptr;
}

const char* matchApiKey(const char* b, const char* e)
{
    for (const char* key : { "api_key", "apikey", "api-key" }) {
        const char* vb = nullptr;
        const char* ve = nullptr;
        const char* ob = nullptr;
        const char* oe = nullptr;
        if (locateValue(b, e, key, ValueForm::KvEol, &vb, &ve, &ob, &oe, nullptr)) {
            const std::size_t n = static_cast<std::size_t>(ve - vb);
            if (n >= 16) {
                return "api_key=<已隐藏>";
            }
        }
    }
    return nullptr;
}

const char* matchClientSecret(const char* b, const char* e)
{
    const char* vb = nullptr;
    const char* ve = nullptr;
    const char* ob = nullptr;
    const char* oe = nullptr;
    if (locateValue(b, e, "client_secret", ValueForm::KvEol, &vb, &ve, &ob, &oe, nullptr)
        && looksLikeSecret(ob, oe, 1)) {
        return "client_secret=<已隐藏>";
    }
    return nullptr;
}

// 具名键:fileBase 非空 ⇒ 只在该文件里判;为空 ⇒ 任意文件。
// 返回表里的 shape(用户可见:文件名 + 键名),没命中返回 nullptr。
const char* matchNamedKeys(const std::string& entryBase, const char* b, const char* e)
{
    for (std::size_t i = 0; i < kSensitiveKeyCount; ++i) {
        const SensitiveKey& k = kSensitiveKeys[i];
        if (entryBase != k.fileBase) {
            continue;
        }
        const char* vb = nullptr;
        const char* ve = nullptr;
        const char* ob = nullptr;
        const char* oe = nullptr;
        if (locateValue(b, e, k.key, k.form, &vb, &ve, &ob, &oe, nullptr)
            && looksLikeSecret(ob, oe, 1)) {
            return k.keyDisplay;
        }
    }
    for (const auto& pair : kAnyFileKeys) {
        const char* vb = nullptr;
        const char* ve = nullptr;
        const char* ob = nullptr;
        const char* oe = nullptr;
        if (locateValue(b, e, pair[0], ValueForm::KvEol, &vb, &ve, &ob, &oe, nullptr)
            && looksLikeSecret(ob, oe, 1)) {
            return pair[0]; // 形状串就是键名本身(值不出现)
        }
    }
    return nullptr;
}

} // namespace

const SensitiveKey* sensitiveKeyTable(std::size_t& count)
{
    count = kSensitiveKeyCount;
    return kSensitiveKeys;
}

bool isCredentialBearingFile(const std::string& relativePath)
{
    const std::string base = baseNameLower(relativePath);
    for (std::size_t i = 0; i < kSensitiveKeyCount; ++i) {
        if (base == kSensitiveKeys[i].fileBase) {
            return true;
        }
    }
    return false;
}

bool redactCredentialsInText(const std::string& relativePath, std::string& text,
                             std::vector<std::string>& notes)
{
    if (text.empty() || !isCredentialBearingFile(relativePath)) {
        return false;
    }
    const std::string base = baseNameLower(relativePath);
    bool changed = false;
    // 逐行改写(按行重建,不原地改 —— 值被清空/替换会让长度变化)。
    // 除了被改写的那个值片段,**一个字节都不动**(CRLF / BOM / 编码 / 其它行原样)。
    std::string out;
    out.reserve(text.size());
    forEachLine(text.data(), text.size(), [&](const char* lb, const char* le, long long) {
        std::string line(lb, le);
        for (std::size_t r = 0; r < kStripRuleCount; ++r) {
            const StripRule& rule = kStripRules[r];
            if (base != rule.fileBase) {
                continue;
            }
            const char* vb = nullptr;
            const char* ve = nullptr;
            const char* ob = nullptr;
            const char* oe = nullptr;
            bool quoted = false;
            if (!locateValue(line.data(), line.data() + line.size(), rule.key, rule.form,
                             &vb, &ve, &ob, &oe, &quoted)) {
                continue;
            }
            const std::string current(ob, oe);
            if (current == rule.replacement) {
                continue; // 已经是目标值(例如 enable-rcon=false):不算改动
            }
            if (isHiddenValue(ob, oe) && *rule.replacement == '\0') {
                continue; // 已经是空值/已隐藏:不算改动,也不写 note
            }
            // 带引号(ini 的 `Key="值"`)⇒ 只替换**引号内**的内容,保住 `Key=""` 的形状;
            // 不带引号 ⇒ 替换整段值。
            const char* const targetBegin = quoted ? vb : ob;
            const char* const targetEnd = quoted ? ve : oe;
            const std::size_t offBegin = static_cast<std::size_t>(targetBegin - line.data());
            const std::size_t offEnd = static_cast<std::size_t>(targetEnd - line.data());
            line = line.substr(0, offBegin) + rule.replacement + line.substr(offEnd);
            notes.push_back(std::string(rule.note) + " [条目 " + relativePath + "]");
            changed = true;
            // **不 break**:Palworld 的整份配置就在一行
            // `OptionSettings=(RCONEnabled=…,AdminPassword="…",ServerPassword="…")` 里,
            // 一条规则只处理一个键 ⇒ 同行必须继续跑其余规则。每条规则都重新在**重建后**
            // 的 line 上定位,所以上一条规则改长度不会留下悬空指针。
            continue;
        }
        out += line;
    });
    if (!changed) {
        return false;
    }
    text.swap(out);
    return true;
}

// ---- 流式扫描器 ----------------------------------------------------------

namespace {

// 单行上限:超过就分片处理(二进制条目里"没有换行的巨行"很常见)。
// 分片时保留 64 字节尾巴,保证跨片的形状仍能被看见。
const std::size_t kMaxLineBytes = 1024 * 1024;
const std::size_t kLineOverlap = 64;
// "看起来是二进制"的探测窗口(只看条目开头)。
const std::size_t kBinaryProbeBytes = 8 * 1024;

} // namespace

void CredentialScanner::beginEntry(const std::string& entryName)
{
    flushPending(true);
    m_entry = entryName;
    m_pending.clear();
    m_line = 1;
    m_binary = false;
    m_seen = 0;
}

void CredentialScanner::feed(const char* data, std::size_t len)
{
    if (data == nullptr || len == 0) {
        return;
    }
    if (!m_binary && m_seen < static_cast<long long>(kBinaryProbeBytes)) {
        const std::size_t probe = static_cast<std::size_t>(
            std::min<long long>(static_cast<long long>(len),
                                static_cast<long long>(kBinaryProbeBytes) - m_seen));
        for (std::size_t i = 0; i < probe; ++i) {
            if (data[i] == '\0') {
                m_binary = true;
                break;
            }
        }
    }
    m_seen += static_cast<long long>(len);
    m_pending.append(data, len);
    flushPending(false);
}

void CredentialScanner::endEntry()
{
    flushPending(true);
    m_pending.clear();
}

void CredentialScanner::flushPending(bool eof)
{
    std::size_t start = 0;
    while (true) {
        const std::size_t nl = m_pending.find('\n', start);
        if (nl == std::string::npos) {
            break;
        }
        processLine(m_pending.data() + start, m_pending.data() + nl, false);
        ++m_line;
        start = nl + 1;
    }
    if (start > 0) {
        m_pending.erase(0, start);
    }
    // 没有换行的超长残留:分片处理(保留尾巴,保证跨片形状可见)。
    while (m_pending.size() > kMaxLineBytes) {
        const std::size_t cut = m_pending.size() - kLineOverlap;
        processLine(m_pending.data(), m_pending.data() + cut, true);
        m_pending.erase(0, cut);
        m_line += 1; // 行号对该内容只能是近似(见文件头:文本文件不会走到这里)
    }
    if (eof && !m_pending.empty()) {
        processLine(m_pending.data(), m_pending.data() + m_pending.size(), true);
        m_pending.clear();
    }
}

void CredentialScanner::processLine(const char* begin, const char* end, bool truncated)
{
    if (begin >= end) {
        return;
    }
    const char* hit = matchNamedKeys(baseNameLower(m_entry), begin, end);
    if (hit == nullptr) {
        hit = matchPrivateKeyBlock(begin, end);
    }
    if (hit == nullptr) {
        hit = matchBearer(begin, end);
    }
    if (hit == nullptr) {
        hit = matchApiKey(begin, end);
    }
    if (hit == nullptr) {
        hit = matchClientSecret(begin, end);
    }
    if (hit == nullptr && !m_binary) {
        hit = matchGenericPassword(begin, end);
    }
    if (hit != nullptr) {
        CredentialHit h;
        h.entry = m_entry;
        h.shape = hit;
        h.line = m_line;
        m_hits.push_back(h);
        (void)truncated;
    }
}

// ---- 用户可见文案 --------------------------------------------------------

std::string credentialBlockedMessage(const std::vector<CredentialHit>& hits)
{
    std::string s = kCredentialBlockedPrefix;
    s += " 检测到敏感内容:";
    if (hits.empty()) {
        s += "(无法读取打包结果)";
    }
    for (std::size_t i = 0; i < hits.size() && i < 5; ++i) {
        if (i != 0) {
            s += "、";
        }
        s += hits[i].entry;
        s += " 的 ";
        s += hits[i].shape;
        s += "(第 " + std::to_string(hits[i].line) + " 行)";
    }
    if (hits.size() > 5) {
        s += "等 " + std::to_string(hits.size()) + " 处";
    }
    // 三要素(判据 10b = 10g):① 哪一项(上面已给"文件名 + 命中形状")
    // ② 已中止上传 ③ "不会被上传"的明确承诺。
    s += "。已中止上传 —— 这些凭据不会被上传。"
         "请在该文件里清空这一项(或删掉该文件)后重新备份。";
    return s;
}

std::string credentialAbandonNote(bool cloudDeleted)
{
    // §C-18(b) 已裁定:命中即"整份放弃并删除"。措辞必须**准确** ——
    // 命中的那一刻,前面几卷**已经上传过**(它们不含凭据,但含用户数据),
    // 所以不许说"未上传任何内容"(判据 10h 的红线)。
    if (cloudDeleted) {
        return "本次备份已整份放弃:已上传的分卷与这次上传记录在云端已一并删除,"
               "本机的分卷临时文件与续传清单也已清除。";
    }
    return "本次备份已整份放弃(已中止上传)。本机的分卷临时文件与续传清单已清除;"
           "但云端那次上传记录的删除**没有成功**,请在备份列表里对它点「放弃并删除」"
           "以释放配额。";
}

// ===== 六、每服务器「备份内容选择」的实现(见头文件;SPEC §B8.3/§B8.5/§B8.6,P2)====

namespace {

// 8 个开关的键名:与 core/CCGSLCloudScheduler.cpp:80-101(configToJson)逐字一致 ——
// 迁移读的正是它落盘的那一份,键名漂一个字就是**静默不迁移**。
constexpr const char* kSwitchKeys[] = {
    "includeWorlds",       "includeMods",       "includePlugins",  "includeConfig",
    "includeLibraries",    "includeVersions",   "includeCoreJar",  "includeRunningData",
};
constexpr std::size_t kSwitchCount = sizeof(kSwitchKeys) / sizeof(kSwitchKeys[0]);
// 8 个开关是 SPEC 第 11 节冻结接口的一部分:表与结构体条数必须一起改。
static_assert(kSwitchCount == 8, "BackupSelection 的开关条数变了,迁移映射要同步复核");

bool switchAt(const BackupSelection& s, std::size_t i)
{
    switch (i) {
    case 0: return s.includeWorlds;
    case 1: return s.includeMods;
    case 2: return s.includePlugins;
    case 3: return s.includeConfig;
    case 4: return s.includeLibraries;
    case 5: return s.includeVersions;
    case 6: return s.includeCoreJar;
    default: return s.includeRunningData;
    }
}

void setSwitchAt(BackupSelection& s, std::size_t i, bool v)
{
    switch (i) {
    case 0: s.includeWorlds = v; break;
    case 1: s.includeMods = v; break;
    case 2: s.includePlugins = v; break;
    case 3: s.includeConfig = v; break;
    case 4: s.includeLibraries = v; break;
    case 5: s.includeVersions = v; break;
    case 6: s.includeCoreJar = v; break;
    default: s.includeRunningData = v; break;
    }
}

// Minecraft 的默认世界目录名(与 core/CCGSLCloudBackup.cpp:136 的缺省同源)。
const std::vector<std::string>& defaultWorldDirs()
{
    static const std::vector<std::string> kDirs = { "world", "world_nether", "world_the_end" };
    return kDirs;
}

void pushUnique(std::vector<std::string>& v, const std::string& s)
{
    if (s.empty()) {
        return;
    }
    if (std::find(v.begin(), v.end(), s) == v.end()) {
        v.push_back(s);
    }
}

// 只收 string 元素(非字符串跳过 —— 与 core/CCGSLCloudScheduler.cpp:134-149 同语义);
// 不是数组 ⇒ 记成"形状坏"(调用方据此决定不回写)。
std::vector<std::string> stringList(const json& v, bool& malformed)
{
    std::vector<std::string> out;
    if (!v.is_array()) {
        malformed = true;
        return out;
    }
    for (const auto& e : v) {
        if (e.is_string()) {
            out.push_back(e.get<std::string>());
        } else {
            malformed = true;
        }
    }
    return out;
}

std::string shapeErrorText(const char* what)
{
    return std::string("extra_data.backup_content 形状损坏(") + what
           + "):已按兜底判定,且不回写覆盖";
}

} // namespace

BackupSelection dirsModeSwitchBaseline(){
    // 契约默认值(SPEC 11:185-189):worlds/mods/plugins/config 开,
    // libraries/versions/coreJar/runningData 关。
    BackupSelection base;
    // **只有 includeWorlds 保持 true**:目录模式下用户勾的 world/ 必须进来,而
    // level-name 缺口机制是按 includeWorlds 决定往 include 还是 extraExcludes 里塞
    // 世界目录的(见头文件「与 SPEC §B8.5 第 3 条的偏离」)。其余可选组一律关,
    // 否则没勾的 config/、libraries/、versions/、根 jar 会从第 4 步漏到第 5 步被默认包含。
    base.includeMods = false;
    base.includePlugins = false;
    base.includeConfig = false;
    return base; // libraries/versions/coreJar/runningData 的契约默认已经是 false
}

// ===== 六之二、包内清单(P3)与缺口修复要用的两个小接口 =====================

bool listedAsUserEntry(const std::vector<std::string>& list, const std::string& relativePath)
{
    // 与 decideEntry 第 3 步**同一段判定**(listedAs);这里只是把它导出来,
    // 让包内清单(CCGSLBackupManifest.cpp)不必抄第二份匹配规则。
    const Analyzed in = analyze(relativePath);
    if (!in.safe) {
        return false; // 不安全路径不可能命中用户清单(与 decideEntry 第 0 步一致)
    }
    return listedAs(list, in.key);
}

ccgsl::json backupSelectionToJson(const BackupSelection& sel)
{
    json out = json::object();
    // Custom 是旧包的默认语义;省略缺省键保持既有续传清单字节不变。
    if (sel.cloudUploadMode != CloudUploadMode::Custom) {
        out["cloudUploadMode"] = cloudUploadModeName(sel.cloudUploadMode);
    }
    out["include"] = sel.extraIncludes;
    out["exclude"] = sel.extraExcludes;
    json sw = json::object();
    for (std::size_t i = 0; i < kSwitchCount; ++i) {
        sw[kSwitchKeys[i]] = switchAt(sel, i);
    }
    out["switches"] = sw;
    return out;
}

BackupSelection backupSelectionFromJson(const json& v, bool& malformed)
{
    malformed = false;
    BackupSelection out;
    if (!v.is_object()) {
        malformed = true;
        return out;
    }
    if (v.contains("cloudUploadMode")) {
        if (!v["cloudUploadMode"].is_string()) {
            malformed = true;
        } else {
            const auto mode = v["cloudUploadMode"].get<std::string>();
            out.cloudUploadMode = cloudUploadModeFromName(mode);
            if (mode != "smart" && mode != "full" && mode != "custom") {
                malformed = true;
            }
        }
    }
    if (v.contains("include")) {
        out.extraIncludes = stringList(v["include"], malformed);
    }
    if (v.contains("exclude")) {
        out.extraExcludes = stringList(v["exclude"], malformed);
    }
    if (v.contains("switches")) {
        const json& sw = v["switches"];
        if (!sw.is_object()) {
            malformed = true;
        } else {
            for (std::size_t i = 0; i < kSwitchCount; ++i) {
                const char* key = kSwitchKeys[i];
                if (!sw.contains(key)) {
                    continue; // 缺键 = 契约默认值(BackupSelection 的成员初值)
                }
                if (sw[key].is_boolean()) {
                    setSwitchAt(out, i, sw[key].get<bool>());
                } else {
                    malformed = true;
                }
            }
        }
    }
    return out;
}

bool markSelectionConfigUnreadable(SelectionResolution& out, const std::string& detail)
{
    // 磁盘上那份配置读不出来(用的是回退拷贝)⇒ 响亮 + 禁止回写。
    // 为什么连 needsPersist 一起清掉:needsPersist 会让调用方**写盘**
    // (CCGSLBackupContentStore::resolveBackupSelectionForServer 的最后一步),
    // 而这里要写的正是"回退拷贝 + 我们从它派生出来的内容" ⇒ 会把用户那份磁盘文件
    // (损坏但可能还有救)覆盖掉。缺口修复的核心就是禁止这一条。
    out.configFileUnreadable = true;
    out.allowWriteBack = false;
    out.needsPersist = false;
    out.configFileDetail = detail.empty()
        ? std::string("这份配置读不出来;当前显示的是一份回退拷贝,不会写回磁盘")
        : detail;
    if (out.detail.empty()) {
        out.detail = out.configFileDetail;
    }
    return false; // 明确返回 false:调用方**不许**写回
}

BackupContent readBackupContent(const json& extraData, std::string& error)
{
    error.clear();
    BackupContent out;
    if (!extraData.is_object() || !extraData.contains(kBackupContentKey)) {
        // 缺这一项 = "这台服务器还没有自己的意见" ⇒ present=false,
        // 调用方必须走兜底(旧全局 auto.sel → 契约默认值),**绝不是"全不选"**。
        return out;
    }
    const json& v = extraData[kBackupContentKey];
    if (!v.is_object()) {
        // 键在、值形状不对:present 仍然为 true —— 这是"有内容但坏了",
        // 不许当成"没有这一项"(否则迁移会把看不懂的选择静默覆盖掉)。
        out.present = true;
        out.wellFormed = false;
        out.raw = v;
        error = shapeErrorText("不是对象");
        return out;
    }
    out.present = true;
    out.raw = v; // 未认识的键原样留着:回写时以它为基础,不做"只认这几个键"的解析器
    if (v.contains("version") && v["version"].is_number_integer()) {
        out.version = v["version"].get<int>();
    }
    if (v.contains("mode") && v["mode"].is_string()) {
        out.mode = v["mode"].get<std::string>();
    }
    if (out.mode.empty()) {
        out.mode = kBackupContentModeDirs; // 前向兼容:不认识的/缺失的 mode 都当目录模式
    }
    out.migratedFrom = jget(v, "migratedFrom", std::string());
    out.updatedAt = jget(v, "updatedAt", std::string());

    bool malformed = false;
    if (v.contains("include")) {
        out.include = stringList(v["include"], malformed);
    }
    if (v.contains("exclude")) {
        out.exclude = stringList(v["exclude"], malformed);
    }
    if (v.contains("switches")) {
        const json& sw = v["switches"];
        if (!sw.is_object()) {
            malformed = true;
        } else {
            out.hasSwitches = true; // 缺的键用契约默认值(BackupSelection 成员初值)
            for (std::size_t i = 0; i < kSwitchCount; ++i) {
                const char* key = kSwitchKeys[i];
                if (!sw.contains(key)) {
                    continue;
                }
                if (sw[key].is_boolean()) {
                    setSwitchAt(out.switches, i, sw[key].get<bool>());
                } else {
                    malformed = true;
                }
            }
        }
    }
    if (malformed) {
        out.wellFormed = false;
        error = shapeErrorText("include/exclude/switches 的类型不对");
    }
    return out;
}

BackupContent readBackupContentFromServerConfig(const json& serverConfigJson, std::string& error)
{
    error.clear();
    if (!serverConfigJson.is_object() || !serverConfigJson.contains("extra_data") ||
        !serverConfigJson["extra_data"].is_object()) {
        return BackupContent{}; // 连 extra_data 都没有 = 没有这一项(不是"全不选")
    }
    return readBackupContent(serverConfigJson["extra_data"], error);
}

json backupContentToJson(const BackupContent& content)
{
    json out = content.raw.is_object() ? content.raw : json::object();
    out["version"] = content.version;
    out["mode"] = content.mode.empty() ? std::string(kBackupContentModeDirs) : content.mode;
    out["include"] = content.include;
    out["exclude"] = content.exclude;
    if (content.hasSwitches) {
        json sw = json::object();
        for (std::size_t i = 0; i < kSwitchCount; ++i) {
            sw[kSwitchKeys[i]] = switchAt(content.switches, i);
        }
        out["switches"] = sw;
    } else {
        out.erase("switches");
    }
    // 空值**不写键**:迁移产物不带 updatedAt ⇒ 两次迁移字节相同(幂等可验),
    // 也不给包内确定性(§B12.4)添一个墙钟。
    if (content.migratedFrom.empty()) {
        out.erase("migratedFrom");
    } else {
        out["migratedFrom"] = content.migratedFrom;
    }
    if (content.updatedAt.empty()) {
        out.erase("updatedAt");
    } else {
        out["updatedAt"] = content.updatedAt;
    }
    return out; // nlohmann 的对象默认按 key 排序 ⇒ 落盘字节稳定
}

bool applyBackupContentToServerConfig(json& serverConfigJson, const BackupContent& content)
{
    if (!serverConfigJson.is_object()) {
        // 调用方必须先 readServerConfig 拿到对象(不许从零构造:那会丢 extra_data)。
        return false;
    }
    // extra_data 的**其它**键整份带过去 —— 这就是"整体透传"不变量的实现点。
    json extra = (serverConfigJson.contains("extra_data") && serverConfigJson["extra_data"].is_object())
                     ? serverConfigJson["extra_data"]
                     : json::object();
    extra[kBackupContentKey] = backupContentToJson(content);
    if (serverConfigJson.contains("extra_data") && serverConfigJson["extra_data"] == extra) {
        return false; // 幂等:内容一字未变 ⇒ 调用方**不要**落盘
    }
    serverConfigJson["extra_data"] = std::move(extra);
    return true;
}

std::string serverConfigFingerprintWithoutBackupContent(const json& serverConfigJson)
{
    json copy = serverConfigJson;
    if (copy.is_object() && copy.contains("extra_data") && copy["extra_data"].is_object()) {
        copy["extra_data"].erase(kBackupContentKey);
    }
    return copy.dump(); // 键序归一的规范化 JSON:判据 8① 比的就是它
}

bool extraDataPreserved(const json& onDisk, const json& incoming, std::string& lost)
{
    lost.clear();
    const json before = (onDisk.is_object() && onDisk.contains("extra_data") &&
                         onDisk["extra_data"].is_object())
                            ? onDisk["extra_data"]
                            : json::object();
    if (before.empty()) {
        return true; // 本来就没有 extra_data:没有可丢的东西
    }
    const json after = (incoming.is_object() && incoming.contains("extra_data") &&
                        incoming["extra_data"].is_object())
                           ? incoming["extra_data"]
                           : json::object();
    for (auto it = before.begin(); it != before.end(); ++it) {
        if (!after.contains(it.key()) || after[it.key()] != it.value()) {
            if (!lost.empty()) {
                lost += ", ";
            }
            lost += it.key();
        }
    }
    return lost.empty();
}

BackupSelection selectionFromBackupContent(const BackupContent& content)
{
    if (!content.present) {
        // 「缺这项」不是「全不选」(§B11 判据 8④):调用方拿到的是 SPEC 契约默认值。
        // resolveBackupSelection() 走的就是这条;把它写在函数里,任何调用方都不可能
        // 因为"忘了判 present"把用户的选择清成空。
        return BackupSelection();
    }
    // §B8.5 的合并(**唯一实现**):include/exclude 是权威清单;开关基线来自内容
    // (迁移产物/预设按钮),没有就用目录模式的基线。
    BackupSelection sel = content.hasSwitches ? content.switches : dirsModeSwitchBaseline();
    sel.extraIncludes = content.include;
    sel.extraExcludes = content.exclude;
    return sel;
}

BackupContent backupContentFromSelection(const BackupSelection& sel, const MigrationInputs& inputs)
{
    BackupContent out;
    out.present = true;
    out.wellFormed = true;
    out.mode = kBackupContentModeDirs;
    out.hasSwitches = true;
    out.switches = sel; // ★ 等价性的第一支柱:8 开关原样带走(含"根 *.jar"这种展开不了的语义)
    out.migratedFrom = kBackupContentMigratedFromAutoSel;
    // 展开(§B8.3 的措辞)只是给目录树 UI 读的可读投影;权威是上面的 switches。
    for (const std::string& s : sel.extraIncludes) {
        pushUnique(out.include, s);
    }
    for (const std::string& s : sel.extraExcludes) {
        pushUnique(out.exclude, s);
    }
    // 世界目录:与 core/CCGSLCloudBackup.cpp:146-158 applyWorldNameGap 同形 ——
    // 开 ⇒ include,关 ⇒ exclude。等价性的第二支柱:旧代码也是这么把 level-name
    // 家族写进两个清单的,所以迁移后的判定结果与迁移前逐条相同。
    const std::vector<std::string>& worlds =
        inputs.worldDirs.empty() ? defaultWorldDirs() : inputs.worldDirs;
    for (const std::string& d : worlds) {
        if (sel.includeWorlds) {
            pushUnique(out.include, d);
        } else {
            pushUnique(out.exclude, d);
        }
    }
    // 关着的开关**绝不**展开成 exclude:那是用户清单第 1 步,会把用户 extraIncludes
    // 想救的目录一起排掉(C-7 之后更是如此)⇒ 与旧行为不等价。
    if (sel.includeMods) {
        pushUnique(out.include, "mods");
    }
    if (sel.includePlugins) {
        pushUnique(out.include, "plugins");
    }
    if (sel.includeConfig) {
        pushUnique(out.include, "config");
    }
    if (sel.includeLibraries) {
        pushUnique(out.include, "libraries");
    }
    if (sel.includeVersions) {
        pushUnique(out.include, "versions");
    }
    if (sel.includeCoreJar) {
        pushUnique(out.include, inputs.coreJarName); // 具体文件名;空 ⇒ 表达不出来(靠 switches 兜底)
    }
    return out;
}

MigrationInputs migrationInputsFromServerConfig(const json& serverConfigJson)
{
    MigrationInputs in;
    if (serverConfigJson.is_object()) {
        in.coreJarName = jget(serverConfigJson, "core_file_name", std::string());
    }
    return in;
}

LegacyAutoSelState readLegacyAutoSelection(const std::string& cloudBackupsJsonText,
                                           BackupSelection& out, std::string& detail)
{
    out = BackupSelection();
    detail.clear();
    if (cloudBackupsJsonText.empty()) {
        return LegacyAutoSelState::Missing; // 文件不存在/读不到:没有旧数据要迁
    }
    json root;
    try {
        root = json::parse(cloudBackupsJsonText);
    } catch (...) {
        detail = "旧云备份配置(CCGSL/cloud_backups.json)解析失败";
        return LegacyAutoSelState::Unreadable;
    }
    if (!root.is_object()) {
        detail = "旧云备份配置(CCGSL/cloud_backups.json)的根不是对象";
        return LegacyAutoSelState::Unreadable;
    }
    // 落盘形状见 core/CCGSLCloudBackupStore.cpp:24-25(kRootKeyAuto="auto")+
    // core/CCGSLCloudScheduler.cpp:77-101(configToJson 把 sel 写在 auto 里)
    // ⇒ 旧选择的位置就是 **auto.sel**。根级 sel 也认(历史上手写/手工改过的文件),
    // 两者都没有才算"没有选择"。
    const json* selOwner = nullptr;
    if (root.contains("auto")) {
        if (!root["auto"].is_object()) {
            detail = "旧云备份配置的 auto 不是对象";
            return LegacyAutoSelState::Unreadable;
        }
        selOwner = &root["auto"];
    }
    const char* ownerName = "auto.sel";
    if ((selOwner == nullptr || !selOwner->contains("sel")) && root.contains("sel")) {
        selOwner = &root;
        ownerName = "sel";
    }
    if (selOwner == nullptr || !selOwner->contains("sel")) {
        // 文件在但没有 sel:今天的调度器(configFromJson)也是用契约默认值 ⇒ 无选择可迁。
        return LegacyAutoSelState::NoSelection;
    }
    const json& sel = (*selOwner)["sel"];
    if (!sel.is_object()) {
        detail = std::string("旧云备份配置的 ") + ownerName + " 不是对象";
        return LegacyAutoSelState::Unreadable;
    }
    // 与 core/CCGSLCloudScheduler.cpp:121-150(configFromJson)同语义:缺键用契约
    // 默认值、非字符串元素跳过 —— 迁移必须与"旧调度器当时读到的东西"逐条一致。
    for (std::size_t i = 0; i < kSwitchCount; ++i) {
        setSwitchAt(out, i, jget(sel, kSwitchKeys[i], switchAt(out, i)));
    }
    if (sel.contains("extraIncludes") && sel["extraIncludes"].is_array()) {
        out.extraIncludes.clear();
        for (const auto& v : sel["extraIncludes"]) {
            if (v.is_string()) {
                out.extraIncludes.push_back(v.get<std::string>());
            }
        }
    }
    if (sel.contains("extraExcludes") && sel["extraExcludes"].is_array()) {
        out.extraExcludes.clear();
        for (const auto& v : sel["extraExcludes"]) {
            if (v.is_string()) {
                out.extraExcludes.push_back(v.get<std::string>());
            }
        }
    }
    return LegacyAutoSelState::Readable;
}

SelectionResolution resolveBackupSelection(const json& serverConfigJson,
                                           const std::string& cloudBackupsJsonText,
                                           const MigrationInputs& inputs)
{
    SelectionResolution out;
    std::string contentError;
    const BackupContent content = readBackupContentFromServerConfig(serverConfigJson, contentError);

    // 1) 该服务器自己的选择 = 权威(§B8.6 第一行)。用户改过之后**永远不会**被旧的
    //    全局 auto.sel 覆盖回去(判据 8③ 的后半条就断在这里)。
    if (content.present && content.wellFormed) {
        out.content = content;
        out.sel = selectionFromBackupContent(content);
        out.source = SelectionSource::BackupContent;
        return out;
    }

    // 2) 旧全局 auto.sel:只在 backup_content 缺失(旧用户没迁过)或形状坏时兜底。
    BackupSelection legacy;
    std::string legacyDetail;
    const LegacyAutoSelState legacyState =
        readLegacyAutoSelection(cloudBackupsJsonText, legacy, legacyDetail);

    if (legacyState == LegacyAutoSelState::Readable) {
        const bool corrupt = content.present && !content.wellFormed;
        out.content = backupContentFromSelection(legacy, inputs);
        out.sel = selectionFromBackupContent(out.content);
        out.source = SelectionSource::LegacyAutoSelection;
        // 缺失 ⇒ 一次性迁移(§C-6(a));**形状坏 ⇒ 不回写**(留着原文给人查,
        // 也绝不把看不懂的选择静默替换掉)。
        out.needsPersist = !content.present;
        out.contentCorrupt = corrupt;
        out.detail = corrupt ? contentError : std::string();
        return out;
    }

    // 3) 两个来源都不可用 ⇒ SPEC 第 11 节的冻结默认值(**不是「全不选」**,判据 8④)。
    if (content.present && !content.wellFormed) {
        out.contentCorrupt = true;
        out.detail = contentError;
    } else if (legacyState == LegacyAutoSelState::Unreadable) {
        // 「响亮处理,不静默清空用户选择」:旧文件损坏时**一个字节都不写**,
        // 只按冻结默认值跑 + 把原因交出去显示。
        out.legacyUnreadable = true;
        out.detail = legacyDetail;
    }
    out.sel = BackupSelection();
    out.source = SelectionSource::ContractDefaults;
    return out;
}

bool backupContentMigrationDone(const json& serverConfigJson)
{
    std::string error;
    return readBackupContentFromServerConfig(serverConfigJson, error).present;
}

} // namespace cloud
} // namespace ccgsl
