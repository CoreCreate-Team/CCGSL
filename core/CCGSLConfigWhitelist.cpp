/*
 * CCGSL - CoreCreateGameServerLauncher
 * CCGSL 侧配置的备份白名单 + 三层补齐(SPEC P6)。设计与纪律见头文件。
 */
#include "CCGSLConfigWhitelist.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <set>

namespace ccgsl {
namespace cloud {

namespace {

std::string lowerAscii(std::string s)
{
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string valueToText(const ccgsl::json& v)
{
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (v.is_null()) {
        return std::string();
    }
    return v.dump();
}

// 路径归一(判定用):反斜杠 → 正斜杠,去掉末尾分隔符,**大小写不敏感**
// (Windows 路径大小写不敏感;两侧都按小写比 ⇒ 不因大小写差异误判成"本机没有")。
std::string normPathKey(const std::string& p)
{
    std::string s = p;
    std::replace(s.begin(), s.end(), '\\', '/');
    while (s.size() > 1 && s.back() == '/') {
        s.pop_back();
    }
    return lowerAscii(s);
}

bool containsAny(const std::string& hay, const std::vector<std::string>& needles)
{
    for (const std::string& n : needles) {
        if (hay.find(n) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// 值是"长而不透明的串"(令牌/密钥的典型形状):40+ 个 base64/hex 字符,且**大小写与
// 数字都有**(base64/hex 令牌的典型形态)。
// 为什么这么窄:这是一条**会拦住备份**的闸门,误报的代价直接落在用户身上。
// 三条收紧都写在下面:
//   ① 含 '/' 或 '\' 的按**路径/URL**处理,不走"不透明串"判定(真实令牌极少带分隔符,
//      而用户勾选的目录名可能很长);URL 里带的凭据由上面的 `token=`/`Bearer ` 兜;
//   ② 收窄后仍偏向误报(误报的后果是"这一份配置不许进包 + 响亮说出来" = 可见可修,
//      漏报的后果是"用户的令牌被上传到云端" = 不可逆)。
bool looksLikeOpaqueBlob(const std::string& s)
{
    if (s.size() < 40) {
        return false;
    }
    bool hasUpper = false, hasLower = false, hasDigit = false;
    for (char c : s) {
        if (c == '/' || c == '\\') {
            return false; // 路径/URL:不走这条
        }
        if (c >= 'A' && c <= 'Z') {
            hasUpper = true;
            continue;
        }
        if (c >= 'a' && c <= 'z') {
            hasLower = true;
            continue;
        }
        if (c >= '0' && c <= '9') {
            hasDigit = true;
            continue;
        }
        if (c == '+' || c == '=' || c == '_' || c == '-') {
            continue;
        }
        return false;
    }
    return hasUpper && hasLower && hasDigit;
}

// 允许进包的键集合**从表里派生**(单一来源):表是唯一真相,
// 谁在表里把某个键标成 BackUp,投影就跟着放行 —— 不存在"表里改了、投影没改"
// 这种漂移(判据 2-b/2-c/2-d 就是钉这条的)。
void collectAllowedKeys(std::set<std::string>& topLevel, std::set<std::string>& extraData)
{
    std::size_t n = 0;
    const ConfigKeyRule* table = ccgslConfigKeyTable(n);
    for (std::size_t i = 0; i < n; ++i) {
        if (table[i].decision != ConfigKeyDecision::BackUp) {
            continue;
        }
        const std::string keyPath = table[i].keyPath;
        static const std::string kPrefix = "extra_data.";
        if (keyPath.rfind(kPrefix, 0) == 0) {
            extraData.insert(keyPath.substr(kPrefix.size()));
        } else {
            topLevel.insert(keyPath);
        }
    }
}

} // namespace

const ConfigKeyRule* ccgslConfigKeyTable(std::size_t& count)
{
    // 表 = **唯一真相**(打包投影、恢复拒绝、判据三处都读它)。
    // 每条 BackUp 都必须能回答"为什么它是可携带的";每条 NeverBackUp 必须写清
    // 为什么不能携带(机器相关 / 本机记账 / 运行期状态 / 凭据类)。
    static const ConfigKeyRule kTable[] = {
        // ---- 要备份:与本机无关联的可携带配置 ----
        { "name", ConfigKeyDecision::BackUp,
          "服务器标识:恢复时按它映射回服务器目录名", "core/CCGSLJsonSafe.h:189-202 buildServerInputJson" },
        { "server_type", ConfigKeyDecision::BackUp,
          "玩法/核心类型(forge/fabric/paper…):与本机无关", "buildServerInputJson" },
        { "core_file_name", ConfigKeyDecision::BackUp,
          "核心文件名:恢复时用于报告\"缺哪个核心文件\",不是核心文件本体",
          "buildServerInputJson;core/CCGSLBackupFilter.cpp:1610 migrationInputsFromServerConfig" },
        { "min_memory", ConfigKeyDecision::BackUp, "用户内存设置(下界):与本机无关",
          "buildServerInputJson" },
        { "max_memory", ConfigKeyDecision::BackUp, "用户内存设置(上界):与本机无关",
          "buildServerInputJson" },
        { "memory_unit", ConfigKeyDecision::BackUp, "内存单位(M/G):与本机无关",
          "buildServerInputJson" },
        { "jvm_arg", ConfigKeyDecision::BackUp, "用户 JVM 参数:与本机无关(不含凭据)",
          "buildServerInputJson" },
        { "output_decoding", ConfigKeyDecision::BackUp, "终端输出解码偏好", "buildServerInputJson" },
        { "input_encoding", ConfigKeyDecision::BackUp, "终端输入编码偏好", "buildServerInputJson" },
        { "icon", ConfigKeyDecision::BackUp, "图标(纯显示)", "buildServerInputJson" },
        { "extra_data.backup_content", ConfigKeyDecision::BackUp,
          "用户的备份内容选择(§B8.3/P2;含 switches 若存在)—— 恢复它才有\"同一份选择\"",
          "core/CCGSLBackupFilter.h:286-289" },
        { "extra_data.server_id", ConfigKeyDecision::BackUp,
          "既有服务器 id:清单归属与\"是不是同一台\"的核对依据(不新造 id)",
          "core/CCGSLServerManager.cpp:226" },

        // ---- 绝不备份:机器相关路径 ----
        { "java_path", ConfigKeyDecision::NeverBackUp,
          "机器相关路径:本机 JDK 绝对路径,换机器必然错(走第 1/2 层补齐)",
          "buildServerInputJson;core/CCGSLServerManager.h" },
        { "extra_data.external_dir", ConfigKeyDecision::NeverBackUp,
          "机器相关路径:外部控制器目录,换机器必然错(走第 1/2 层补齐)",
          "core/CCGSLServerManager.h:74 kExternalDirKey" },

        // ---- 绝不备份:本机记账 / 运行期状态 ----
        { "extra_data.server_names", ConfigKeyDecision::NeverBackUp,
          "本机改名记账(旧名→新名映射):属于本机目录现状,不是可携带配置",
          "core/CCGSLServerManager.cpp:226" },
        { "extra_data.stop_command", ConfigKeyDecision::NeverBackUp,
          "运行期指令:本机启动/停止流程按核心事实重推,不由备份覆盖",
          "core/CCGSLServerManagerUtils.h:85 kStopCommandKey" },
        { "first_start_time", ConfigKeyDecision::NeverBackUp,
          "本机计时(第一次启动时刻):换机器无意义", "本机配置/既有字段" },
    };
    count = sizeof(kTable) / sizeof(kTable[0]);
    return kTable;
}

ConfigKeyRule ccgslConfigKeyDecision(const std::string& keyPath)
{
    std::size_t n = 0;
    const ConfigKeyRule* table = ccgslConfigKeyTable(n);
    for (std::size_t i = 0; i < n; ++i) {
        if (keyPath == table[i].keyPath) {
            return table[i];
        }
    }
    // 白名单语义:**未登记 = 默认拒绝**(并记进审计,不静默)。
    static const ConfigKeyRule kUnlisted = {
        "", ConfigKeyDecision::NeverBackUp,
        "未登记键(白名单默认拒绝:没写进表就不进包)", "本文件 ccgslConfigKeyTable"
    };
    return kUnlisted;
}

bool looksLikeSecretKeyName(const std::string& keyName)
{
    const std::string k = lowerAscii(keyName);
    static const std::vector<std::string> kPatterns = {
        "password", "passwd", "token", "secret", "credential", "api_key", "apikey",
        "private_key", "cookie", "jwt", "session_key", "access_key", "auth_key",
    };
    return containsAny(k, kPatterns);
}

bool looksLikeSecretValue(const std::string& value)
{
    if (value.empty()) {
        return false;
    }
    const std::string lower = lowerAscii(value);
    // ① 结构化形态:`password=…` / `token=…`(与 §B9 的敏感键表同一思路)
    static const std::vector<std::string> kInline = {
        "password=", "passwd=", "token=", "secret=", "api_key=", "apikey=",
        "credential=", "access_key=", "auth_key=",
    };
    if (containsAny(lower, kInline)) {
        return true;
    }
    // ② HTTP 授权头形态
    if (lower.rfind("bearer ", 0) == 0 || lower.rfind("basic ", 0) == 0) {
        return true;
    }
    // ③ 长而不透明的串(令牌/密钥)
    return looksLikeOpaqueBlob(value);
}

namespace {

std::vector<std::string> topLevelKeysOf(const ccgsl::json& obj)
{
    std::vector<std::string> out;
    if (!obj.is_object()) {
        return out;
    }
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        out.push_back(it.key());
    }
    return out;
}

} // namespace

ConfigProjectionResult projectServerConfigForBackup(const ccgsl::json& serverConfigJson)
{
    ConfigProjectionResult out;
    if (!serverConfigJson.is_object()) {
        return out; // 不是对象 ⇒ 投影为空(调用方按"没有可备份的配置"处理)
    }
    std::set<std::string> topAllowed;
    std::set<std::string> extraAllowed;
    collectAllowedKeys(topAllowed, extraAllowed); // 单一来源:白名单表
    for (const std::string& key : topLevelKeysOf(serverConfigJson)) {
        if (looksLikeSecretKeyName(key)) {
            // 凭据形状的键:无论表里怎么写都**不进包**(形状级兜底)。
            out.secretKeys.push_back(key);
            out.droppedKeys.push_back(key);
            continue;
        }
        if (key == "extra_data") {
            if (!serverConfigJson[key].is_object()) {
                out.droppedKeys.push_back(key);
                continue;
            }
            ccgsl::json extra = ccgsl::json::object();
            for (const std::string& ekey : topLevelKeysOf(serverConfigJson[key])) {
                const std::string path = "extra_data." + ekey;
                if (looksLikeSecretKeyName(ekey)) {
                    out.secretKeys.push_back(path);
                    out.droppedKeys.push_back(path);
                    continue;
                }
                if (extraAllowed.count(ekey) != 0) {
                    extra[ekey] = serverConfigJson[key][ekey];
                    out.backedUpKeys.push_back(path);
                } else {
                    out.droppedKeys.push_back(path);
                }
            }
            if (!extra.empty()) {
                out.projected["extra_data"] = extra;
            }
            continue;
        }
        if (topAllowed.count(key) != 0) {
            out.projected[key] = serverConfigJson[key];
            out.backedUpKeys.push_back(key);
        } else {
            out.droppedKeys.push_back(key);
        }
    }
    return out;
}

SecretScanResult scanJsonForSecrets(const ccgsl::json& root, const std::string& where)
{
    SecretScanResult out;
    if (root.is_object()) {
        for (auto it = root.begin(); it != root.end(); ++it) {
            const std::string path = where.empty() ? it.key() : (where + "." + it.key());
            if (looksLikeSecretKeyName(it.key())) {
                out.ok = false;
                out.violations.push_back(path + "(键名形状)");
            }
            const SecretScanResult sub = scanJsonForSecrets(*it, path);
            if (!sub.ok) {
                out.ok = false;
                for (const std::string& v : sub.violations) {
                    out.violations.push_back(v);
                }
            }
        }
        return out;
    }
    if (root.is_array()) {
        std::size_t i = 0;
        for (const auto& e : root) {
            const std::string path = where + "[" + std::to_string(i) + "]";
            const SecretScanResult sub = scanJsonForSecrets(e, path);
            if (!sub.ok) {
                out.ok = false;
                for (const std::string& v : sub.violations) {
                    out.violations.push_back(v);
                }
            }
            ++i;
        }
        return out;
    }
    if (root.is_string() && looksLikeSecretValue(root.get<std::string>())) {
        out.ok = false;
        out.violations.push_back(where + "(值形状)"); // **不回显值原文**
    }
    return out;
}

SecretScanResult auditNoSecretsInConfigProjection(const ccgsl::json& projected)
{
    return scanJsonForSecrets(projected, std::string());
}

std::string ConfigEntryProjection::auditLine() const
{
    std::string s = ok ? "配置已按白名单投影" : "配置读不出来(原样进包,未做白名单投影)";
    s += " backedUp=" + std::to_string(backedUpKeys.size());
    s += " dropped=" + std::to_string(droppedKeys.size());
    s += " secrets=" + std::to_string(secretKeys.size());
    if (!error.empty()) {
        s += " reason=" + error;
    }
    return s; // 只写键**数量**与原因:值可能是凭据,一个都不回显
}

ConfigEntryProjection projectServerConfigTextForBackup(const std::string& originalText)
{
    ConfigEntryProjection out;
    out.text = originalText; // 默认原样(ok=false 的那条路就是它)
    if (originalText.empty()) {
        out.error = "配置原文为空";
        return out;
    }
    ccgsl::json parsed;
    try {
        parsed = ccgsl::json::parse(originalText);
    } catch (const ccgsl::json::parse_error& e) {
        // what() embeds the input near the failure, which may contain a key or
        // password. The parser's numeric byte position is safe to report.
        out.error = std::string("非法 JSON:位置 byte=") + std::to_string(e.byte);
        return out;
    } catch (const std::exception&) {
        out.error = "非法 JSON:解析失败(无法确定位置)";
        return out;
    }
    if (!parsed.is_object()) {
        out.error = "JSON 根不是对象";
        return out;
    }
    const ConfigProjectionResult pr = projectServerConfigForBackup(parsed);
    out.ok = true;
    out.text = pr.projected.dump(2); // 确定性:键序由 nlohmann 的对象序(有序 map)保证
    out.backedUpKeys = pr.backedUpKeys;
    out.droppedKeys = pr.droppedKeys;
    out.secretKeys = pr.secretKeys;
    return out;
}

// ---------------------------------------------------------------- 三层补齐

const char* restoreLayerName(RestoreLayer layer)
{
    switch (layer) {
    case RestoreLayer::KeepDefault: return "第 0 层 保持默认";
    case RestoreLayer::AutoFill:    return "第 1 层 自动补齐";
    default:                        return "第 2 层 用户重映射";
    }
}

bool LocalFacts::pathExists(const std::string& p) const
{
    const std::string key = normPathKey(p);
    if (key.empty()) {
        return false;
    }
    for (const std::string& e : existingPaths) {
        if (normPathKey(e) == key) {
            return true;
        }
    }
    return false;
}

std::string LocalFacts::localValueOf(const std::string& keyPath) const
{
    for (const auto& kv : localValues) {
        if (kv.first == keyPath) {
            return kv.second;
        }
    }
    return std::string();
}

namespace {

// 表里"参与三层分派"的键(顺序固定 ⇒ 计划与清单行的顺序稳定)。
const char* const kDispatchKeys[] = {
    "name",
    "server_type",
    "core_file_name",
    "min_memory",
    "max_memory",
    "memory_unit",
    "jvm_arg",
    "output_decoding",
    "input_encoding",
    "icon",
    "extra_data.backup_content",
    "extra_data.server_id",
    "java_path",
    "extra_data.external_dir",
    "extra_data.server_names",
    "extra_data.stop_command",
};

bool packagedHas(const ccgsl::json& packaged, const std::string& keyPath)
{
    const std::size_t dot = keyPath.find('.');
    if (dot == std::string::npos) {
        return packaged.is_object() && packaged.contains(keyPath);
    }
    const std::string head = keyPath.substr(0, dot);
    const std::string tail = keyPath.substr(dot + 1);
    if (!packaged.is_object() || !packaged.contains(head) || !packaged[head].is_object()) {
        return false;
    }
    return packaged[head].contains(tail);
}

ccgsl::json packagedGet(const ccgsl::json& packaged, const std::string& keyPath)
{
    if (!packagedHas(packaged, keyPath)) {
        return ccgsl::json();
    }
    const std::size_t dot = keyPath.find('.');
    if (dot == std::string::npos) {
        return packaged[keyPath];
    }
    return packaged[keyPath.substr(0, dot)][keyPath.substr(dot + 1)];
}

// "这一项需要用户决定"的判定:机器相关路径 + 身份/映射 + 覆盖用户既有选择。
// 判据钉住的是:凡 UserRemap,**needsUserDecision 必须为真**且必须有清单行。
bool isUserDecisionKey(const std::string& keyPath)
{
    static const std::vector<std::string> kKeys = {
        "name", "extra_data.server_id", "extra_data.external_dir", "java_path",
        "extra_data.server_names", "extra_data.stop_command", "extra_data.backup_content",
    };
    return std::find(kKeys.begin(), kKeys.end(), keyPath) != kKeys.end();
}

} // namespace

RestoreDecision requiredRestoreDecision(const std::string& keyPath, bool packagePresent,
                                      const ccgsl::json& packaged, const LocalFacts& facts)
{
    RestoreDecision d;
    const std::string pkg = packagePresent ? valueToText(packagedGet(packaged, keyPath))
                                           : std::string();

    if (keyPath == "java_path") {
        if (!pkg.empty()) {
            if (facts.pathExists(pkg)) {
                d.layer = RestoreLayer::AutoFill;
                d.proposedValue = pkg;
                d.evidence = "本机已存在这个 JDK 路径(本机既有事实,无需猜)";
                return d;
            }
            if (!facts.registeredJavaPath.empty()) {
                d.layer = RestoreLayer::AutoFill;
                d.proposedValue = facts.registeredJavaPath;
                d.evidence = "包内原值 " + pkg + " 在本机不存在 ⇒ 按本机全局设置里登记的 JDK 补齐";
                return d;
            }
            d.layer = RestoreLayer::UserRemap; // 包内是别的机器上的 JDK 路径,本机也没有登记过
            d.needsUserDecision = true;
            d.proposedValue = pkg;
            d.evidence = "包内是别的机器上的 JDK 路径,本机也没有登记过 JDK ⇒ 请你选一个(或保持默认)";
            return d;
        }
        // 包内没有(白名单**从来不带** java_path):本机能用就保持,补不出来就问。
        if (!facts.localJavaPath.empty() && facts.pathExists(facts.localJavaPath)) {
            d.layer = RestoreLayer::KeepDefault;
            d.proposedValue = facts.localJavaPath;
            d.evidence = "包内没有这一项,本机已有可用 JDK ⇒ 保持默认(不写)";
            return d;
        }
        if (!facts.registeredJavaPath.empty()) {
            d.layer = RestoreLayer::AutoFill;
            d.proposedValue = facts.registeredJavaPath;
            d.evidence = "本机全局设置里登记的 JDK:" + facts.registeredJavaPath
                + "(包内原值:无 —— 白名单不带机器相关路径)⇒ 自动补齐";
            return d;
        }
        d.layer = RestoreLayer::UserRemap;
        d.needsUserDecision = true;
        d.evidence = "本机没有可用 JDK,也没有登记过 ⇒ 请你选一个(或保持默认)";
        return d;
    }
    if (keyPath == "extra_data.external_dir") {
        if (!pkg.empty()) {
            if (facts.pathExists(pkg)) {
                d.layer = RestoreLayer::AutoFill;
                d.proposedValue = pkg;
                d.evidence = "本机已存在这个目录(同一台机器/同一目录)⇒ 原值可用";
                return d;
            }
            d.layer = RestoreLayer::UserRemap;
            d.needsUserDecision = true;
            d.proposedValue = pkg;
            d.evidence = "外部控制器目录是**机器相关路径**,本机不存在 " + pkg
                + " ⇒ 请你重新映射到本机的服务器目录(或保持默认)";
            return d;
        }
        if (!facts.localExternalDir.empty() && facts.pathExists(facts.localExternalDir)) {
            d.layer = RestoreLayer::KeepDefault;
            d.proposedValue = facts.localExternalDir;
            d.evidence = "本机已经是外部控制器模式 ⇒ 保持默认(不写)";
            return d;
        }
        if (!facts.serverDirExists) {
            // 跨设备/全新恢复:本机连这台服务器的目录都没有 ⇒ 这是**用户决定**,
            // 不许静默按默认(§Σ.9:"恢复完直接启动"的已验证范围只有同一台机器/同一目录)。
            d.layer = RestoreLayer::UserRemap;
            d.needsUserDecision = true;
            d.evidence = "本机没有这台服务器的目录(新机器/新目录):请你决定恢复到哪里"
                         "(普通模式新建目录,或指到一个已有的服务器文件夹);跨设备未验证";
            return d;
        }
        d.layer = RestoreLayer::KeepDefault;
        d.evidence = "包内没有这一项,本机也不是外部控制器模式 ⇒ 保持默认(不猜)";
        return d;
    }
    if (keyPath == "name") {
        if (!packagePresent) {
            d.layer = RestoreLayer::KeepDefault;
            d.evidence = "包内没有这一项 ⇒ 保持本机名字(不猜)";
            return d;
        }
        if (facts.localServerName.empty() || facts.localServerName == pkg) {
            d.layer = RestoreLayer::AutoFill;
            d.proposedValue = pkg;
            d.evidence = "本机目标服务器名与包内一致(或本机还没有名字)⇒ 原值落地";
            return d;
        }
        d.layer = RestoreLayer::UserRemap;
        d.needsUserDecision = true;
        d.proposedValue = pkg;
        d.evidence = "包内名字 " + pkg + " 与本机目标名 " + facts.localServerName
            + " 不同 ⇒ 请你决定是否改名/映射";
        return d;
    }
    if (keyPath == "extra_data.server_id") {
        if (!packagePresent || pkg.empty()) {
            d.layer = RestoreLayer::KeepDefault;
            d.evidence = "包内没登记 server_id ⇒ 不写(**不新造 id**)";
            return d;
        }
        if (facts.localServerId.empty()) {
            d.layer = RestoreLayer::AutoFill;
            d.proposedValue = pkg;
            d.evidence = "本机这台服务器还没登记 server_id ⇒ 落地包内这一只(不新造)";
            return d;
        }
        if (facts.localServerId == pkg) {
            d.layer = RestoreLayer::KeepDefault;
            d.proposedValue = pkg;
            d.evidence = "本机 server_id 与包内一致 ⇒ 已经一致,不写";
            return d;
        }
        d.layer = RestoreLayer::UserRemap;
        d.needsUserDecision = true;
        d.proposedValue = pkg;
        d.evidence = "包内 server_id(" + pkg + ")与本机登记(" + facts.localServerId
            + ")不同 ⇒ 这可能不是同一台服务器,请你确认";
        return d;
    }
    if (keyPath == "extra_data.server_names") {
        if (!packagePresent) {
            d.layer = RestoreLayer::KeepDefault;
            d.evidence = "包内没有这一项 ⇒ 保持本机的改名记账(白名单从不带它)";
            return d;
        }
        d.layer = RestoreLayer::UserRemap;
        d.needsUserDecision = true;
        d.proposedValue = pkg;
        d.evidence = "改名记账是本机目录现状 ⇒ 请你决定是否沿用包内的旧名映射";
        return d;
    }
    if (keyPath == "extra_data.stop_command") {
        if (!packagePresent) {
            d.layer = RestoreLayer::KeepDefault;
            d.evidence = "包内没有这一项 ⇒ 保持默认(由本机启动流程按核心事实重推)";
            return d;
        }
        d.layer = RestoreLayer::UserRemap;
        d.needsUserDecision = true;
        d.proposedValue = pkg;
        d.evidence = "停止指令会影响服务器怎么被停 ⇒ 请你确认(默认由本机启动流程按核心事实重推)";
        return d;
    }
    if (keyPath == "extra_data.backup_content") {
        if (!packagePresent) {
            d.layer = RestoreLayer::KeepDefault;
            d.evidence = "包内没有这一项(旧包)⇒ 保持本机的备份内容选择";
            return d;
        }
        if (!facts.localHasBackupContent) {
            d.layer = RestoreLayer::AutoFill;
            d.proposedValue = pkg;
            d.evidence = "本机这台服务器还没有自己的备份内容选择 ⇒ 用包内那一份";
            return d;
        }
        d.layer = RestoreLayer::UserRemap;
        d.needsUserDecision = true;
        d.proposedValue = pkg;
        d.evidence = "本机已有自己的备份内容选择 ⇒ 请你决定用包内的还是保留本机的(不许静默覆盖)";
        return d;
    }
    // 其余白名单键都是"与本机无关的可携带值" ⇒ 第 1 层直接落地(留审计)。
    if (!packagePresent) {
        d.layer = RestoreLayer::KeepDefault;
        d.evidence = "包内没有这一项 ⇒ 保持本机默认值(不猜)";
        return d;
    }
    d.layer = RestoreLayer::AutoFill;
    d.proposedValue = pkg;
    d.evidence = "与本机无关联的可携带值 ⇒ 直接落地(值不依赖本机既有事实)";
    return d;
}

RestorePlan planCcgslConfigRestore(const ccgsl::json& packaged, const LocalFacts& facts)
{
    RestorePlan plan;
    // ① 先拒绝"包内出现了非白名单键"(白名单在恢复侧**再执行一遍**;防御纵深)。
    //    只有非白名单键才被拒绝 + 响亮;缺失不影响。
    {
        std::vector<std::string> keys;
        if (packaged.is_object()) {
            for (auto it = packaged.begin(); it != packaged.end(); ++it) {
                if (it.key() == "extra_data" && it->is_object()) {
                    for (auto eit = it->begin(); eit != it->end(); ++eit) {
                        keys.push_back("extra_data." + eit.key());
                    }
                } else {
                    keys.push_back(it.key());
                }
            }
        }
        for (const std::string& k : keys) {
            if (looksLikeSecretKeyName(k.substr(k.find('.') == std::string::npos ? 0 : k.find('.') + 1))) {
                plan.rejectedKeys.push_back(k + "(凭据形状:绝不落地)");
                continue;
            }
            if (ccgslConfigKeyDecision(k).decision != ConfigKeyDecision::BackUp) {
                plan.rejectedKeys.push_back(k + "(不在备份白名单里 ⇒ 拒绝落地)");
            }
        }
    }
    // ② 逐键三层分派(**表驱动**:与 requiredRestoreLayer 同一份判定)。
    for (const char* key : kDispatchKeys) {
        const std::string keyPath = key;
        const bool present = packagedHas(packaged, keyPath);
        const RestoreDecision d = requiredRestoreDecision(keyPath, present, packaged, facts);
        RestoreItemPlan item;
        item.keyPath = keyPath;
        item.layer = d.layer;
        item.needsUserDecision = d.needsUserDecision;
        item.writesValue = (d.layer == RestoreLayer::AutoFill);
        item.packagedValue = present ? valueToText(packagedGet(packaged, keyPath)) : std::string();
        // 审计里的"原值":优先用本机配置里**真的**有的那个值;没有再退回本机事实。
        item.localValue = facts.localValueOf(keyPath);
        if (item.localValue.empty()) {
            item.localValue =
                (keyPath == "java_path") ? facts.localJavaPath
                : (keyPath == "extra_data.external_dir") ? facts.localExternalDir
                : (keyPath == "extra_data.server_id") ? facts.localServerId
                : (keyPath == "name") ? facts.localServerName
                                      : std::string();
        }
        item.proposedValue = d.proposedValue;
        item.evidence = d.evidence;
        plan.items.push_back(item);
        const RestoreLayer layer = d.layer;

        if (layer == RestoreLayer::AutoFill) {
            // 审计留痕:补齐了什么 / 依据是什么 / 原值是什么(用户能看到)。
            plan.auditLines.push_back(std::string("[") + restoreLayerName(layer) + "] " + keyPath
                                      + " ← " + item.proposedValue + " (依据:" + d.evidence
                                      + ";原值:" + item.localValue + ")");
        } else if (layer == RestoreLayer::UserRemap) {
            plan.checklistLines.push_back(std::string("[") + restoreLayerName(layer) + "] " + keyPath
                                         + " 建议值:" + item.proposedValue + " — " + d.evidence);
        }
    }
    // ③ 硬边界:核心游戏文件(**不在这三层里**)—— 缺了就响亮报告 + 交既有流程。
    //    这一行只是把硬边界登记进计划(分类与处置契约在 classifyRestoreSubject /
    //    coreFileBoundaryContract);真正的"缺了哪些"由调用方按清单条目算出来喂进来。
    plan.coreFileReports.push_back(coreFileHandoffNotice({}));
    return plan;
}

bool checkNoSilentDefaultForUserDecisions(const RestorePlan& plan, const ccgsl::json& packaged,
                                          const LocalFacts& facts, std::string& problem)
{
    problem.clear();
    // 判据:凡是 requiredRestoreLayer 判为 UserRemap 的键,计划里必须
    //   layer==UserRemap && needsUserDecision && 有对应的启动前清单行。
    // 任何一处不满足 ⇒ 这条"需要用户决定的项被静默按默认处理了",必须红。
    for (const char* key : kDispatchKeys) {
        const std::string keyPath = key;
        const bool present = packagedHas(packaged, keyPath);
        const RestoreDecision required = requiredRestoreDecision(keyPath, present, packaged, facts);
        const RestoreItemPlan* got = plan.find(keyPath);
        if (got == nullptr) {
            problem = "计划里缺这一项:" + keyPath;
            return false;
        }
        if (required.layer == RestoreLayer::UserRemap) {
            if (got->layer != RestoreLayer::UserRemap || !got->needsUserDecision
                || !isUserDecisionKey(keyPath)) {
                problem = keyPath + " 需要用户决定,却被按 '" + restoreLayerName(got->layer)
                    + "' 处理(静默按默认 = 禁止)";
                return false;
            }
            bool hasLine = false;
            for (const std::string& line : plan.checklistLines) {
                if (line.find(keyPath) != std::string::npos) {
                    hasLine = true;
                    break;
                }
            }
            if (!hasLine) {
                problem = keyPath + " 需要用户决定,但启动前清单里没有这一行";
                return false;
            }
        }
        if (got->layer == RestoreLayer::UserRemap && !got->needsUserDecision) {
            problem = keyPath + " 标成用户重映射却没置 needsUserDecision";
            return false;
        }
    }
    return true;
}

const RestoreItemPlan* RestorePlan::find(const std::string& keyPath) const
{
    for (const RestoreItemPlan& it : items) {
        if (it.keyPath == keyPath) {
            return &it;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------- 硬边界

ClassifiedSubject classifyRestoreSubject(const std::string& packageEntryPath)
{
    std::string p = packageEntryPath;
    std::replace(p.begin(), p.end(), '\\', '/');
    while (!p.empty() && p.front() == '/') {
        p.erase(p.begin());
    }
    if (p.empty()) {
        return { RestoreSubject::PayloadFile, "空路径:不分类" };
    }
    const std::string lower = lowerAscii(p);
    if (lower.rfind("libraries/", 0) == 0) {
        return { RestoreSubject::CoreGameFile,
                 "依赖库目录:可重新拉取,**不属于**自动补齐范围(§Σ.9/§B10.1)" };
    }
    if (lower.rfind("versions/", 0) == 0) {
        return { RestoreSubject::CoreGameFile,
                 "核心版本文件:可重新下载,**不属于**自动补齐范围(§Σ.9/§B10.1)" };
    }
    if (lower.find('/') == std::string::npos && lower.size() > 4
        && lower.compare(lower.size() - 4, 4, ".jar") == 0) {
        return { RestoreSubject::CoreGameFile,
                 "核心 jar 本体(包内根级 *.jar):**不属于**自动补齐范围(§Σ.9/§B10.1)" };
    }
    return { RestoreSubject::PayloadFile, "按包内清单落地同名文件的那一类" };
}

CoreFileBoundary coreFileBoundaryContract()
{
    // §Σ.9 的裁定:核心游戏文件走"响亮报告 + 交给既有安装/修复流程 + 用户显式触发"。
    // 这条契约的四个"必须"由判据逐条断言(改坏任何一条 ⇒ 判据红)。
    CoreFileBoundary b;
    b.inThreeLayers = false;
    b.loudReport = true;
    b.handOffToExistingInstallFlow = true;
    b.requiresExplicitUserTrigger = true;
    b.visibleAndCancellable = true;
    b.preConfirmList = true;
    return b;
}

std::string coreFileHandoffNotice(const std::vector<std::string>& missingCoreFiles)
{
    std::string s = "核心游戏文件(核心 jar 本体 / libraries/ / versions/)不在\"自动补齐\"范围内:"
                    "CCGSL **不会**自动下载或安装任何东西。";
    if (missingCoreFiles.empty()) {
        s += "本次包里没有发现这一类文件;若服务器起不来,请用「服务器安装/修复」流程补齐"
             "(该流程由你显式触发、过程中可取消,并会先给你一份预确认清单)。";
        return s;
    }
    s += "包里缺这些核心文件:";
    for (std::size_t i = 0; i < missingCoreFiles.size(); ++i) {
        s += (i == 0 ? " " : "、") + missingCoreFiles[i];
    }
    s += " ⇒ 请用 CCGSL 既有的「服务器安装/修复」流程补齐(**必须由你显式触发**:"
         "可见、可取消、有预确认清单)。";
    return s;
}

std::vector<std::string> coreGameFilesInManifestEntries(
    const std::vector<std::string>& packageEntryPaths)
{
    std::vector<std::string> out;
    for (const std::string& p : packageEntryPaths) {
        if (classifyRestoreSubject(p).subject == RestoreSubject::CoreGameFile) {
            out.push_back(p);
        }
    }
    return out;
}

} // namespace cloud
} // namespace ccgsl
