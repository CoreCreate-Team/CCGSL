#include "pch.h"
#include "CCGSLForgeInstaller.h"

#include "CCGSLCommon.h"
#include "CCGSLChildProcess.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLForgeInstallerDetail.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLVersion.h"
#include "CCGSLZipUtils.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>
#include <vector>

#include <wincrypt.h>

namespace ccgsl {

// Forge/NeoForge 预装包结构(如 forge-1.20.1-47.4.23.zip):
//   根目录: server.jar(ForgeBootstrap 启动 jar)
//   libraries/.../<loader>-<version>/win_args.txt(启动参数)
// 该 zip 不是安装器,无需运行 --installServer;解压到服务器目录后按
// `java -Xms.. -Xmx.. @libraries/.../win_args.txt nogui` 启动。

ForgeZipInfo inspectForgePreinstalledZip(const std::string& zipPath)
{
    ForgeZipInfo info;
    const std::vector<std::string> entries = listZipEntries(zipPath);
    if (entries.empty()) {
        return info;
    }
    for (const auto& e : entries) {
        const std::string low = toLower(e);
        // 根目录服务端 jar(无子路径)。
        if (low.find('/') == std::string::npos && endsWith(low, ".jar")
            && info.serverJarEntry.empty()) {
            info.serverJarEntry = e;
            continue;
        }
        if (endsWith(low, "/win_args.txt") && startsWith(low, "libraries/")) {
            // 存在多个 win_args.txt 时优先 loader 自身的(路径含 forge)。
            if (info.winArgsEntry.empty() || low.find("forge") != std::string::npos) {
                info.winArgsEntry = e;
            }
        }
    }
    if (info.serverJarEntry.empty() || info.winArgsEntry.empty()) {
        info = ForgeZipInfo{};
        return info;
    }
    const std::string lowArgs = toLower(info.winArgsEntry);
    info.isNeoForge = lowArgs.find("neoforged") != std::string::npos;
    info.isForgePreinstalled = true;
    CCGSL_LOG_INFO("ForgeZip: 预装包识别 server=" + info.serverJarEntry
                   + " winArgs=" + info.winArgsEntry
                   + " neo=" + std::to_string(info.isNeoForge ? 1 : 0));
    return info;
}

void CCGSLForgeInstaller::finish(bool ok, const std::string &message, const json &result)
{
    m_running = false;
    CCGSL_LOG_INFO("ForgeInstaller 结束: ok=" + std::to_string(ok ? 1 : 0) + " msg=" + message);
    emitFinished(ok, message, result);
}

void CCGSLForgeInstaller::log(const std::string &msg)
{
    CCGSL_LOG_INFO("ForgeInstaller: " + msg);
    emitLog(msg);
}

bool CCGSLForgeInstaller::httpGetString(const std::string &url, std::string *out, std::string *err,
                                        int retries)
{
    for (int attempt = 0; attempt < retries; ++attempt) {
        if (m_cancelled) {
            if (err) *err = "用户取消";
            return false;
        }
        try {
            winrt::Windows::Web::Http::HttpClient client;
            client.DefaultRequestHeaders().UserAgent().TryParseAdd(kUserAgent);
            winrt::Windows::Foundation::Uri uri(utf8ToWide(url));
            auto async = client.GetAsync(uri);
            if (async.wait_for(std::chrono::seconds(30))
                != winrt::Windows::Foundation::AsyncStatus::Completed) {
                async.Cancel();
                if (err) *err = "请求超时";
                if (attempt < retries - 1) {
                    std::this_thread::sleep_for(std::chrono::seconds(2));
                }
                continue;
            }
            const auto response = async.GetResults();
            if (response.IsSuccessStatusCode()) {
                auto body = response.Content().ReadAsStringAsync();
                if (body.wait_for(std::chrono::seconds(30))
                    != winrt::Windows::Foundation::AsyncStatus::Completed) {
                    body.Cancel();
                    if (err) *err = "读取超时";
                    if (attempt < retries - 1) {
                        std::this_thread::sleep_for(std::chrono::seconds(2));
                    }
                    continue;
                }
                *out = winrt::to_string(body.GetResults());
                return true;
            }
            if (err) *err = "HTTP " + std::to_string(static_cast<int>(response.StatusCode()));
        } catch (const std::exception &e) {
            if (err) *err = e.what();
        }
        if (attempt < retries - 1) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
    }
    return false;
}

bool CCGSLForgeInstaller::httpGetFile(const std::string &url, const std::string &target,
                                      const std::string &sha1, const std::string &displayName,
                                      std::string *err, int retries)
{
    // 统一实现见 core/CCGSLHttpDownload.h(与 ModpackConverter 共用)。
    ccgsl::HttpFileSpec spec;
    spec.url = url;
    spec.target = target;
    spec.sha1 = sha1;
    spec.displayName = displayName;
    spec.retries = retries;
    spec.requestTimeout = std::chrono::milliseconds(kRequestTimeoutDefaultMs);
    spec.readTimeout = std::chrono::milliseconds(kReadTimeoutDefaultMs);
    spec.cancel = [this] { return m_cancelled.load(); };
    spec.progress = [this, displayName](int64_t received, int64_t total) {
        emitDownloadInfo(displayName, received, total);
    };
    spec.log = [this](const std::string &line) { log(line); };
    return ccgsl::httpDownloadFile(spec, err);
}

bool CCGSLForgeInstaller::downloadLibrary(const std::string &url, const std::string &target,
                                          const std::string &sha1, std::string *err)
{
    log("  Downloading library from " + url);
    // path(target).filename().string() 会先按 CP_ACP 把 UTF-8 路径转宽、再按
    // CP_ACP 窄化回文件名:中文/emoji 库文件名会抛 1113 或得到乱码名。
    return httpGetFile(url, target, sha1, fsFileNameUtf8(fsPath(target)), err);
}

std::string CCGSLForgeInstaller::mirrorUrl(const std::string &url) const
{
    if (!m_useBmclapi) {
        return url;
    }
    if (url.find("maven.neoforged.net") != std::string::npos && !m_bmclapiForNeoForge) {
        return url;
    }
    if (url.find("maven.minecraftforge.net") != std::string::npos && !m_bmclapiForForge) {
        return url;
    }
    const size_t idx = url.find('/', 8); // 越过 https://
    if (idx == std::string::npos) {
        return url;
    }
    return std::string(kBmclapiRoot) + "/maven" + url.substr(idx);
}

bool CCGSLForgeInstaller::downloadVanilla(const std::string &mcVersion, const std::string &target,
                                          std::string *err)
{
    std::string sha1;
    if (m_useBmclapi) {
        std::string info;
        std::string infoErr;
        const std::string infoUrl = std::string(kBmclapiRoot) + "/version/" + mcVersion + "/json";
        if (httpGetString(infoUrl, &info, &infoErr)) {
            try {
                const json obj = json::parse(info);
                const json server = jsonObject(jsonObject(obj, "downloads"), "server");
                sha1 = jsonString(server, "sha1");
            } catch (...) {
            }
        } else {
            log("  BMCLAPI version info failed: " + infoErr);
        }
        const std::string dlUrl = std::string(kBmclapiRoot) + "/version/" + mcVersion + "/server";
        if (httpGetFile(dlUrl, target, sha1, fsFileNameUtf8(fsPath(target)), err)) {
            return true;
        }
        log("  BMCLAPI server jar failed: " + (err ? *err : std::string())
            + "; falling back to Mojang...");
        std::error_code ec;
        std::filesystem::remove(fsPath(target), ec);
    }

    // 回退官方源: version manifest → version json → downloads.server
    std::string manifest;
    if (!httpGetString(std::string(kMojangManifest), &manifest, err)) {
        return false;
    }
    std::string versionUrl;
    try {
        const json obj = json::parse(manifest);
        const json versions = jsonArray(obj, "versions");
        for (const auto &v : versions) {
            if (v.is_object() && jsonString(v, "id") == mcVersion) {
                versionUrl = jsonString(v, "url");
                break;
            }
        }
    } catch (...) {
    }
    if (versionUrl.empty()) {
        if (err) *err = "版本清单中找不到 " + mcVersion;
        return false;
    }
    std::string vjson;
    if (!httpGetString(versionUrl, &vjson, err)) {
        return false;
    }
    std::string url;
    try {
        const json obj = json::parse(vjson);
        const json server = jsonObject(jsonObject(obj, "downloads"), "server");
        url = jsonString(server, "url");
        sha1 = jsonString(server, "sha1");
    } catch (...) {
    }
    if (url.empty()) {
        if (err) *err = "服务端下载地址缺失";
        return false;
    }
    return httpGetFile(url, target, sha1, fsFileNameUtf8(fsPath(target)), err);
}

int CCGSLForgeInstaller::runJava(const std::vector<std::string> &args, bool streamLog)
{
    std::string javaPath = m_java;
    if (javaPath.empty()) {
        javaPath = "java";
    }

    std::vector<std::wstring> command;
    command.push_back(utf8ToWide(javaPath));
    for (const auto &a : args) {
        command.push_back(utf8ToWide(a));
    }
    const std::wstring cmdline = buildWindowsCmdline(command);
    const std::wstring cwd = utf8ToWide(m_target);

    // 样板走单一实现(core/CCGSLChildProcess.h,F-122);本处特有语义原样保留:
    // cwd = 目标目录、**无**总超时、取消源 = m_cancelled(取消即 TerminateProcess)、
    // 行 trim 后交 streamLog 回调、退出后残余输出按"一段"trim 后记一次日志。
    ChildProcess proc;
    const DWORD winError = proc.start(cmdline, cwd.c_str());
    if (winError != 0) {
        CCGSL_LOG_ERROR("ForgeInstaller: CreateProcessW 失败 err=" + std::to_string(winError)
                        + " cmd=" + wideToUtf8(cmdline) + " cwd=" + wideToUtf8(cwd));
        return -999; // 无法启动(受限环境或 Java 无效)
    }

    std::string tail;
    ChildWaitSpec spec;
    spec.trimLines = true;
    // 排空非阻塞(收敛前那处就是 PeekNamedPipe 判空即停):这里没有总超时,
    // 唯一的"截止"是用户取消;阻塞排空会在取消之后继续等安装器的后代进程。
    // 夹具实测同形状:阻塞 8037ms vs 非阻塞 100ms。
    spec.drainBlocking = false;
    spec.isCancelled = [this] { return m_cancelled.load(); };
    spec.onLine = [&](const std::string &line) {
        if (streamLog) {
            log(line);
        }
    };
    spec.onChunk = [&tail](const char *data, size_t size) { tail.append(data, size); };
    const ChildWaitResult waited = waitChildProcess(proc, spec);
    if (waited.cancelled) {
        return -1;
    }
    if (!tail.empty()) {
        const std::string line = trim(tail);
        if (streamLog && !line.empty()) {
            log(line);
        }
    }
    return waited.exitCode;
}

void CCGSLForgeInstaller::runWorker()
{
    const FailFn fail = [this](const std::string &msg) {
        log(msg);
        finish(false, msg);
    };

    if (m_cancelled) {
        finish(false, "用户取消");
        return;
    }

    json profile;
    bool isNeoForge = false;
    std::string mcVersion;
    std::string forgeVersion;
    if (!readProfile(profile, fail)
        || !identifyFlavor(profile, isNeoForge, mcVersion, forgeVersion, fail)) {
        return;
    }

    const int plan = planForFlavor(isNeoForge, mcVersion);
    if (plan < 0) {
        fail("不支持的自动安装版本: " + std::string(isNeoForge ? "NeoForge" : "Forge")
             + " " + mcVersion);
        return;
    }

    std::error_code ec;
    std::filesystem::create_directories(fsPath(m_target), ec);
    const std::string typeName = isNeoForge ? "NeoForge" : "Forge";
    log(typeName + " 安装: MC " + mcVersion + ", " + typeName + " " + forgeVersion);

    if (plan == 0) {
        // PlanA: 经典安装器(Forge 1.8–1.16)
        runPlanAClassic(profile, mcVersion, forgeVersion, fail);
        return;
    }

    // PlanB: 预下载 + 离线安装(Forge 1.17+ / NeoForge 1.20+)
    std::string mainArtFile;
    if (!extractMainJar(profile, mainArtFile, fail)) return;
    if (!prepareServerJar(profile, mcVersion, fail)) return;
    if (!downloadLibraries(profile, fail)) return;
    finishPlanB(isNeoForge, mcVersion, forgeVersion, mainArtFile, fail);
}

CCGSLForgeInstaller &CCGSLForgeInstaller::instance()
{
    static CCGSLForgeInstaller installer;
    return installer;
}

json CCGSLForgeInstaller::inspectInstaller(const std::string &path) const
{
    json result{
        {"isForge", false},
        {"isNeoForge", false},
        {"supported", false},
        {"mcVersion", ""},
        {"forgeVersion", ""},
        {"reason", ""},
    };
    if (!fileExists(path) || fileSize(path) > kInstallerSizeHeuristicBytes) {
        // 超过启发式阈值几乎不可能是安装器
        result["reason"] = "文件过大,不是安装器";
        return result;
    }
    std::string text = readZipEntry(path, "install_profile.json");
    if (text.empty()) {
        text = readZipEntry(path, "version.json");
    }
    if (text.empty()) {
        result["reason"] = "非 Forge/NeoForge 安装器";
        return result;
    }
    json profile = json::object();
    try {
        const json parsed = json::parse(text);
        profile = parsed.is_object() ? parsed : json::object();
    } catch (...) {
    }
    // 类型/版本识别走单份实现(与 identifyFlavor 同一函数),避免"检测通过、
    // 真装时按另一套规则判定"。
    const InstallerFlavor flavor = parseInstallerFlavor(profile);
    if (!flavor.ok) {
        result["reason"] = "非 Forge/NeoForge 安装器";
        return result;
    }
    result["isNeoForge"] = flavor.isNeoForge;
    result["isForge"] = !flavor.isNeoForge;
    const std::string& mcVersion = flavor.mcVersion;
    const std::string& forgeVersion = flavor.forgeVersion;
    result["mcVersion"] = mcVersion;
    result["forgeVersion"] = forgeVersion;
    const bool isNeoForge = result["isNeoForge"] == true;
    bool supported = false;
    std::string reason;
    if (isNeoForge) {
        supported = compareVersion(mcVersion, "1.20") >= 0;
        reason = supported ? std::string() : "NeoForge 自动安装仅支持 Minecraft 1.20+";
    } else {
        supported = compareVersion(mcVersion, "1.8") >= 0;
        reason = supported ? std::string() : "Forge 自动安装仅支持 Minecraft 1.8+";
    }
    result["supported"] = supported;
    result["reason"] = reason;
    return result;
}

void CCGSLForgeInstaller::install(const std::string &installerPath, const std::string &targetDir,
                                  const std::string &javaPath)
{
    if (m_running.exchange(true)) {
        emitLog("已有安装任务进行中");
        return;
    }
    m_cancelled = false;
    // 安装器路径必须绝对化:runJava 的子进程 CWD 是目标目录,相对路径
    // 会导致 "Error: Unable to access jarfile"。转绝对路径也必须走 UTF-8
    // (absolute(std::string).string() 两端都按 CP_ACP,中文路径直接乱码)。
    std::error_code absEc;
    m_installer = fsPathUtf8(std::filesystem::absolute(fsPath(installerPath), absEc));
    m_target = targetDir;
    m_java = javaPath;
    m_useBmclapi = CCGSLConfigManager::instance().boolValue("Download", "useBMCLAPI", true);
    m_bmclapiForForge = CCGSLConfigManager::instance().boolValue(
        "Download", "useBMCLAPIForForge", true);
    m_bmclapiForNeoForge = CCGSLConfigManager::instance().boolValue(
        "Download", "useBMCLAPIForNeoForge", true);

    std::thread([this]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        try {
            runWorker();
        } catch (const std::exception &e) {
            finish(false, e.what());
        } catch (...) {
            finish(false, "未知错误");
        }
        m_running = false;
    }).detach();
}

void CCGSLForgeInstaller::cancel()
{
    m_cancelled = true;
}

bool CCGSLForgeInstaller::installBlocking(const std::string& installerPath,
                                          const std::string& targetDir,
                                          const std::string& javaPath,
                                          const std::atomic<bool>* cancelSource,
                                          json& result, std::string& error,
                                          const std::function<void()>& onProgress)
{
    result = json::object();
    error.clear();
    if (cancelSource && cancelSource->load()) { error = "已取消环境准备"; return false; }
    CCGSLForgeInstaller local;
    std::error_code ec;
    local.m_installer = fsPathUtf8(std::filesystem::absolute(fsPath(installerPath), ec));
    if (ec) { error = "核心安装文件路径无效"; return false; }
    local.m_target = targetDir;
    local.m_java = javaPath;
    local.m_running = true;
    local.m_useBmclapi = CCGSLConfigManager::instance().boolValue("Download", "useBMCLAPI", true);
    local.m_bmclapiForForge = CCGSLConfigManager::instance().boolValue(
        "Download", "useBMCLAPIForForge", true);
    local.m_bmclapiForNeoForge = CCGSLConfigManager::instance().boolValue(
        "Download", "useBMCLAPIForNeoForge", true);
    bool completed = false;
    bool succeeded = false;
    local.m_finishedCb = [&](bool ok, const std::string&, const json& value) {
        completed = true; succeeded = ok;
        if (ok) result = value;
    };
    local.m_downloadInfoCb = [&](const std::string&, int64_t, int64_t) {
        if (onProgress) onProgress();
    };
    std::atomic<bool> done{false};
    std::atomic<bool> timedOut{false};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(15);
    std::thread watcher([&]() {
        while (!done.load()) {
            if (cancelSource && cancelSource->load()) local.cancel();
            if (std::chrono::steady_clock::now() >= deadline) {
                timedOut = true; local.cancel();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });
    try {
        local.runWorker();
    } catch (...) {
        succeeded = false;
    }
    done = true;
    watcher.join();
    local.m_running = false;
    if (cancelSource && cancelSource->load()) error = "已取消环境准备";
    else if (timedOut.load()) error = "核心安装超时，请稍后重试";
    else if (!completed || !succeeded) error = "核心依赖安装未完成，请检查网络后重试";
    return error.empty();
}

bool CCGSLForgeInstaller::isRunning() const
{
    return m_running;
}

} // namespace ccgsl
