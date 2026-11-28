#pragma once

// 核心识别规则的**单一来源**(smell-check F-71 / F-84 / F-198 / F-199)。
//
// 背景:同一件事「这个核心名/文件名是哪一族、该配哪个加载器」曾经有四份实现,
// 且已经互相漂移(实测):
//   * core/CCGSLCoreProfile.cpp 的 coreProfileFor  —— 21 条早返回,产出开机分型;
//   * core/CCGSLCommon.cpp 的 canonicalCoreType    —— 28 条顺序敏感的子串匹配;
//   * 同文件的 modrinthLoaderFor / cfLoaderFor / isPluginFamily —— 又各列一遍名单;
//   * core/CCGSLMcpServer.cpp 的推荐链              —— 再列一遍(且与上面不一致:
//     推荐插件时认 pufferfish/leaves,给推荐理由时只认 paper/purpur/spigot/folia)。
// 后果:F-84「spongeforge 被 forge 分支吞掉,海绵那支是死代码」、
//       F-71「加一个核心要改 5 张表」、F-198/F-199「MCP 层重新编码一份」。
//
// 本文件把两件事分开成两张表,都只有一份:
//   1) coreNameRules():**名字 → (分型分支, family, 规范键)** 的有序表。
//      顺序 = 家族判定优先级(具体的在前,宽匹配在后),与改前的 coreProfileFor 逐条对齐;
//      每行的 typeRank 是 canonicalCoreType 的**另一套**优先级(改前两套顺序不同,
//      同名列里都保留下来,不再靠两处代码各写一遍)。
//   2) coreTypeRules():**规范键 → (加载器族, CurseForge 枚举, 插件族, MCP 推荐分组)**。
//      modrinthLoaderFor / cfLoaderFor / isPluginFamily / MCP 推荐链都只读这张表。
//
// 行为口径:本次是**纯收敛**,除 F-198 点名的"MCP 推荐理由漏了 pufferfish/leaves"
// 之外不改变任何输入的结果 —— 84 条真实核心名 + 14 个 server_type 的改前结果
// 已由 Python 复刻(core/../b2_old_*.py)算出,并在 `--dev-coreprofile` 里逐条断言。
// 后续 Leaf 的插件分型增量由同一自测的显式差异清单单独声明。
//
// 依赖:pch.h 的 <string>/<vector>/<cstring> 与 core/CCGSLCommon.h 的 toLower/trim。

namespace ccgsl {

// 一条名字规则分到哪个"分型分支"。分支决定 edition/runtime/role/flavor/
// needsEula/passNoGui/stopCommand(coreProfileFor 依此填 CoreProfile)。
enum class CoreNameCategory {
    Steam,          // Steam 游戏服务端(走 egg,不在这里按名字判)
    BedrockNative,  // 基岩版官方 BDS(原生可执行)
    BedrockPhp,     // 基岩版 PocketMine(PHP)
    BedrockJava,    // 基岩版 Nukkit 系(Java)
    Proxy,          // 代理端(不承载世界)
    Hybrid,         // 混合端(Bukkit + 模组加载器)
    Modded,         // 模组端
    Plugin,         // 插件端(含 Paper 系各分支)
    Vanilla,        // 原版
};

struct CoreNameRule {
    const char* needle;      // 小写子串
    bool exact;              // true = 必须整体相等(上面的 needle 是完整名字)
    CoreNameCategory category;
    // 家族键(CoreProfile.family)。与改前的 coreProfileFor 逐条一致,包括
    // 那些"看起来该更具体"的情况:travetine/waterdog → "proxy",
    // pufferfish/folia/leaves/canvas → "plugin"。
    const char* family;
    // canonicalCoreType 的规范键;nullptr = 该分支没有独立规范键(改前也返回空)。
    const char* typeKey;
    // canonicalCoreType 的匹配优先级(小者先)。0 = 不参与。
    // 注意这是**另一套**顺序:改前 canonicalCoreType 把 purpur(1) 排在
    // paper(24) 前面,而 coreProfileFor 的 family 是 paper 优先 —— 两套都保留,
    // 所以同一张表能同时给出"改前两个函数的原样结果"。
    int typeRank;
};

inline const std::vector<CoreNameRule>& coreNameRules()
{
    static const std::vector<CoreNameRule> kRules = {
        // ---- 基岩版:官方 BDS ----
        { "bedrock_server", false, CoreNameCategory::BedrockNative, "bedrock", "bedrock", 21 },
        { "bedrock-server", false, CoreNameCategory::BedrockNative, "bedrock", "bedrock", 22 },
        { "bedrock",        true,  CoreNameCategory::BedrockNative, "bedrock", nullptr,    0 },
        { "bds_server",     false, CoreNameCategory::BedrockNative, "bedrock", nullptr,    0 },
        { "基岩",            false, CoreNameCategory::BedrockNative, "bedrock", nullptr,    0 },
        // ---- 基岩版:PocketMine(PHP)----
        { "pocketmine", false, CoreNameCategory::BedrockPhp, "pocketmine", "pocketmine", 16 },
        { "pmmp",       false, CoreNameCategory::BedrockPhp, "pocketmine", "pocketmine", 17 },
        // ---- 基岩版:Nukkit 系(Java)----
        { "powernukkit", false, CoreNameCategory::BedrockJava, "nukkit", "nukkit", 18 },
        { "nukkit",      false, CoreNameCategory::BedrockJava, "nukkit", "nukkit", 19 },
        { "cloudburst",  false, CoreNameCategory::BedrockJava, "nukkit", "nukkit", 20 },
        { "pnx",         true,  CoreNameCategory::BedrockJava, "nukkit", nullptr,   0 },
        // ---- 代理端 ----
        { "velocity",   false, CoreNameCategory::Proxy, "velocity",   "velocity",   15 },
        { "waterfall",  false, CoreNameCategory::Proxy, "waterfall",  "waterfall",  12 },
        { "bungeecord", false, CoreNameCategory::Proxy, "bungeecord", "bungeecord", 14 },
        { "bungee",     false, CoreNameCategory::Proxy, "bungeecord", nullptr,       0 },
        { "waterdog",   false, CoreNameCategory::Proxy, "proxy",      "waterdog",   13 },
        { "travertine", false, CoreNameCategory::Proxy, "proxy",      "waterfall",  23 },
        // ---- 混合端 ----
        { "mohist",    false, CoreNameCategory::Hybrid, "mohist",    "mohist",    5 },
        { "arclight",  false, CoreNameCategory::Hybrid, "arclight",  "arclight",  6 },
        { "catserver", false, CoreNameCategory::Hybrid, "catserver", "catserver", 7 },
        { "banner",    false, CoreNameCategory::Hybrid, "hybrid",    "banner",    8 },
        { "magma",     false, CoreNameCategory::Hybrid, "hybrid",    nullptr,     0 },
        { "kether",    false, CoreNameCategory::Hybrid, "hybrid",    nullptr,     0 },
        // ---- 模组端(neoforge 必须排在 forge 前:名字里含 forge)----
        { "neoforge", false, CoreNameCategory::Modded, "neoforge", "neoforge", 11 },
        { "forge",    false, CoreNameCategory::Modded, "forge",    "forge",    26 },
        { "fabric",   false, CoreNameCategory::Modded, "fabric",   "fabric",   27 },
        { "quilt",    false, CoreNameCategory::Modded, "quilt",    "quilt",    28 },
        // ---- Sponge ----
        // 注意顺序:改前 "spongeforge" 先被上面的 forge 收走(所以海绵那支对它是
        // 死代码),这里保持同一结果 —— 不再保留那条永不可达的规则。
        { "spongeneo", false, CoreNameCategory::Hybrid, "spongeneo",     "sponge", 9 },
        { "sponge",    false, CoreNameCategory::Plugin, "spongevanilla", "sponge", 9 },
        // ---- 插件端(Paper 系;family 优先级 paper > purpur > spigot > plugin)----
        { "paper",      false, CoreNameCategory::Plugin, "paper",  "paper",     24 },
        { "purpur",     false, CoreNameCategory::Plugin, "purpur", "purpur",     1 },
        { "spigot",     false, CoreNameCategory::Plugin, "spigot", "spigot",    25 },
        { "pufferfish", false, CoreNameCategory::Plugin, "plugin", "pufferfish", 2 },
        { "leaves",     false, CoreNameCategory::Plugin, "plugin", "leaves",     3 },
        // Leaf is a separate mirror product; keep its identity for exact cloud
        // restore while using the Paper plugin platform. Match a whole token.
        { "leaf",        true, CoreNameCategory::Plugin, "plugin", "leaf",      29 },
        { "folia",      false, CoreNameCategory::Plugin, "plugin", "folia",      4 },
        { "canvas",     false, CoreNameCategory::Plugin, "plugin", "canvas",    10 },
        // F-71 ④:bukkit(及其子串,如 craftbukkit)补上规范键 —— 它与 Spigot 同族。
        // family 仍是 "plugin"(改前口径,coreProfileFor 结果不变);变的是
        // canonicalCoreType("craftbukkit") 由空变 "spigot",进而 Modrinth loader
        // 由"不限"变 "spigot"、plugins/ 判定与 MCP 推荐分组跟着走 —— 这是**有意的**
        { "bukkit",     false, CoreNameCategory::Plugin, "plugin", "spigot",     25 },
        { "tuinity",    false, CoreNameCategory::Plugin, "plugin", nullptr,      0 },
        { "airplane",   false, CoreNameCategory::Plugin, "plugin", nullptr,      0 },
        { "akarin",     false, CoreNameCategory::Plugin, "plugin", nullptr,      0 },
        { "mirai",      false, CoreNameCategory::Plugin, "plugin", nullptr,      0 },
        { "patina",     false, CoreNameCategory::Plugin, "plugin", nullptr,      0 },
        { "gale",       false, CoreNameCategory::Plugin, "plugin", nullptr,      0 },
        // ---- 原版 ----
        { "vanilla",    false, CoreNameCategory::Vanilla, "vanilla", nullptr, 0 },
        { "原版",        false, CoreNameCategory::Vanilla, "vanilla", nullptr, 0 },
        { "官方服务端",   false, CoreNameCategory::Vanilla, "vanilla", nullptr, 0 },
        { "mojang",     false, CoreNameCategory::Vanilla, "vanilla", nullptr, 0 },
    };
    return kRules;
}

inline bool coreNameRuleMatches(const CoreNameRule& rule, const std::string& lowerName)
{
    if (rule.exact) {
        return lowerName == rule.needle;
    }
    return lowerName.find(rule.needle) != std::string::npos;
}

// 名字(小写、已 trim)→ 第一条命中的规则(nullptr = 未识别)。
inline const CoreNameRule* matchCoreNameRule(const std::string& lowerName)
{
    if (lowerName.empty()) {
        return nullptr;
    }
    for (const CoreNameRule& rule : coreNameRules()) {
        if (coreNameRuleMatches(rule, lowerName)) {
            return &rule;
        }
    }
    return nullptr;
}

// ---- 规范键 → 派生结论(加载器族 / CF 枚举 / 插件族 / MCP 推荐分组)----

struct CoreTypeRule {
    const char* typeKey;
    // Modrinth loader 名(空 = 不限加载器)。
    const char* modrinthLoader;
    // CurseForge modLoaderType:1=Forge 4=Fabric 5=Quilt 6=NeoForge 0=any。
    int cfLoader;
    // 是否用 plugins/ 目录(含代理端:它们也走插件目录),= 改前的 isPluginFamily。
    bool pluginFamily;
    // 是否是"插件平台服务端"(不含代理端)。MCP 推荐理由按它给通用插件服理由。
    bool pluginServer;
    // MCP 附加包推荐分组:paper / folia / forge / fabric / proxy;nullptr = 无推荐。
    const char* recommendGroup;
    // 核心 Logo 键 = assets/CoreLogos/<logoKey>.png 的文件名字干(F-71 ④)。
    // **不再是第二张清单**:coreLogoKeys() 由本表派生(core/CCGSLCoreCatalog.cpp)。
    // nullptr = 该族没有图标(如 bukkit —— 仓库里没有 bukkit.png,不造图标)。
    const char* logoKey;
    // Logo 键的匹配优先级(小者先,>0 才参与);与改前手写清单**逐位相同**,
    // 新增的键一律排在旧键之后(append ⇒ 不可能抢走旧键的命中)。
    int logoRank;
};

inline const std::vector<CoreTypeRule>& coreTypeRules()
{
    static const std::vector<CoreTypeRule> kRules = {
        { "purpur",     "paper",      0,  true,  true,  "paper",    "purpur",     2  },
        { "pufferfish", "paper",      0,  true,  true,  "paper",    "pufferfish", 3  },
        { "leaves",     "paper",      0,  true,  true,  "paper",    "leaves",     6  },
        { "leaf",       "paper",      0,  true,  true,  "paper",    nullptr,      0  },
        { "paper",      "paper",      0,  true,  true,  "paper",    "paper",      1  },
        { "spigot",     "spigot",     0,  true,  true,  "paper",    "spigot",     4  },
        { "folia",      "folia",      0,  true,  true,  "folia",    "folia",      5  },
        { "canvas",     "folia",      0,  true,  true,  nullptr,    "canvas",     7  },
        { "velocity",   "velocity",   0,  true,  false, "proxy",    "velocity",   19 },
        { "waterfall",  "waterfall",  0,  true,  false, "proxy",    "waterfall",  18 },
        { "bungeecord", "bungeecord", 0,  true,  false, "proxy",    "bungeecord", 20 },
        { "waterdog",   "bungeecord", 0,  true,  false, nullptr,    "waterdog",   24 },
        { "mohist",     "forge",      1,  false, false, nullptr,    "mohist",     12 },
        { "arclight",   "forge",      1,  false, false, nullptr,    "arclight",   13 },
        { "catserver",  "forge",      1,  false, false, nullptr,    "catserver",  17 },
        { "banner",     "forge",      1,  false, false, nullptr,    "banner",     16 },
        { "forge",      "forge",      1,  false, false, "forge",    "forge",      8  },
        { "neoforge",   "neoforge",   6,  false, false, "forge",    "neoforge",   9  },
        { "fabric",     "fabric",     4,  false, false, "fabric",   "fabric",     10 },
        { "quilt",      "quilt",      5,  false, false, "fabric",   "quilt",      11 },
        { "sponge",     nullptr,      0,  false, false, nullptr,    "sponge",     14 },
        { "bedrock",    nullptr,      0,  false, false, nullptr,    "bedrock",    21 },
        { "pocketmine", nullptr,      0,  false, false, nullptr,    "pocketmine", 22 },
        { "nukkit",     nullptr,      0,  false, false, nullptr,    "nukkit",     23 },
        // 只为承载 logo 键:vanilla 在名字表里没有规范键(canonicalCoreType("vanilla")
        // 仍返回空),所以这行的派生值**全是中性值** —— 加它不改变任何 canonical 结果,
        // 只是让"logo 键"这一列有落点(改前它是 coreLogoKeys() 里的孤儿键)。
        { "vanilla",    nullptr,      0,  false, false, nullptr,    "vanilla",    15 },
    };
    return kRules;
}

inline const CoreTypeRule* coreTypeRuleFor(const std::string& typeKey)
{
    const std::string t = toLower(trim(typeKey));
    if (t.empty()) {
        return nullptr;
    }
    for (const CoreTypeRule& rule : coreTypeRules()) {
        if (t == rule.typeKey) {
            return &rule;
        }
    }
    return nullptr;
}

// 名字 → 规范键(改前 core/CCGSLCommon.cpp 的 canonicalCoreType,结果逐条一致)。
inline std::string coreCanonicalType(const std::string& nameOrType)
{
    const std::string f = toLower(trim(nameOrType));
    if (f.empty()) {
        return std::string();
    }
    const CoreNameRule* best = nullptr;
    for (const CoreNameRule& rule : coreNameRules()) {
        if (rule.typeKey == nullptr || rule.typeRank <= 0) {
            continue;
        }
        if (!coreNameRuleMatches(rule, f)) {
            continue;
        }
        if (best == nullptr || rule.typeRank < best->typeRank) {
            best = &rule;
        }
    }
    return best == nullptr ? std::string() : std::string(best->typeKey);
}

// 规范键 → Modrinth loader 名(空 = 不限)。
inline std::string coreModrinthLoader(const std::string& canonicalType)
{
    const CoreTypeRule* rule = coreTypeRuleFor(canonicalType);
    return (rule == nullptr || rule->modrinthLoader == nullptr) ? std::string()
                                                               : std::string(rule->modrinthLoader);
}

// 规范键 → CurseForge modLoaderType。
inline int coreCfLoader(const std::string& canonicalType)
{
    const CoreTypeRule* rule = coreTypeRuleFor(canonicalType);
    return rule == nullptr ? 0 : rule->cfLoader;
}

// 规范键 → 是否插件目录(plugins/)。
inline bool coreIsPluginFamily(const std::string& canonicalType)
{
    const CoreTypeRule* rule = coreTypeRuleFor(canonicalType);
    return rule != nullptr && rule->pluginFamily;
}

// 规范键 → 是否"插件平台服务端"(paper/purpur/pufferfish/leaves/spigot/folia/canvas)。
inline bool coreIsPluginServer(const std::string& canonicalType)
{
    const CoreTypeRule* rule = coreTypeRuleFor(canonicalType);
    return rule != nullptr && rule->pluginServer;
}

// 规范键 → MCP 附加包推荐分组(nullptr 语义由 coreRecommendGroup 表达为字符串)。
inline std::string coreRecommendGroup(const std::string& canonicalType)
{
    const CoreTypeRule* rule = coreTypeRuleFor(canonicalType);
    return (rule == nullptr || rule->recommendGroup == nullptr) ? std::string()
                                                               : std::string(rule->recommendGroup);
}

} // namespace ccgsl
