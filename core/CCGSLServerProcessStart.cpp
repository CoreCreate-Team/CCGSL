#include "pch.h"
#include "CCGSLServerProcess.h"

#include "CCGSLCommon.h"
#include "CCGSLCloudProvision.h"
#include "CCGSLCoreProfile.h"
#include "CCGSLConfigManager.h"
#include "CCGSLConPty.h"
#include "CCGSLFileUtils.h"
#include "CCGSLFabricInstaller.h"
#include "CCGSLForgeInstaller.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLJavaLaunchEntry.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLRconClient.h"
#include "CCGSLResourceMonitor.h"
#include "CCGSLServerErrorHandler.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerManagerUtils.h"
#include "CCGSLSteamEgg.h"
#include "CCGSLTmodLaunchPolicy.h"
#include "CCGSLCryofallLaunchPolicy.h"
#include "CCGSLCryofallRuntime.h"

#include <ctime>
#include <filesystem>

namespace ccgsl {

#include "CCGSLServerProcessDetail.h"

std::string CCGSLServerProcess::startServer(const std::string& name)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (m_servers.count(name)) {
        return "服务器已在运行";
    }
    if (ccgsl::cloud::cloudProvisionInProgress(name)) {
        return "正在准备这台服务器的环境，请稍后再启动";
    }
    const auto entityToken = CCGSLServerManager::instance().serverInstanceToken(name);
    if (!entityToken) return "服务器正忙或已失效，请稍后重试。";
    const json cfgJson = CCGSLServerManager::instance().readServerConfig(name);
    if (!cfgJson.is_object() || jget(cfgJson, "name", std::string()).empty()) {
        return "服务器配置不存在";
    }
    const ServerConfig cfg = ServerConfig::fromJson(cfgJson);
    if (cfg.name.empty()) {
        return "服务器配置不存在";
    }

    if (cfg.serverType == "steam") {
        return startSteam(name, cfgJson, entityToken);
    }

    // EXE/BAT 统一开服:核心为可执行程序(.exe/.bat/.cmd)时直接经
    // ConPTY 启动,输出重定向到内置快捷终端,不弹独立终端窗口。
    const std::string lowCore = toLower(cfg.coreFileName);
    if (endsWith(lowCore, ".exe") || endsWith(lowCore, ".bat") || endsWith(lowCore, ".cmd")) {
        const std::string ext = endsWith(lowCore, ".bat") || endsWith(lowCore, ".cmd")
            ? "bat" : "exe";
        return startGenericProgram(name, cfgJson, ext, entityToken);
    }

    // 核心与 eula 一律按服务器实际目录解析:外部控制器模式(导入/自定义
    // bat 不复制文件)的目录在用户原位置,不在 Servers/<name> 下。
    const std::string srvDir = ccgsl::wideToUtf8(std::filesystem::path(
        ccgsl::utf8ToWide(ccgsl::CCGSLServerManager::instance().serverDir(name))).lexically_normal().wstring());
    const std::string corePath = srvDir + "/" + cfg.coreFileName;
    if (!fileExists(corePath)) {
        return "服务器核心文件不存在";
    }
    const std::string cwd = srvDir;

    // 核心分型:核心列表里混着 Java 版、基岩版(Nukkit 系 / PocketMine)与代理端,
    // 它们的启动条件并不相同 —— 是否需要 eula.txt、是否需要 Java、能不能吃
    // nogui、默认关闭命令都要按分型走(一刀切的话代理端会被 EULA 门禁直接
    // 拒绝,PocketMine 会被当作 java -jar 启动)。
    const ccgsl::CoreProfile profile =
        ccgsl::coreProfileFor(cfg.coreFileName, cfg.serverType);
    CCGSL_LOG_INFO("服务端分型: " + profile.family + " (" + profile.label + ")"
                   + (profile.needsEula ? " 需EULA" : " 不需EULA"));

    // Command line:
    // Argument-file installations provide their own main class. Standalone
    // JARs (including Forge-derived bootstraps) still need -jar <core>.
    const bool forgeLike = profile.family == "forge" || profile.family == "neoforge"
        || cfg.serverType == "forge" || cfg.serverType == "neoforge";
    const bool fabricLike = profile.family == "fabric" || cfg.serverType == "fabric";
    // Guard 1: 自动安装正在进行时禁止启动(否则安装器会被当作核心启动)。
    if (CCGSLForgeInstaller::instance().isRunning()) {
        return "Forge/NeoForge 自动安装仍在进行中，请等待安装完成后再启动。";
    }
    // Guard 2: a Forge INSTALLER jar left as the core (auto-install failed or
    // is still running) would open the installer GUI instead of booting the
    // server. Detect by CONTENT (install_profile.json inside the jar) — the
    // file name alone is not reliable. (Fabric 安装器核心走 fabric 分支,
    // 不含 install_profile.json,不会被误判。)
    {
        const json forgeInfo = CCGSLForgeInstaller::instance().inspectInstaller(corePath);
        if (forgeInfo.is_object()
            && (jget(forgeInfo, "isForge", false) || jget(forgeInfo, "isNeoForge", false))) {
            return "该核心是 Forge/NeoForge 安装器，自动安装未完成或失败。\n"
                   "请删除服务器后重新导入安装器核心，并等待「Forge 自动安装」完成。";
        }
    }
    std::vector<std::wstring> command;
    if (profile.runtime == ccgsl::CoreRuntime::Php) {
        // PocketMine 是 PHP 程序:必须用它自带的解释器(PocketMine 的 Windows 包
        // 里是 bin\php\php.exe)或包里的 start.cmd,不能按 java -jar 启动。
        std::string phpErr;
        command = buildPocketMineCommand(srvDir, cfg.coreFileName, &phpErr);
        if (command.empty()) {
            return phpErr;
        }
        CCGSL_LOG_INFO("PocketMine 启动方式: " + profile.family);
    } else {
        if (!fileExists(cfg.javaPath)) {
            return "Java 不存在";
        }
        // EULA 门禁只对 Java 版**服务端**有意义:代理端(Velocity/BungeeCord/
        // Waterfall)与基岩版核心都没有 eula.txt。
        if (profile.needsEula
            && toLower(readFile(srvDir + "/eula.txt")).find("eula=true") == std::string::npos) {
            return "请先同意 Minecraft EULA（eula.txt 不存在或为 eula=false）";
        }
        command.push_back(utf8ToWide(cfg.javaPath));
        // Forge/NeoForge 安装器生成的 win_args 可能包含实验性 JVM 参数
        // (如 UseCompactObjectHeaders),须先解锁,否则 JVM 直接启动失败。
        if (forgeLike) {
            command.push_back(L"-XX:+UnlockExperimentalVMOptions");
        }
        // -Xms/-Xmx 的形状与概览页导出的启动脚本同源(F-574)。
        const ccgsl::MemorySpec memSpec{cfg.minMemory, cfg.maxMemory, cfg.memoryUnit};
        command.push_back(utf8ToWide(memSpec.xms()));
        command.push_back(utf8ToWide(memSpec.xmx()));
        for (const auto& arg : cfg.jvmArgs) {
            command.push_back(utf8ToWide(arg));
        }
        if (fabricLike) {
            // Fabric 服务端经安装器 jar 内的 ServerLauncher 启动:
            //   java -Xms.. -Xmx.. -jar fabric-installer.jar server nogui
            // Mirror bootstrap jars embed install.properties and need the
            // 'server' subcommand. A generated FabricServerLauncher does not.
            for (const auto& arg : cloud::cloudFabricLaunchArguments(
                     cfg.coreFileName, isPossibleFabricInstaller(corePath))) {
                command.push_back(utf8ToWide(arg));
            }
        } else {
            for (const auto& arg : javaCoreEntryArguments(
                     forgeLike, cfg.jvmArgs, cfg.coreFileName, profile.passNoGui)) {
                command.push_back(utf8ToWide(arg));
            }
        }
    }

    RunningServer rs;
    rs.entityToken = entityToken;
    rs.name = name;
    rs.outputEncoding = cfg.outputDecoding.empty() ? "utf-8" : cfg.outputDecoding;
    rs.errorHandler = std::make_unique<CCGSLServerErrorHandler>();
    // 「关闭命令」快照(服务器设置页可改)。未配置时按分型给默认值:
    // Velocity = shutdown、BungeeCord/Waterfall = end、其余 = stop ——
    // 代理端发 stop 是无效命令,会一直等到宽限期结束被强杀。
    rs.stopCommand = trim(jget(jget(cfgJson, "extra_data", json::object()),
                               serverManagerDetail::kStopCommandKey, std::string()));
    if (rs.stopCommand.empty()) {
        rs.stopCommand = profile.stopCommand;
    }

    std::string err;
    auto conpty = startConpty(command, cwd, err);
    if (!conpty) {
        return "启动失败：" + err;
    }
    rs.conpty = std::move(conpty);
    m_servers.emplace(name, std::move(rs));
    stampFirstStart(name, cfgJson);
    // 资源监控挂载:进程生命周期内持续采样(详情页/监控页共享中心历史)。
    if (const auto it = m_servers.find(name); it != m_servers.end() && it->second.conpty) {
        CCGSLResourceMonitor::instance().attach(name, it->second.conpty->pid());
    }
    CCGSL_LOG_INFO("服务器已启动: " + name);
    emitState(name, true);
    // 记录最近启动的服务器(设置页「自动运行上次服务器」依赖)。
    ccgsl::CCGSLConfigManager::instance().setString("Other", "lastServer", name);
    return std::string();
}

std::string CCGSLServerProcess::startSteam(const std::string& name, const json& cfgJson,
                                            const ServerInstanceToken& entityToken)
{
    std::string program = trim(jget(cfgJson, "core_file_name", std::string()));
    if (program.empty()) {
        return "请先配置可执行文件路径";
    }
    const std::string cwd = ccgsl::wideToUtf8(std::filesystem::path(
        ccgsl::utf8ToWide(ccgsl::CCGSLServerManager::instance().serverDir(name))).lexically_normal().wstring());
    if (!fileExists(cwd)) {
        return "服务器目录不存在，请重新部署";
    }
    std::string launchCwd = cwd;
    // CreateProcess 对相对程序名的解析基于父进程目录而非 lpCurrentDirectory,
    // 导致 WinError 2「找不到文件」——先解析为绝对路径再启动。
    // 路径构造必须走宽字符(中文服务器名经窄字符串直转 path 会按 ANSI 码页
    // 解码产生乱码)。
    {
        std::filesystem::path progPath(ccgsl::utf8ToWide(program));
        if (progPath.is_relative()) {
            progPath = std::filesystem::path(ccgsl::utf8ToWide(cwd)) / progPath;
        }
        program = ccgsl::wideToUtf8(progPath.lexically_normal().wstring());
    }
    const json extra = cfgJson.contains("extra_data") && cfgJson["extra_data"].is_object()
                           ? cfgJson["extra_data"] : json::object();
    json rcon = extra.contains("rcon") && extra["rcon"].is_object() ? extra["rcon"] : json::object();
    if (rcon.empty()) {
        // 已部署服务器的配置可能没写 rcon 字段:按 AppID 回填游戏专属 RCON 信息(如帕鲁),
        // 并写回配置,使概览页端口卡与重启后的启动保持一致。
        rcon = CCGSLSteamEgg::rconFallback(jget(extra, "appid", std::string()));
        if (!rcon.empty()) {
            json cfg2 = cfgJson;
            json extra2 = cfg2.contains("extra_data") && cfg2["extra_data"].is_object()
                              ? cfg2["extra_data"] : json::object();
            extra2["rcon"] = rcon;
            cfg2["extra_data"] = extra2;
            CCGSLServerManager::instance().writeServerConfig(name, cfg2);
        }
    }

    std::vector<std::wstring> args;
    if (extra.contains("args") && extra["args"].is_array()) {
        for (const auto& v : extra["args"]) {
            if (v.is_string()) {
                args.push_back(utf8ToWide(v.get<std::string>()));
            }
        }
    }

    bool tmodArgumentsValid = extra.contains("args") && extra["args"].is_array();
    std::vector<std::string> tmodConfiguredArguments;
    if (tmodArgumentsValid) {
        for (const auto& value : extra["args"]) {
            if (value.is_string()) tmodConfiguredArguments.push_back(value.get<std::string>());
            else tmodArgumentsValid = false;
        }
    }
    const auto tmodLaunch = tmodManagedDefaultLaunch(
        jget(extra, "appid", std::string()), jget(extra, "game_key", std::string()),
        jget(extra, "egg_file", std::string()),
        trim(jget(cfgJson, "core_file_name", std::string())),
        tmodArgumentsValid, tmodConfiguredArguments);
    if (tmodLaunch.enabled) {
        for (const auto* required : {"LaunchUtils/busybox64.exe",
                                      "LaunchUtils/ScriptCaller.sh",
                                      "tModLoader.dll", "serverconfig.txt"}) {
            if (!fileExists(cwd + "/" + required)) {
                return "tModLoader 启动文件不完整，请重新安装。";
            }
        }
        program = wideToUtf8((std::filesystem::path(utf8ToWide(cwd))
                              / utf8ToWide(tmodLaunch.relativeProgram)).lexically_normal().wstring());
        args.clear();
        for (const auto& argument : tmodLaunch.arguments) {
            args.push_back(utf8ToWide(argument));
        }
        emitOutput(name, L"[CCGSL | 提示]: tModLoader 使用内置终端，存档保存在服务器目录。\n");
    }
    const auto cryofallLaunch = cryofallManagedDefaultLaunch(
        jget(extra, "appid", std::string()), jget(extra, "game_key", std::string()),
        jget(extra, "egg_file", std::string()),
        trim(jget(cfgJson, "core_file_name", std::string())),
        tmodArgumentsValid, tmodConfiguredArguments);
    if (cryofallLaunch.enabled) {
        if (!cryofallRuntimeReady(cwd))
            return "CryoFall 运行环境未就绪，请重新部署这台服务器。";
        program = wideToUtf8((std::filesystem::path(utf8ToWide(cwd))
            / utf8ToWide(cryofallLaunch.relativeProgram)).lexically_normal().wstring());
        launchCwd = wideToUtf8((std::filesystem::path(utf8ToWide(cwd))
            / utf8ToWide(cryofallLaunch.relativeWorkingDirectory)).lexically_normal().wstring());
        args.clear();
        for (const auto& argument : cryofallLaunch.arguments) args.push_back(utf8ToWide(argument));
        emitOutput(name, L"[CCGSL | 提示]: CryoFall 运行环境已就绪。\n");
    }
    CCGSL_LOG_INFO("startSteam: name=" + name + " cwd=" + launchCwd + " program=" + program);

    // #3 Unity 引擎游戏(7 日杀等)默认附加 -nographics -batchmode:
    // Server Core 无桌面环境时 Unity 服务端仍可能尝试创建图形/控制台窗口,
    // 这两个标准 Unity 参数可强制无窗口运行(设置 Steam.unityNoWindowArgs 可关)。
    {
        const std::string appid = jget(extra, "appid", std::string());
        const bool inject = CCGSLConfigManager::instance().boolValue(
            "Steam", "unityNoWindowArgs", true);
        if (inject && CCGSLSteamEgg::isUnityGame(appid)) {
            auto lowerArg = [](const std::wstring& s) {
                std::wstring out = s;
                for (auto& c : out) {
                    if (c >= L'A' && c <= L'Z') {
                        c = c - L'A' + L'a';
                    }
                }
                return out;
            };
            bool hasNoGraphics = false;
            bool hasBatch = false;
            for (const auto& a : args) {
                const std::wstring low = lowerArg(a);
                if (low.find(L"-nographics") != std::wstring::npos) {
                    hasNoGraphics = true;
                }
                if (low.find(L"-batchmode") != std::wstring::npos) {
                    hasBatch = true;
                }
            }
            if (!hasNoGraphics) {
                args.push_back(L"-nographics");
            }
            if (!hasBatch) {
                args.push_back(L"-batchmode");
            }
            if (!hasNoGraphics || !hasBatch) {
                emitOutput(name, L"[CCGSL | 提示]: Unity 游戏服务端已自动附加 -nographics -batchmode"
                                 L"(防独立窗口;配置文件 Steam.unityNoWindowArgs=false 可关闭)。\n");
            }
        }
    }

    // Ensure game RCON is ready before launch (write config file back if needed).
    const std::string rconConfigFile = jget(rcon, "config_file", std::string());
    if (!rconConfigFile.empty()) {
        const std::string rconHost = jget(rcon, "host", std::string("127.0.0.1"));
        const int rconPort = jget(rcon, "default_port", 25575);
        const auto resolved = CCGSLRconClient::ensurePalworldRcon(
            cwd, rconConfigFile, rconHost, rconPort > 0 ? rconPort : 25575);
        if (resolved) {
            emitOutput(name, L"[CCGSL | 提示]: 已启用游戏 RCON (" + utf8ToWide(resolved->host) + L":"
                              + utf8ToWide(std::to_string(resolved->port)) + L")，密码见 "
                              + utf8ToWide(rconConfigFile) + L"。\n");
        } else {
            CCGSL_LOG_WARNING("Steam 服务器 " + name + " 无法自动启用 RCON，命令可能无法送达。");
        }
    }

    // Command line: .bat/.cmd via cmd.exe; otherwise direct.
    std::vector<std::wstring> command;
    const std::string lowProgram = toLower(program);
    if (endsWith(lowProgram, ".bat") || endsWith(lowProgram, ".cmd")) {
        command.push_back(L"cmd.exe");
        command.push_back(L"/c");
        command.push_back(utf8ToWide(program));
    } else {
        command.push_back(utf8ToWide(program));
    }
    for (const auto& a : args) {
        command.push_back(a);
    }

    RunningServer rs;
    rs.entityToken = entityToken;
    rs.name = name;
    rs.outputEncoding = "utf-8";
    rs.errorHandler = std::make_unique<CCGSLServerErrorHandler>();
    rs.steam = true;
    if (extra.contains("stop_commands") && extra["stop_commands"].is_array()) {
        for (const auto& v : extra["stop_commands"]) {
            if (v.is_string()) {
                rs.stopCommands.push_back(v.get<std::string>());
            }
        }
    }
    rs.stopMethod = jget(extra, "stop_method", std::string("stdin"));
    rs.stopCommand = trim(jget(extra, serverManagerDetail::kStopCommandKey, std::string()));
    rs.startupDone = extra.contains("startup_done") ? extra["startup_done"] : json();
    rs.rconHost = jget(rcon, "host", std::string("127.0.0.1"));
    const int port = jget(rcon, "default_port", 0);
    rs.rconPort = port > 0 ? port : 25575;
    rs.rconConfigFile = rconConfigFile;
    rs.appid = jget(extra, "appid", std::string());
    rs.steamReadyLogged = false;

    std::string err;
    auto conpty = startConpty(command, launchCwd, err);
    if (!conpty) {
        return "启动失败：" + err;
    }
    rs.conpty = std::move(conpty);
    m_servers.emplace(name, std::move(rs));
    stampFirstStart(name, cfgJson);
    // 资源监控挂载:进程生命周期内持续采样(详情页/监控页共享中心历史)。
    if (const auto it = m_servers.find(name); it != m_servers.end() && it->second.conpty) {
        CCGSLResourceMonitor::instance().attach(name, it->second.conpty->pid());
    }
    emitState(name, true);
    // 记录最近启动的服务器(设置页「自动运行上次服务器」依赖)。
    ccgsl::CCGSLConfigManager::instance().setString("Other", "lastServer", name);
    return std::string();
}

std::string CCGSLServerProcess::startGenericProgram(const std::string& name, const json& cfgJson,
                                                    const std::string& ext,
                                                    const ServerInstanceToken& entityToken)
{
    std::string program = trim(jget(cfgJson, "core_file_name", std::string()));
    if (program.empty()) {
        return "请先配置可执行文件路径";
    }
    const std::string cwd = ccgsl::wideToUtf8(std::filesystem::path(
        ccgsl::utf8ToWide(ccgsl::CCGSLServerManager::instance().serverDir(name))).lexically_normal().wstring());
    if (!fileExists(cwd)) {
        return "服务器目录不存在，请重新创建";
    }
    // 同 startSteam:相对程序名必须解析为绝对路径(WinError 2 根因);
    // 宽字符路径构造避免中文服务器名被 ANSI 码页破坏。
    if (ext != "bat") {
        std::filesystem::path progPath(ccgsl::utf8ToWide(program));
        if (progPath.is_relative()) {
            progPath = std::filesystem::path(ccgsl::utf8ToWide(cwd)) / progPath;
        }
        program = ccgsl::wideToUtf8(progPath.lexically_normal().wstring());
    }
    CCGSL_LOG_INFO("startGenericProgram: name=" + name + " cwd=" + cwd + " program=" + program);

    // Command line: .bat/.cmd via cmd.exe; otherwise direct.
    std::vector<std::wstring> command;
    if (ext == "bat") {
        command.push_back(L"cmd.exe");
        command.push_back(L"/c");
        command.push_back(utf8ToWide(program));
    } else {
        command.push_back(utf8ToWide(program));
    }

    RunningServer rs;
    rs.entityToken = entityToken;
    rs.name = name;
    rs.outputEncoding = jget(cfgJson, "output_decoding", std::string("utf-8"));
    rs.bedrock = jget(cfgJson, "server_type", std::string()) == "bedrock";
    rs.errorHandler = std::make_unique<CCGSLServerErrorHandler>();
    // egg 风格关闭指令适配:通用程序服务器也可在 extra_data 里声明
    // stop_commands / stop_method(stdin|ctrl_c),优雅关闭优先走这些指令。
    const json extra = cfgJson.contains("extra_data") && cfgJson["extra_data"].is_object()
                           ? cfgJson["extra_data"] : json::object();
    if (extra.contains("stop_commands") && extra["stop_commands"].is_array()) {
        for (const auto& v : extra["stop_commands"]) {
            if (v.is_string()) {
                rs.stopCommands.push_back(v.get<std::string>());
            }
        }
    }
    rs.stopMethod = jget(extra, "stop_method", std::string("stdin"));
    rs.stopCommand = trim(jget(extra, serverManagerDetail::kStopCommandKey, std::string()));

    // .bat 启动脚本内部通常直接调用 `java -jar …`:把检测到的 Java bin
    // 目录临时前置到 PATH(ConPTY 子进程继承),启动后恢复本进程环境。
    wchar_t oldPathBuf[32768];
    oldPathBuf[0] = 0;
    GetEnvironmentVariableW(L"PATH", oldPathBuf, 32768);
    std::wstring javaPrefix;
    if (ext == "bat") {
        for (const auto& cand : CCGSLJavaDetector::candidates()) {
            std::string dir = trim(cand);
            while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) {
                dir.pop_back();
            }
            if (dir.empty()) {
                continue;
            }
            if (!javaPrefix.empty()) {
                javaPrefix += L";";
            }
            javaPrefix += utf8ToWide(dir) + L"/bin";
        }
        if (!javaPrefix.empty()) {
            SetEnvironmentVariableW(L"PATH", (javaPrefix + L";" + std::wstring(oldPathBuf)).c_str());
        }
    }

    std::string err;
    auto conpty = startConpty(command, cwd, err);
    if (!javaPrefix.empty()) {
        SetEnvironmentVariableW(L"PATH", oldPathBuf);
    }
    if (!conpty) {
        return "启动失败：" + err;
    }
    rs.conpty = std::move(conpty);
    m_servers.emplace(name, std::move(rs));
    stampFirstStart(name, cfgJson);
    // 资源监控挂载:进程生命周期内持续采样(详情页/监控页共享中心历史)。
    if (const auto it = m_servers.find(name); it != m_servers.end() && it->second.conpty) {
        CCGSLResourceMonitor::instance().attach(name, it->second.conpty->pid());
    }
    CCGSL_LOG_INFO("程序服务器已启动: " + name);
    emitState(name, true);
    // 记录最近启动的服务器(设置页「自动运行上次服务器」依赖)。
    ccgsl::CCGSLConfigManager::instance().setString("Other", "lastServer", name);
    return std::string();
}

std::unique_ptr<CCGSLConPty> CCGSLServerProcess::startConpty(
    const std::vector<std::wstring>& command, const std::string& cwd, std::string& err)
{
    // 统一启动:ConPTY 优先,失败自动回退 PlainPipe
    // (CCGSL_FORCE_PLAINPIPE 强制经典管道)。
    auto conpty = std::make_unique<CCGSLConPty>();
    bool started = false;
    if (CCGSLConPty::isSupported() && !envFlag("CCGSL_FORCE_PLAINPIPE")) {
        started = conpty->start(command, utf8ToWide(cwd), CCGSLConPty::Mode::ConPty);
        if (!started) {
            CCGSL_LOG_WARNING("ConPTY 启动失败,回退经典管道: " + conpty->error());
        }
    }
    if (!started) {
        started = conpty->start(command, utf8ToWide(cwd), CCGSLConPty::Mode::PlainPipe);
    }
    if (!started) {
        err = conpty->error();
        return nullptr;
    }
    return conpty;
}

} // namespace ccgsl

