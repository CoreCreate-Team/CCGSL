/*
 * CCGSL - CoreCreateGameServerLauncher
 * SteamCMD 本体:定位安装目录 / 判定是否已安装 / 自更新 / 完整安装 / 取消安装。
 *
 * F-298/F-316:由 core/CCGSLSteamService.cpp(251 行)按变更轴机械拆分而来 ——
 * 实现逐字节搬移,类声明头 core/CCGSLSteamService.h 未改动。
 */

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
#include "CCGSLSteamEgg.h"
#include "CCGSLSteamServerRegistry.h"
#include "CCGSLThreading.h"
#include "CCGSLZipUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <regex>
#include <thread>

namespace ccgsl {

#include "CCGSLSteamServiceDetail.h"

namespace {

constexpr char kSteamcmdIncompleteFile[] = ".ccgsl-install-incomplete";

std::string steamcmdInstallMarker(const std::string& directory)
{
    return directory + "/" + kSteamcmdIncompleteFile;
}

bool steamcmdPayloadPresent(const std::string& directory)
{
    // The Valve bootstrap ZIP contains steamcmd.exe; its updated Windows payload
    // also has the Steam client DLL. A manual install needs no CCGSL marker.
    std::error_code ec;
    const auto exeSize = std::filesystem::file_size(fsPath(directory + "/steamcmd.exe"), ec);
    if (ec || exeSize == 0) return false;
    const auto clientSize = std::filesystem::file_size(fsPath(directory + "/steamclient.dll"), ec);
    return !ec && clientSize != 0;
}

}

std::string CCGSLSteamService::steamcmdDir() const
{
    const std::string custom = CCGSLConfigManager::instance().value("Steam", "steamCmdPath");
    return custom.empty() ? "CCGSL/SteamCMD" : custom;
}

bool CCGSLSteamService::isInstalled() const
{
    return steamcmdReady(steamcmdDir());
}

bool CCGSLSteamService::steamcmdReady(const std::string& directory) const
{
    if (m_installActive) return false;
    std::error_code ec;
    const auto marker = std::filesystem::symlink_status(fsPath(steamcmdInstallMarker(directory)), ec);
    if (marker.type() != std::filesystem::file_type::not_found) return false;
    return steamcmdPayloadPresent(directory) && !m_installActive;
}

SteamcmdInstallProgress CCGSLSteamService::steamcmdInstallProgress() const
{
    std::lock_guard lock(m_installProgressMutex);
    return m_installActive ? m_installProgress : SteamcmdInstallProgress{};
}

void CCGSLSteamService::setSteamcmdInstallProgressCallback(std::function<void()> cb)
{
    std::lock_guard lock(m_installProgressMutex);
    m_installProgressCb = std::move(cb);
}

void CCGSLSteamService::setSteamcmdInstalledCallback(std::function<void(bool, const std::string &)> cb)
{
    std::lock_guard lock(m_installProgressMutex);
    m_installedCb = std::move(cb);
}

void CCGSLSteamService::emitInstallProgress(SteamcmdInstallProgress progress)
{
    try {
        std::function<void()> callback;
        {
            std::lock_guard lock(m_installProgressMutex);
            m_installProgress = progress;
            callback = m_installProgressCb;
        }
        if (callback) callback();
    } catch (...) {
        CCGSL_LOG_WARNING("SteamCMD progress observer failed.");
    }
}

void CCGSLSteamService::emitInstalled(bool ok, const std::string &message)
{
    try {
        std::function<void(bool, const std::string &)> callback;
        {
            std::lock_guard lock(m_installProgressMutex);
            callback = m_installedCb;
        }
        if (callback) callback(ok, message);
    } catch (...) {
        CCGSL_LOG_WARNING("SteamCMD completion observer failed.");
    }
}

bool CCGSLSteamService::installSteamCmd()
{
    {
        std::lock_guard lock(m_deployMutex);
        if (m_installActive || m_deployActive) return false;
        m_cancelInstall = false;
        std::lock_guard progressLock(m_installProgressMutex);
        m_installProgress = {SteamcmdInstallStage::Downloading};
        m_installActive = true;
    }
    try {
        const std::string targetDir = steamcmdDir();
        const std::string zipPath = targetDir + "/.ccgsl-steamcmd-download-"
            + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()) + ".zip";
        runDetached([this, targetDir, zipPath]() {
            std::string error;
            try {
                error = installSteamCmdFiles(targetDir, zipPath);
            } catch (const std::exception& e) {
                error = e.what();
            } catch (...) {
                error = "安装 SteamCMD 时出现异常。";
            }
            m_installActive = false;
            emitInstalled(error.empty(), error);
        });
    } catch (...) {
        m_installActive = false;
        emitInstalled(false, "无法启动 SteamCMD 安装任务。");
        return false;
    }
    return true;
}

std::string CCGSLSteamService::installSteamCmdFiles(const std::string& targetDir,
                                                   const std::string& zipPath)
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    std::error_code ec;
    std::filesystem::create_directories(fsPath(targetDir), ec);
    if (ec) return "无法创建 SteamCMD 安装目录。";

    // This is a private per-attempt archive, never a user's existing steamcmd.zip.
    struct DownloadArchive {
        std::filesystem::path path;
        ~DownloadArchive() {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
    } archive{fsPath(zipPath)};

    {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(kUserAgent);
        winrt::Windows::Foundation::Uri uri(utf8ToWide(kSteamcmdUrl));
        const auto response = client.GetAsync(uri).get();
        if (!response.IsSuccessStatusCode()) {
            return "HTTP " + std::to_string(static_cast<int>(response.StatusCode()));
        }

        FILE* rawFile = nullptr;
        if (_wfopen_s(&rawFile, fsPath(zipPath).c_str(), L"wb") != 0 || rawFile == nullptr) {
            return "无法写入 " + zipPath;
        }
        const std::unique_ptr<FILE, decltype(&fclose)> file(rawFile, fclose);
        const auto stream = response.Content().ReadAsInputStreamAsync().get();
        const auto length = response.Content().Headers().ContentLength();
        const int64_t total = length ? static_cast<int64_t>(length.Value()) : -1;
        int64_t received = 0;
        winrt::Windows::Storage::Streams::Buffer buffer(64 * 1024);
        while (!m_cancelInstall) {
            const auto read = stream.ReadAsync(
                buffer, buffer.Capacity(),
                winrt::Windows::Storage::Streams::InputStreamOptions::None).get();
            if (read.Length() == 0) break;
            if (fwrite(read.data(), 1, read.Length(), file.get()) != read.Length()) {
                return "无法写入 " + zipPath;
            }
            received += read.Length();
            emitInstallProgress({SteamcmdInstallStage::Downloading, received, total});
        }
        if (m_cancelInstall) return "用户取消";
        if (fflush(file.get()) != 0) return "无法写入 " + zipPath;
    }

    emitInstallProgress({SteamcmdInstallStage::Extracting});
    const std::string tempDir = zipPath + ".unpacked";
    if (!std::filesystem::create_directory(fsPath(tempDir), ec)) {
        return "无法创建 SteamCMD 解压目录。";
    }
    const ZipExtractResult unpacked = extractZip(
        zipPath, tempDir, false, [this] { return m_cancelInstall.load(); });
    if (m_cancelInstall) return "用户取消";
    if (!unpacked.ok) return "SteamCMD 解压失败：" + unpacked.error;
    return finishSteamCmdInstall(targetDir, tempDir);
}

std::string CCGSLSteamService::finishSteamCmdInstall(const std::string& targetDir,
                                                    const std::string& tempDir)
{
    // Once files can change, keep the incomplete state across exits and retries.
    // A download/extraction failure above leaves an earlier installation alone.
    const std::string marker = steamcmdInstallMarker(targetDir);
    if (!writeFile(marker, "SteamCMD self-update pending\n")) {
        return "无法保存 SteamCMD 安装状态。";
    }
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(fsPath(tempDir))) {
        const auto filename = fsFileNameUtf8(entry.path());
        if (toLower(filename) == kSteamcmdIncompleteFile) {
            return "SteamCMD 安装包包含保留文件。";
        }
        const auto destination = fsPath(targetDir + "/" + filename);
        if (!entry.is_directory()) {
            std::filesystem::remove(destination, ec);
            if (ec) return "无法替换 SteamCMD 文件。";
        }
        std::filesystem::rename(entry.path(), destination, ec);
        if (ec) return "无法移动 SteamCMD 安装文件。";
    }
    std::filesystem::remove(fsPath(tempDir), ec);

    if (m_cancelInstall) return "用户取消";
    std::string updateError;
    emitInstallProgress({SteamcmdInstallStage::Updating});
    if (!runSteamcmdSelfUpdate(targetDir, updateError, nullptr,
                              [this] { return m_cancelInstall.load(); })) {
        return updateError.empty() ? "SteamCMD 自更新失败。" : updateError;
    }
    if (m_cancelInstall) return "用户取消";
    emitInstallProgress({SteamcmdInstallStage::Finalizing});
    if (!steamcmdPayloadPresent(targetDir)) return "SteamCMD 自更新后的运行文件不完整。";
    std::filesystem::remove(fsPath(marker), ec);
    return ec ? "无法清除 SteamCMD 安装状态。" : std::string();
}

void CCGSLSteamService::cancelInstallSteamCmd()
{
    m_cancelInstall = true;
}
}
