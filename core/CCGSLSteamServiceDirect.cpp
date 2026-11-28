#include "pch.h"
#include "CCGSLSteamService.h"

#include "CCGSLAssetRepo.h"
#include "CCGSLCommon.h"
#include "CCGSLChildProcess.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManager.h"
#include "CCGSLThreading.h"
#include "CCGSLSteamEgg.h"
#include "CCGSLSteamServerRegistry.h"
#include "CCGSLZipUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
#include <thread>
#include <tlhelp32.h>

namespace ccgsl {

#include "CCGSLSteamServiceDetail.h"

void CCGSLSteamService::deployDirect(const std::string &appid, const std::string &installAbs,
                                     const json &spec)
{
    const std::string url = jsonString(spec, "url");
    const std::string flattenSuffix = jsonString(spec, "flatten_suffix");
    const std::string expected = jsonString(spec, "expected");
    std::thread([this, appid, installAbs, url, flattenSuffix, expected]() {
        runDirectDeployThread(appid, installAbs, url, flattenSuffix, expected);
    }).detach();
}

// 直链部署线程体:下载 → 解压摊平 → 移动 → 校验,分阶段委托给下面
// 的 direct* 小函数;本函数只做编排与收尾。
void CCGSLSteamService::runDirectDeployThread(const std::string &appid, const std::string &installAbs,
                                              const std::string &url, const std::string &flattenSuffix,
                                              const std::string &expected)
{
    bool ok = false;
    std::string message = "直链部署失败";
    try {
        emitDeployLog("> 直链部署(非 SteamCMD): " + url);
        const DirectPhase phase = directDownloadPhase(url, installAbs, message);
        if (phase == DirectPhase::Cancelled) {
            finishDeployment(appid, false, "已取消，已下载文件已保留。");
            return;
        }
        if (phase == DirectPhase::Failed) {
            throw std::runtime_error(message);
        }
        if (m_deployCancelled.load()) {
            finishDeployment(appid, false, "已取消，已下载文件已保留。");
            return;
        }
        emitDeployLog("下载完成，开始解压…");
        emitDeployProgress(-1.0, "正在解压安装…");
        if (!directExtractAndInstall(installAbs, flattenSuffix, message)) {
            throw std::runtime_error(message);
        }
        ok = directVerifyResult(installAbs, expected, message);
    } catch (const std::exception &e) {
        message = std::string("直链部署异常: ") + e.what();
        CCGSL_LOG_ERROR(message);
    } catch (...) {
        CCGSL_LOG_ERROR("直链部署未知异常");
    }
    // A UI log callback must not skip the writer proof after local IO ended.
    try { emitDeployLog(ok ? "部署完成(直链)" : ("部署失败: " + message)); }
    catch (...) {}
    finishDeployment(appid, ok, ok ? "部署完成" : message);
}

// 阶段 1:下载。统一实现见 core/CCGSLHttpDownload.h(与 Forge/整合包
// 下载共用:超时、取消、进度节流语义一致)。
CCGSLSteamService::DirectPhase CCGSLSteamService::directDownloadPhase(
    const std::string &url, const std::string &installAbs, std::string &message)
{
    emitDeployProgress(-1.0, "正在连接下载服务器…");
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    const std::string zipPath = installAbs + "/.ccgsl_download.zip";
    ccgsl::HttpFileSpec dl;
    dl.url = url;
    dl.target = zipPath;
    dl.displayName = url;
    dl.retries = 1;
    dl.requestTimeout = std::chrono::seconds(30);
    dl.readTimeout = std::chrono::seconds(60);
    dl.cancel = [this] { return m_deployCancelled.load(); };
    dl.progress = [this](int64_t received, int64_t total) {
        if (total > 0) {
            emitDeployProgress(
                static_cast<double>(received) * 100.0 / static_cast<double>(total),
                "正在下载 " + ccgsl::humanBytes(received) + " / " + ccgsl::humanBytes(total));
        } else {
            emitDeployProgress(-1.0, "正在下载 " + ccgsl::humanBytes(received));
        }
    };
    dl.log = [this](const std::string &line) { emitDeployLog(line); };
    std::string dlErr;
    if (!ccgsl::httpDownloadFile(dl, &dlErr)) {
        if (m_deployCancelled) {
            return DirectPhase::Cancelled;
        }
        message = "下载失败: " + dlErr;
        return DirectPhase::Failed;
    }
    return DirectPhase::Ok;
}

bool CCGSLSteamService::directExtractAndInstall(const std::string &installAbs,
                                                const std::string &flattenSuffix,
                                                std::string &message)
{
    const std::string zipPath = installAbs + "/.ccgsl_download.zip";
    const std::string extractDir = installAbs + "/.ccgsl_extract";
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(utf8ToWide(extractDir)), ec);
    std::filesystem::create_directories(std::filesystem::path(utf8ToWide(extractDir)), ec);
    const ZipExtractResult zr = extractZip(zipPath, extractDir);
    if (!zr.ok) {
        message = "解压失败: " + zr.error;
        return false;
    }
    const std::string srcDir = directFindSourceDir(extractDir, flattenSuffix, message);
    if (srcDir.empty()) {
        return false;
    }
    if (!directMoveContents(srcDir, installAbs, message)) {
        return false;
    }
    // 清理临时文件。
    std::error_code ec5;
    std::filesystem::remove_all(std::filesystem::path(utf8ToWide(extractDir)), ec5);
    std::filesystem::remove(std::filesystem::path(utf8ToWide(zipPath)), ec5);
    return true;
}

// 摊平:flatten_suffix 指定要提升的目录名(如 Terraria 的 1458/Windows);
// 为空时若压缩包只有一个顶层目录则自动提升。失败返回空串并设置 message。
std::string CCGSLSteamService::directFindSourceDir(const std::string &extractDir,
                                                   const std::string &flattenSuffix,
                                                   std::string &message)
{
    std::error_code ec;
    if (!flattenSuffix.empty()) {
        std::string found;
        std::filesystem::recursive_directory_iterator rit(
            std::filesystem::path(utf8ToWide(extractDir)), ec);
        if (ec) {
            message = "解压目录读取失败";
            return {};
        }
        for (const auto &e : rit) {
            // filename().string() 是 ANSI 窄化:中文目录名会抛 1113 或变成
            // '?',与 UTF-8 的 flatten_suffix 永远比对不上。
            if (e.is_directory()
                && iequals(fsFileNameUtf8(e.path()), flattenSuffix)) {
                found = fsPathUtf8(e.path());
                break;
            }
        }
        if (found.empty()) {
            message = "解压完成，但未找到子目录「" + flattenSuffix + "」";
            return {};
        }
        return found;
    }
    size_t dirCount = 0;
    size_t fileCount = 0;
    std::string onlyDir;
    std::filesystem::directory_iterator dit(
        std::filesystem::path(utf8ToWide(extractDir)), ec);
    if (!ec) {
        for (const auto &e : dit) {
            if (e.is_directory()) {
                ++dirCount;
                onlyDir = fsPathUtf8(e.path());
            } else {
                ++fileCount;
            }
        }
    }
    return (dirCount == 1 && fileCount == 0) ? onlyDir : extractDir;
}

// 把 srcDir 的内容移动到安装目录根;跨卷 rename 失败时回退为递归复制。
bool CCGSLSteamService::directMoveContents(const std::string &srcDir,
                                           const std::string &installAbs,
                                           std::string &message)
{
    std::error_code ec;
    std::vector<std::filesystem::path> entries;
    std::filesystem::directory_iterator sit(
        std::filesystem::path(utf8ToWide(srcDir)), ec);
    if (ec) {
        message = "解压目录读取失败: " + srcDir;
        return false;
    }
    for (const auto &e : sit) {
        entries.push_back(e.path());
    }
    for (const auto &p : entries) {
        const std::filesystem::path dest =
            std::filesystem::path(utf8ToWide(installAbs)) / p.filename();
        std::error_code ec4;
        std::filesystem::remove_all(dest, ec4);
        std::filesystem::rename(p, dest, ec4);
        if (ec4) {
            // 跨卷 rename 失败时回退为递归复制。
            std::filesystem::copy(p, dest,
                std::filesystem::copy_options::recursive, ec4);
            if (ec4) {
                message = "移动安装文件失败: " + fsFileNameUtf8(p);
                return false;
            }
            std::filesystem::remove_all(p, ec4);
        }
    }
    return true;
}

// 阶段 3:产物校验。expected 启动程序存在(深度 ≤4 递归兜底)即成功;
// 未指定 expected 时退化为「安装目录存在真实游戏文件」。
bool CCGSLSteamService::directVerifyResult(const std::string &installAbs,
                                           const std::string &expected,
                                           std::string &message)
{
    bool found = false;
    if (!expected.empty()) {
        std::error_code ec;
        const std::filesystem::path direct(
            std::filesystem::path(utf8ToWide(installAbs)) / utf8ToWide(expected));
        if (std::filesystem::exists(direct, ec) && !ec) {
            found = true;
        } else {
            std::filesystem::recursive_directory_iterator rit2(
                std::filesystem::path(utf8ToWide(installAbs)), ec);
            if (!ec) {
                for (const auto &e : rit2) {
                    if (e.is_regular_file() && rit2.depth() <= 4
                        && iequals(fsFileNameUtf8(e.path()), expected)) {
                        found = true;
                        break;
                    }
                }
            }
        }
    }
    if (found) {
        return true;
    }
    if (expected.empty() && installHasGameFiles(installAbs)) {
        return true;
    }
    message = expected.empty()
        ? "下载解压完成，但安装目录为空"
        : "已下载解压，但未找到启动程序: " + expected;
    return false;
}

void CCGSLSteamService::cancelDeploy()
{
    std::shared_ptr<OwnedProcessTree> writers;
    {
        std::lock_guard<std::mutex> lock(m_deployMutex);
        if (!m_deployActive.load() || m_deployFinishing) return;
        m_deployCancelled = true;
        writers = m_deployWriters;
    }
    if (writers) {
        const DWORD stopError = writers->requestStop();
        if (stopError) {
            std::lock_guard<std::mutex> lock(m_deployMutex);
            m_deployCancellationCleanupError = "暂未确认部署进程退出，目录仍受保护。";
        }
    }
    // Only the worker can seal future launches and confirm all local/process
    // writers have finished. Never unregister or recursively delete this path.
    emitDeployProgress(-1.0, "正在取消…已下载文件将保留。");
    emitDeployLog("已请求取消部署，已下载文件将保留。");
}

void CCGSLSteamService::finishDeployment(const std::string& appid, bool ok, std::string message) noexcept
{
    try {
    std::shared_ptr<OwnedProcessTree> writers;
    {
        std::lock_guard<std::mutex> lock(m_deployMutex);
        writers = m_deployWriters;
    }
    // This is after the worker's LAST local file operation. Cancellation alone
    // never reaches this proof, and sealing forbids any later process launch.
    if (writers) writers->seal();
    bool reportedWaiting = false;
    bool reportedUnknown = false;
    for (;;) {
        DWORD treeError = 0;
        const bool ready = !writers || writers->releaseReady(treeError);
        bool released = false;
        if (ready) {
            std::lock_guard<std::mutex> lock(m_deployMutex);
            released = m_deployReservation.releaseAfterQuiescence(true);
            if (released) {
                m_deployWriters.reset();
                m_deployCancellationCleanupError.clear();
            }
        }
        if (released) break;
        if (!reportedWaiting || (treeError && !reportedUnknown)) {
            reportedWaiting = true;
            if (treeError) reportedUnknown = true;
            const std::string status = treeError
                ? "无法确认安装已结束，服务器暂时被占用。文件已保留。"
                : "暂未确认部署进程退出，目录仍受保护。";
            {
                std::lock_guard<std::mutex> lock(m_deployMutex);
                m_deployCancellationCleanupError = status;
            }
            emitDeployProgress(-1.0, treeError ? status : (m_deployCancelled.load()
                ? "正在取消…等待部署进程退出。" : "正在等待部署进程退出，目录仍受保护。"));
            if (treeError) CCGSL_LOG_ERROR("Steam deploy confirmation WinError=" + std::to_string(treeError));
            emitDeployLog("尚未确认所有部署写入者已退出，保留目录占用和已下载文件。");
        }
        // No automatic retry, cleanup or additional process termination here.
        // A failed/unknown query keeps the exact target reserved and UI busy.
        if (writers && !ready) {
            DWORD confirmationError = 0;
            if (!writers->waitQuiescent(1000, confirmationError)) Sleep(250);
        } else {
            Sleep(1000);
        }
    }
    emitDeployFinished(appid, ok, std::move(message));
    } catch (...) {
        // The strong member tree and reservation survive any diagnostic/query
        // exception. Never report completion or clear busy without proof.
        try { CCGSL_LOG_ERROR("部署收尾状态无法确认，目录占用和已下载文件已保留。"); }
        catch (...) {}
    }
}

bool CCGSLSteamService::deploying() const
{
    return m_deployActive;
}

void CCGSLSteamService::lookupAppidName(const std::string &appid)
{
    const std::string url = "https://store.steampowered.com/api/appdetails?appids=" + appid;
    runDetached([this, appid, url]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        std::string name;
        try {
            winrt::Windows::Web::Http::HttpClient client;
            client.DefaultRequestHeaders().UserAgent().TryParseAdd(kUserAgent);
            winrt::Windows::Foundation::Uri uri(utf8ToWide(url));
            const auto response = client.GetAsync(uri).get();
            if (response.IsSuccessStatusCode()) {
                const winrt::hstring bodyH = response.Content().ReadAsStringAsync().get();
                const json data = json::parse(winrt::to_string(bodyH));
                const json app = ccgsl::jget(data, appid.c_str(), json::object());
                if (app.is_object() && ccgsl::jget(app, "success", false)) {
                    const json d = ccgsl::jget(app, "data", json::object());
                    if (d.is_object()) {
                        name = ccgsl::jget(d, "name", std::string());
                    }
                }
            }
        } catch (...) {
        }
        emitAppidName(appid, name);
    });
}

json CCGSLSteamService::games() const
{
    return CCGSLSteamEgg::games();
}

json CCGSLSteamService::steamServers() const
{
    return CCGSLSteamServerRegistry::instance().steamServers();
}

std::string CCGSLSteamService::registerSteamServer(
    const json& server, const ServerInstanceToken& expectedInstance,
    ServerInstanceToken* registeredInstance)
{
    return CCGSLSteamServerRegistry::instance().registerSteamServer(
        server, expectedInstance, registeredInstance);
}

std::string CCGSLSteamService::updateSteamServer(
    int globalIndex, const json& server, const std::string& expectedName,
    const ServerInstanceToken& expectedInstance)
{
    return CCGSLSteamServerRegistry::instance().updateSteamServer(
        globalIndex, server, expectedName, expectedInstance);
}

std::string CCGSLSteamService::removeSteamServer(
    int globalIndex, const std::string& expectedName, const ServerInstanceToken& expectedInstance)
{
    return CCGSLSteamServerRegistry::instance().removeSteamServer(
        globalIndex, expectedName, expectedInstance);
}

std::string CCGSLSteamService::updateSteamServerIcon(
    const std::string& name, const std::string& icon, const ServerInstanceToken& expectedInstance)
{
    return CCGSLSteamServerRegistry::instance().updateSteamServerIcon(name, icon, expectedInstance);
}

std::string CCGSLSteamService::deployCancellationCleanupError()
{
    std::lock_guard<std::mutex> lock(m_deployMutex);
    return m_deployCancellationCleanupError;
}

json CCGSLSteamService::buildSteamServer(const json &game, const std::string &serverName,
                                         const json &varValues) const
{
    return CCGSLSteamServerRegistry::instance().buildSteamServer(game, serverName, varValues);
}

json CCGSLSteamService::buildSteamServerFromAppid(const std::string &appid,
                                                  const std::string &name,
                                                  json &choices, const std::string &gameKey) const
{
    choices = json::array();
    try {
        const json catalog = games();
        std::vector<const json*> matches;
        if (catalog.is_array()) {
            for (const auto& game : catalog) {
                if (jsonString(game, "appid") == appid
                    && (gameKey.empty() || jsonString(game, "key") == gameKey)) {
                    matches.push_back(&game);
                }
            }
        }
        if (matches.size() > 1) {
            for (const auto* game : matches) {
                const auto key = jsonString(*game, "key");
                auto displayName = jsonString(*game, "name_cn");
                if (displayName.empty()) {
                    displayName = jsonString(*game, "name_en");
                }
                choices.push_back({{"game_key", key}, {"name", displayName.empty() ? key : displayName}});
            }
            return json::object();
        }
        if (!matches.empty()) {
            return buildSteamServer(*matches.front(), name);
        }
        if (gameKey.empty()) {
            return buildSteamServer(json{{"key", "appid-" + appid}, {"appid", appid}}, name);
        }
    } catch (...) {
        choices = json::array();
    }
    return json::object();
}

std::string CCGSLSteamService::localIconPath(const std::string &appid, const std::string &key) const
{
    return CCGSLSteamServerRegistry::instance().localIconPath(appid, key);
}

bool CCGSLSteamService::downloadSteamGridDbIcon(const std::string &appid, const std::string &serverName)
{
    if (appid.empty() || serverName.empty()) {
        return false;
    }
    const std::string apiKey = trim(CCGSLConfigManager::instance().value("Steam", "steamGridDbApiKey", ""));
    if (apiKey.empty()) {
        CCGSL_LOG_INFO("未配置 SteamGridDB API Key，改用 Steam CDN 图标 (AppID " + appid + ")");
        return downloadSteamCdnIcon(appid, serverName);
    }
    try {
        winrt::Windows::Web::Http::HttpClient client;
        // 1. Query the icon URL (SteamGridDB API v2, Bearer auth).
        winrt::Windows::Foundation::Uri queryUri(
            utf8ToWide("https://www.steamgriddb.com/api/v2/icons/steam/" + appid));
        winrt::Windows::Web::Http::HttpRequestMessage req(
            winrt::Windows::Web::Http::HttpMethod::Get(), queryUri);
        req.Headers().Append(L"Authorization", utf8ToWide("Bearer " + apiKey));
        const auto resp = client.SendRequestAsync(req).get();
        if (!resp.IsSuccessStatusCode()) {
            CCGSL_LOG_WARNING("SteamGridDB 查询图标失败 (AppID " + appid + "): HTTP "
                              + std::to_string(static_cast<int>(resp.StatusCode())));
            return downloadSteamCdnIcon(appid, serverName);
        }
        const std::string body = winrt::to_string(resp.Content().ReadAsStringAsync().get());
        const json data = json::parse(body);
        const json items = data.value("data", json::array());
        if (!items.is_array() || items.empty()) {
            CCGSL_LOG_INFO("SteamGridDB 未找到图标 (AppID " + appid + ")，改用 Steam CDN");
            return downloadSteamCdnIcon(appid, serverName);
        }
        const std::string imageUrl = items[0].value("url", items[0].value("thumb", ""));
        if (imageUrl.empty()) {
            return downloadSteamCdnIcon(appid, serverName);
        }
        // 2. Download the image bytes.
        winrt::Windows::Foundation::Uri imageUri(utf8ToWide(imageUrl));
        const auto imageResp = client.GetAsync(imageUri).get();
        if (!imageResp.IsSuccessStatusCode()) {
            CCGSL_LOG_WARNING("SteamGridDB 图标下载失败 (AppID " + appid + ")，改用 Steam CDN");
            return downloadSteamCdnIcon(appid, serverName);
        }
        const auto buffer = imageResp.Content().ReadAsBufferAsync().get();
        std::string bytes(buffer.Length(), '\0');
        if (buffer.Length() > 0) {
            memcpy(bytes.data(), buffer.data(), buffer.Length());
        }
        // 3. Save into the server directory (steam_<appid>.jpg).
        const std::string target = ccgsl::serverRootDir() + "/" + serverName + "/steam_" + appid + ".jpg";
        if (!writeBytesFile(target, bytes)) {
            CCGSL_LOG_WARNING("SteamGridDB 图标写入失败 (AppID " + appid + ")");
            return false;
        }
        return true;
    } catch (const std::exception &e) {
        CCGSL_LOG_WARNING("下载 SteamGridDB 图标失败 (AppID " + appid + "): " + e.what());
        return downloadSteamCdnIcon(appid, serverName);
    } catch (...) {
        CCGSL_LOG_WARNING("下载 SteamGridDB 图标失败 (AppID " + appid + ")");
        return downloadSteamCdnIcon(appid, serverName);
    }
}

bool CCGSLSteamService::downloadSteamCdnIcon(const std::string &appid,
                                             const std::string &serverName)
{
    // Steam 官方 CDN: 用客户端 AppID(优先)/服务器 AppID 取 header 图。
    // https://cdn.cloudflare.steamstatic.com/steam/apps/<appid>/header.jpg
    const std::string target = ccgsl::serverRootDir() + "/" + serverName + "/steam_" + appid + ".jpg";
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(kUserAgent);
        std::vector<std::string> urls = {
            "https://cdn.cloudflare.steamstatic.com/steam/apps/" + appid + "/header.jpg",
            "https://cdn.cloudflare.steamstatic.com/steam/apps/" + appid + "/library_600x900_2x.jpg",
        };
        for (const auto &u : urls) {
            try {
                winrt::Windows::Foundation::Uri uri(utf8ToWide(u));
                const auto resp = client.GetAsync(uri).get();
                if (!resp.IsSuccessStatusCode()) {
                    continue;
                }
                const auto buffer = resp.Content().ReadAsBufferAsync().get();
                std::string bytes(buffer.Length(), '\0');
                if (buffer.Length() > 0) {
                    memcpy(bytes.data(), buffer.data(), buffer.Length());
                }
                if (!bytes.empty() && writeBytesFile(target, bytes)) {
                    CCGSL_LOG_INFO("Steam CDN 图标已保存 (AppID " + appid + "): " + u);
                    return true;
                }
            } catch (...) {
                continue;
            }
        }
    } catch (...) {
    }
    CCGSL_LOG_WARNING("Steam CDN 图标获取失败 (AppID " + appid + ")");
    return false;
}

} // namespace ccgsl


