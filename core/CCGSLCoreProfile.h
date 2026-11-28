/*
 * CCGSL - CoreCreateGameServerLauncher
 * 核心分型:核心列表里混着 Java 版、基岩版(及其实现)、代理端与混合端,
 * 它们的"开服逻辑"并不相同 —— 用一个统一的 profile 描述,启动/就绪/停服
 * 都按它分支,避免把基岩版当 Java 端、把代理端当普通服务端。
 *
 * 依据(实测拉取各镜像 API):
 *   FastMirror  /api/v3              tag: vanilla / pure / mod / proxy / **bedrock**
 *      bedrock = Nukkit(Java 实现的基岩版)、PocketMine(PHP 实现的基岩版)
 *   Polars      /api/query/.../core  官方服务端 / CraftBukkit / Spigot / Paper / …
 *   创云 coreyun(mcjars 风格)、MCSL-Sync:同样的 Java 端家族 + 基岩版
 *   应用内另有独立的 BDS 页面(Mojang 原生 bedrock_server.exe)
 */
#pragma once

#include <string>
#include <vector>

namespace ccgsl {

// 版本分支:Java 版 / 基岩版。
enum class CoreEdition { Java, Bedrock };
// 运行期依赖:Java 虚拟机 / 原生可执行程序(BDS) / PHP(PocketMine 自带解释器)。
enum class CoreRuntime { Java, Native, Php };
// 用途:正式服务端 / 代理端(转发,不承载世界)。
enum class CoreRole { Server, Proxy };
// 家族细分(用于界面标签与插件/模组识别)。
enum class CoreFlavor {
    Vanilla,        // 原版
    Plugin,         // 插件端(Paper/Spigot/Purpur/…)
    Modded,         // 模组端(Forge/NeoForge/Fabric/Quilt)
    Hybrid,         // 混合端(Bukkit + Forge/Fabric:Mohist/Arclight/CatServer)
    ProxyServer,    // 代理端(Velocity/BungeeCord/Waterfall)
    BedrockNative,  // 基岩版官方 BDS(bedrock_server.exe)
    BedrockJava,    // 基岩版,Nukkit 系(跑在 Java 上)
    BedrockPhp,     // 基岩版,PocketMine 系(PHP)
    Steam,          // Steam 游戏服务端(走 egg)
    Unknown,        // 未识别:按普通 Java 服务端处理(保持既有行为)
};

struct CoreProfile {
    CoreEdition edition = CoreEdition::Java;
    CoreRuntime runtime = CoreRuntime::Java;
    CoreRole role = CoreRole::Server;
    CoreFlavor flavor = CoreFlavor::Unknown;
    // 是否需要 eula.txt 门禁:只有 Java 版**服务端**需要;代理端与基岩版都没有
    // 这个文件,按服务端门禁处理会把 Velocity/BungeeCord 直接挡在启动之外。
    bool needsEula = true;
    // 是否接受 `nogui` 参数:Java 服务端接受;代理端与 Nukkit 不接受。
    bool passNoGui = true;
    // 默认关闭命令:Java/基岩版 = stop,BungeeCord = end,Velocity = shutdown。
    std::string stopCommand = "stop";
    // 规范家族键(paper/forge/velocity/nukkit/pocketmine/bedrock/…)。
    std::string family;
    // 面向用户的中文标签。
    std::string label;
};

// 依核心名/文件名 + server_type 判定分型。识别失败返回 Java 服务端默认值
// (与改造前的行为一致,不会让既有服务器启动不了)。
CoreProfile coreProfileFor(const std::string& nameOrType,
                           const std::string& serverType = std::string());

// 核心列表卡片用的分类标签:优先按镜像给的 tag(FastMirror 的
// vanilla/pure/mod/proxy/bedrock),tag 缺失时按名字判定。
std::string coreFamilyLabel(const std::string& coreName,
                            const std::string& mirrorTag = std::string());

// PocketMine 系(PHP)的启动命令行。按优先级查找随包自带的解释器:
//   bin\php\php.exe / bin\php7\php.exe / php\php.exe(Windows 包自带)
// 返回空 = 本机无法启动,errorOut 给出可操作的原因(例如镜像给的是 Linux 版 PHP)。
// coreFileName 为 .phar 时作为脚本参数传给解释器。
std::vector<std::wstring> buildPocketMineCommand(const std::string& serverDir,
                                                 const std::string& coreFileName,
                                                 std::string* errorOut);

// 家族键 → 中文标签(供 coreFamilyLabel 与界面共用)。
std::string coreFlavorLabel(CoreFlavor flavor, CoreEdition edition);

} // namespace ccgsl
