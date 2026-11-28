#pragma once

// Fabric 安装进程管道轮询与超时终止/Forge 安装桥接。
// 仅在 CCGSLModpackConverter 相关 cpp 的 namespace ccgsl 内按序包含。

namespace {
// 轮询安装器进程:逐行转发输出;取消/超时终止进程并返回 -1(error 已设置)。
// 样板走单一实现(core/CCGSLChildProcess.h,F-122);本处特有语义原样保留:
// cancellable = std::atomic<bool>、12 分钟总超时、行经 gbkToUtf8 后回调、
// **正常退出后**阻塞排空管道并按行转发(残余半行不补 —— 与收敛前一致)。
// 说明:收敛前超时/取消分支是"直接终止 + 关管道"(不排空);那条语义现在由
// CCGSLChildProcess.h 的共享规则承担(超时/取消之后的排空一律不阻塞),
// 所以这里的 drainBlocking 保持默认 true —— 正常退出仍然是收敛前的阻塞排空,
// 而 12 分钟截止时间不会被排空拖长(夹具实测:截止 1000ms + 孙进程持仓 8000ms,
// 修复前 8031ms,修复后 1007ms)。
int waitFabricProcess(ChildProcess& proc, const std::atomic<bool>& cancel,
                      const std::function<void(const std::string&)>& logCb, std::string& error)
{
    ChildWaitSpec spec;
    spec.timeoutMs = 12 * 60 * 1000;
    spec.trimLines = true;
    spec.splitTail = true;
    spec.flushTailLine = false;
    spec.isCancelled = [&cancel] { return cancel.load(); };
    spec.onLine = [&logCb](const std::string& line) { logCb(gbkToUtf8(line)); };
    const ChildWaitResult waited = waitChildProcess(proc, spec);
    if (waited.cancelled) {
        error = "用户取消";
        return -1;
    }
    if (waited.timedOut) {
        error = "Fabric 安装器执行超时(12 分钟)";
        return -1;
    }
    return waited.exitCode;
}

// 路径是否全 ASCII(minizip 以窄字符路径打开非 ASCII 路径会失败)。
bool isAsciiPath(const std::string& p)
{
    for (const unsigned char c : p) {
        if (c >= 0x80) {
            return false;
        }
    }
    return true;
}

// Forge/NeoForge 安装器的镜像链:BMCLAPI maven(快)→ 官方 maven(慢)。
// 直连部分网络会长期停滞,慢启动检测会放弃并回退。
std::vector<std::string> forgeInstallerUrls(const ModpackMeta& meta, bool mirror)
{
    std::vector<std::string> urls;
    if (meta.loaderType == "neoforge") {
        if (mirror) {
            urls.push_back(std::string(kBmclapiRoot) + "/maven/net/neoforged/neoforge/"
                           + meta.loaderVersion + "/neoforge-" + meta.loaderVersion
                           + "-installer.jar");
        }
        urls.push_back("https://maven.neoforged.net/releases/net/neoforged/neoforge/"
                       + meta.loaderVersion + "/neoforge-" + meta.loaderVersion
                       + "-installer.jar");
    } else {
        if (mirror) {
            urls.push_back(std::string(kBmclapiRoot) + "/maven/net/minecraftforge/forge/"
                           + meta.mcVersion + "-" + meta.loaderVersion + "/forge-"
                           + meta.mcVersion + "-" + meta.loaderVersion + "-installer.jar");
        }
        urls.push_back("https://maven.minecraftforge.net/net/minecraftforge/forge/"
                       + meta.mcVersion + "-" + meta.loaderVersion + "/forge-" + meta.mcVersion
                       + "-" + meta.loaderVersion + "-installer.jar");
    }
    return urls;
}

bool runFabricInstallRaw(const std::string& installerPath, const std::string& workDir,
                         const std::string& javaExe, const std::string& mcVersion,
                         const std::string& loaderVersion, const std::atomic<bool>& cancel,
                         const std::function<void(const std::string&)>& logCb, std::string& error)
{
    // 路径必须绝对化:installerPath/workDir 为相对路径时,子进程 cwd 已切到
    // workDir,相对 -jar 参数会解析成双重路径("Unable to access jarfile")。
    std::error_code ec;
    // .string() 是 ANSI(CP_ACP)窄化:中文/emoji 整合包目录下会抛 1113 或
    // 得到乱码路径,随后 java -jar 直接 "Unable to access jarfile"。
    const std::string installerAbs =
        fsPathUtf8(std::filesystem::absolute(fsPath(installerPath), ec));
    const std::string workAbs =
        fsPathUtf8(std::filesystem::absolute(fsPath(workDir), ec));
    const bool mirror =
        CCGSLConfigManager::instance().boolValue("ModpackConverter", "MirrorBmclapi", true);
    const std::string cmdline =
        buildFabricCmdline(javaExe, installerAbs, mcVersion, loaderVersion, mirror);
    logCb("运行官方 Fabric 安装器: " + cmdline);
    CCGSL_LOG_INFO("runFabricInstallRaw: " + cmdline);

    ChildProcess proc;
    if (!spawnFabricProcess(cmdline, workAbs, proc, error)) {
        return false;
    }
    const int exitCode = waitFabricProcess(proc, cancel, logCb, error);
    if (exitCode == -1) return false;
    // 进程已退出:残余输出的排空由 waitChildProcess 的 drainTail 完成
    // (阻塞读到无数据为止,按行转发 —— 与收敛前的 drainPipeLines(blocking=true) 一致)。
    proc.closeAll();
    if (exitCode != 0) {
        error = "Fabric 安装器退出码 " + std::to_string(exitCode);
        return false;
    }
    if (!fileExists(workDir + "/fabric-server-launch.jar")) {
        error = "Fabric 安装完成但未生成 fabric-server-launch.jar";
        return false;
    }
    return true;
}

// Forge/NeoForge 安装是异步的(单例后台线程),这里同步等待其 finished 回调。
json runForgeInstall(const std::string& installerPath, const std::string& workDir,
                     const std::string& javaExe, const std::atomic<bool>& cancel,
                     const std::function<void(const std::string&)>& logCb, std::string& error)
{
    auto& inst = CCGSLForgeInstaller::instance();
    if (inst.isRunning()) {
        error = "已有加载器安装任务进行中";
        return json::object();
    }
    std::atomic<bool> done{ false };
    std::string err;
    json result = json::object();
    inst.setLogOutputCallback(logCb);
    inst.setFinishedCallback([&](bool ok, const std::string& msg, const json& res) {
        if (!ok) {
            err = msg;
        }
        result = res.is_object() ? res : json::object();
        done = true;
    });
    inst.install(installerPath, workDir, javaExe);
    const auto t0 = std::chrono::steady_clock::now();
    while (!done.load()) {
        if (cancel) {
            inst.cancel();
        }
        if (std::chrono::steady_clock::now() - t0 > std::chrono::minutes(30)) {
            inst.cancel();
            error = "加载器安装超时(30 分钟)";
            inst.setLogOutputCallback(nullptr);
            inst.setFinishedCallback(nullptr);
            return json::object();
        }
        Sleep(100);
    }
    inst.setLogOutputCallback(nullptr);
    inst.setFinishedCallback(nullptr);
    if (cancel) {
        error = "用户取消";
        return json::object();
    }
    if (!err.empty()) {
        error = err;
        return json::object();
    }
    return result;
}

// 在 workDir/libraries 下递归查找指定文件名,返回相对 workDir 的 '/' 分隔路径。
std::string findArgFile(const std::string& workDir, const std::string& fileName)
{
    std::error_code ec;
    const std::filesystem::path libs(std::filesystem::path(utf8ToWide(workDir + "/libraries")));
    if (!std::filesystem::is_directory(libs, ec)) {
        return std::string();
    }
    const std::wstring want = utf8ToWide(fileName);
    for (auto it = std::filesystem::recursive_directory_iterator(libs, ec);
         it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) {
            return std::string();
        }
        if (it->is_regular_file(ec) && it->path().filename() == want) {
            auto rel = std::filesystem::relative(it->path(), std::filesystem::path(utf8ToWide(workDir)), ec);
            if (ec) {
                return std::string();
            }
            std::string s = wideToUtf8(rel.wstring());
            std::replace(s.begin(), s.end(), '\\', '/');
            return s;
        }
    }
    return std::string();
}

std::string joinJvmArgs(const json& args)
{
    std::string out;
    if (args.is_array()) {
        for (const auto& a : args) {
            if (a.is_string()) {
                if (!out.empty()) {
                    out += " ";
                }
                out += a.get<std::string>();
            }
        }
    }
    return out;
}

// 生成 run.bat / run.sh。forgeResult 为 Forge 安装器 finished 回调的 result。
// 启动脚本的默认堆内存上限(后续可改为读取服务器内存配置)。
constexpr const char* kLaunchScriptHeapSize = "4G";

void writeLaunchScripts(const std::string& workDir, const std::string& loaderType,
                        const std::string& fabricLaunchJar, const json& forgeResult,
                        const std::function<void(const std::string&)>& logCb)
{
    if (loaderType == "fabric") {
        std::string jar = fabricLaunchJar.empty() ? "fabric-installer.jar" : fabricLaunchJar;
        bool serverArg = true;
        if (fileExists(workDir + "/fabric-server-launch.jar")) {
            jar = "fabric-server-launch.jar";
            serverArg = false;
        }
        const std::string cmd =
            std::string("java -Xmx") + kLaunchScriptHeapSize + " -jar " + jar
            + (serverArg ? " server" : "") + " nogui";
        writeFile(workDir + "/run.bat", "@echo off\r\n" + cmd + " %*\r\n");
        writeFile(workDir + "/run.sh", "#!/bin/sh\n" + cmd + " \"$@\"\n");
        logCb("启动脚本已生成(run.bat / run.sh)");
        return;
    }

    // forge / neoforge
    if (fileExists(workDir + "/run.bat")) {
        logCb("加载器已生成 run.bat,保留使用");
    } else {
        std::string args = joinJvmArgs(forgeResult.contains("jvm_args") ? forgeResult["jvm_args"] : json::array());
        if (args.empty()) {
            const std::string argFile = findArgFile(workDir, "win_args.txt");
            if (!argFile.empty()) {
                args = "@" + argFile;
            } else if (forgeResult.contains("core_file") && forgeResult["core_file"].is_string()) {
                args = "-jar " + forgeResult["core_file"].get<std::string>();
            }
        }
        if (!args.empty()) {
            writeFile(workDir + "/run.bat",
                      "@echo off\r\njava -Xmx" + std::string(kLaunchScriptHeapSize) + " "
                          + args + " nogui %*\r\n");
            logCb("启动脚本已生成(run.bat)");
        }
    }
    std::string unixArg = findArgFile(workDir, "unix_args.txt");
    if (unixArg.empty()) {
        unixArg = findArgFile(workDir, "win_args.txt");
    }
    if (!unixArg.empty()) {
        writeFile(workDir + "/run.sh",
                  "#!/bin/sh\njava -Xmx" + std::string(kLaunchScriptHeapSize) + " @"
                      + unixArg + " nogui \"$@\"\n");
    }
}

} // namespace

