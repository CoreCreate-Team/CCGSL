#include "pch.h"

#include "CCGSLCoreCatalog.h"
#include "CCGSLTextUtils.h"   // toLower/trim
#include "CCGSLEncoding.h"     // fsPath/fsFileNameUtf8
#include "CCGSLFileUtils.h"    // fileExists
#include "CCGSLZipUtils.h"     // readZipEntry
#include "CCGSLCoreRules.h"   // coreCanonicalType/coreModrinthLoader/... (规则表本体)

#include <algorithm>
#include <cctype>
#include <regex>
#include <string>

namespace ccgsl {
std::string detectCoreTypeByName(const std::string& coreFileName)
{
    return canonicalCoreType(coreFileName);
}

// 核心/加载器类型 → 规范键(单一实现:规则表在 core/CCGSLCoreRules.h,
// 与 coreProfileFor 共用同一张表 —— 改前两处的规则顺序不同且已经漂移)。
std::string canonicalCoreType(const std::string& nameOrType)
{
    return coreCanonicalType(nameOrType);
}

// (A27 曾在这里加过一份 isForgeFamily:Forge 家族名单的第二份抄本。现在
//  Forge 家族是 core/CCGSLCoreRules.h 表里的一列(modrinthLoader=="forge"),
//  这份 helper 随之删除 —— 名单只留一份。)

// 规范类型 → Modrinth loader 名(空 = 不限加载器;表见 CCGSLCoreRules.h)。
std::string modrinthLoaderFor(const std::string& canonicalType)
{
    return coreModrinthLoader(canonicalType);
}

// 规范类型 → CurseForge modLoaderType:1=Forge 4=Fabric 5=Quilt 6=NeoForge 0=any。
int cfLoaderFor(const std::string& canonicalType)
{
    return coreCfLoader(canonicalType);
}

// 规范类型 → 插件平台(true:plugins/,false:mods/;含代理端)。
bool isPluginFamily(const std::string& canonicalType)
{
    return coreIsPluginFamily(canonicalType);
}

// 规范类型 → 是否插件平台**服务端**(不含代理端;MCP 推荐理由按它判定)。
bool isPluginServerCore(const std::string& canonicalType)
{
    return coreIsPluginServer(canonicalType);
}

// 规范类型 → MCP 附加包推荐分组(paper/folia/forge/fabric/proxy;空 = 无推荐)。
std::string coreRecommendGroupOf(const std::string& canonicalType)
{
    return coreRecommendGroup(canonicalType);
}

// 已下载核心条目字段兜底解析(单一实现):type/mc/build 为空时按文件名兜底。
void resolveCoreFieldsFromName(const std::string& fileName,
                               std::string& type, std::string& mc, std::string& build)
{
    if (type.empty()) {
        type = detectCoreTypeByName(fileName);
    }
    if (mc.empty()) {
        mc = parseCoreMcVersion(fileName);
    }
    if (build.empty()) {
        build = parseCoreBuild(fileName, mc);
    }
}

// Mod 平台源索引 ↔ 源名(单一实现):0=modrinth 1=curseforge 2=hangar。
std::string modSourceName(int index)
{
    if (index == 1) {
        return kModSourceCurseforge;
    }
    if (index == 2) {
        return kModSourceHangar;
    }
    return kModSourceModrinth;
}

int modSourceIndex(const std::string& source)
{
    const std::string t = toLower(trim(source));
    if (t == kModSourceCurseforge) {
        return 1;
    }
    if (t == kModSourceHangar) {
        return 2;
    }
    return 0;
}

std::string detectCoreTypeFromJar(const std::string& corePath)
{
    if (!fileExists(corePath)) {
        return std::string();
    }
    try {
        // 加载器/插件元数据文件(读不到返回空串)。
        const std::string mf = toLower(readZipEntry(corePath, "META-INF/MANIFEST.MF"));
        if (mf.find("paperclip") != std::string::npos
            || mf.find("io.papermc") != std::string::npos) {
            return "paper";
        }
        if (mf.find("craftbukkit") != std::string::npos
            || mf.find("org.bukkit") != std::string::npos) {
            return "spigot";
        }
        if (mf.find("net.neoforged") != std::string::npos) {
            return "neoforge";
        }
        if (mf.find("net.minecraftforge") != std::string::npos
            || mf.find("cpw.mods.bootstraplauncher") != std::string::npos) {
            return "forge";
        }
        if (mf.find("net.fabricmc") != std::string::npos) {
            return "fabric";
        }
        if (!readZipEntry(corePath, "paper-plugin.yml").empty()) {
            return "paper";
        }
        if (!readZipEntry(corePath, "fabric.mod.json").empty()) {
            return "fabric";
        }
        if (!readZipEntry(corePath, "META-INF/neoforge.mods.toml").empty()) {
            return "neoforge";
        }
        if (!readZipEntry(corePath, "META-INF/mods.toml").empty()) {
            return "forge";
        }
        if (!readZipEntry(corePath, "bungee.yml").empty()) {
            return "bungeecord";
        }
        if (!readZipEntry(corePath, "plugin.yml").empty()) {
            // 有 plugin.yml 但无 bukkit 类标记者按 spigot 家族处理。
            return "spigot";
        }
    } catch (...) {
    }
    return std::string();
}

std::string detectCoreType(const std::string& corePath)
{
    // corePath 是 UTF-8。取文件名必须走 UTF-8(utf8ToWide → 宽 path → wideToUtf8):
    // std::filesystem::path::string()/generic_string() 是 ANSI(CP_ACP)转换,
    // 路径或文件名里出现 emoji、U+2xxx 符号、CJK 扩展 B 等非 GBK 字符时
    // WideCharToMultiByte 失败并抛 ERROR_NO_UNICODE_TRANSLATION(1113),
    // "No mapping for the Unicode character exists in the target multi-byte code page."。
    // 该异常会打断整条识别链,UI 只看到"检测失败"后等不到结果。
    const std::string coreName = fsFileNameUtf8(fsPath(corePath));
    std::string t = detectCoreTypeByName(coreName);
    if (!t.empty()) {
        return t;
    }
    return detectCoreTypeFromJar(corePath);
}

// 核心 Logo 键清单(单一实现):按匹配优先级排序(插件/混合/模组/代理)。
//
// F-71 ④:这张清单**不再是第二张手写表** —— 它由 core/CCGSLCoreRules.h 的
// coreTypeRules() 按 logoRank 派生(规则表才是唯一来源)。两条口径:
//   * 顺序 = logoRank 升序,与改前手写清单**逐位相同**(rank 1..20);
//   * 新补的 4 个键(bedrock/pocketmine/nukkit/waterdog)rank 21..24 ——
//     **一律排在旧键之后**:matchCoreLogoKey 是"首个命中即返回",append 保证
//     新键不可能抢走旧键原来的命中(变化只有"改前命中不到、现在命中到")。
const std::vector<std::string>& coreLogoKeys()
{
    static const std::vector<std::string> keys = [] {
        std::vector<std::pair<int, std::string>> ranked;
        for (const CoreTypeRule& rule : coreTypeRules()) {
            if (rule.logoKey != nullptr && rule.logoRank > 0) {
                ranked.emplace_back(rule.logoRank, rule.logoKey);
            }
        }
        std::sort(ranked.begin(), ranked.end(),
                  [](const std::pair<int, std::string>& a,
                     const std::pair<int, std::string>& b) { return a.first < b.first; });
        std::vector<std::string> out;
        out.reserve(ranked.size());
        for (const auto& kv : ranked) {
            out.push_back(kv.second);
        }
        return out;
    }();
    return keys;
}

// 核心文件名/类型 → Logo 键:serverType 精确命中或文件名字干前缀命中。
std::string matchCoreLogoKey(const std::string& coreFileName,
                             const std::string& serverType)
{
    const std::string stem = toLower(coreFileName);
    const std::string typeKey = toLower(serverType);
    for (const auto& key : coreLogoKeys()) {
        if ((!typeKey.empty() && key == typeKey) || stem.rfind(key, 0) == 0) {
            return key;
        }
    }
    return std::string();
}

std::string parseCoreMcVersion(const std::string& fileName)
{
    static const std::regex reVer(R"(\d{1,2}\.\d{1,2}(?:\.\d{1,2})?)");
    std::smatch m;
    return std::regex_search(fileName, m, reVer) ? m[0].str() : std::string();
}

std::string parseCoreBuild(const std::string& fileName, const std::string& mcVersion)
{
    if (mcVersion.empty()) {
        return std::string();
    }
    std::string stem = fileName;
    const size_t dot = stem.find_last_of('.');
    if (dot != std::string::npos) {
        stem = stem.substr(0, dot);
    }
    const size_t pos = stem.find(mcVersion);
    if (pos == std::string::npos) {
        return std::string();
    }
    std::string rest = stem.substr(pos + mcVersion.size());
    while (!rest.empty() && (rest.front() == '-' || rest.front() == '_')) {
        rest.erase(rest.begin());
    }
    if (!rest.empty()) {
        const bool digits = std::all_of(rest.begin(), rest.end(),
                                        [](unsigned char c) { return std::isdigit(c); });
        if (digits) {
            rest = "#" + rest;
        }
    }
    return rest;
}

} // namespace ccgsl
