#include "pch.h"
#include "ui/Pages/ModInstallQueue.h"
#include "ui/Pages/ModPageVersionDetect.h"
#include "core/CCGSLCloudUpload.h"
#include "core/CCGSLAddonIdentity.h"
#include "core/CCGSLCloudInit.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLHttpDownload.h"

#include <objbase.h>
#include <algorithm>
#include <filesystem>
#include <system_error>

namespace ccgsl::ui {
namespace {
namespace fs = std::filesystem;

bool ordinaryDirectory(const fs::path& path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)
        && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

bool matchesRelease(const fs::path& path, const AddonInstallFile& file)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return false;
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || !size || (file.size && file.size != size)) return false;
    const auto name = wideToUtf8(path.wstring());
    if (!file.sha256.empty()) return fileSha256Hex(name) == file.sha256;
    return !file.sha1.empty() && fileSha1(name) == file.sha1;
}

std::string mirrorUrl(const std::string& url)
{
    for (const std::string host : { "https://cdn.modrinth.com/", "https://edge.forgecdn.net/",
                                    "https://mediafilez.forgecdn.net/" }) {
        if (url.compare(0, host.size(), host) == 0)
            return "https://mod.mcimirror.top/" + url.substr(host.size());
    }
    return {};
}

// The staging folder is on the server volume so that publication can use a non-replacing rename.
struct StagingFiles {
    fs::path directory;
    std::vector<fs::path> files;

    bool create(const fs::path& root)
    {
        GUID guid{};
        if (FAILED(CoCreateGuid(&guid))) return false;
        wchar_t unique[40]{};
        if (!StringFromGUID2(guid, unique, 40)) return false;
        auto path = root / (std::wstring(L".ccgsl-install-") + unique);
        std::error_code ec;
        if (!fs::create_directory(path, ec)) return false;
        directory = std::move(path);
        return true;
    }

    ~StagingFiles()
    {
        if (directory.empty() || !ordinaryDirectory(directory)) return;
        std::error_code ignored;
        for (const auto& file : files) fs::remove(file, ignored);
        fs::remove(directory, ignored);
    }
};

bool downloadRelease(const AddonInstallFile& file, const fs::path& stage, bool mirror,
                     const std::function<bool()>& cancelled, std::string& error)
{
    HttpFileSpec spec;
    spec.target = wideToUtf8(stage.wstring());
    spec.cancel = cancelled;
    spec.retries = 2;
    const auto accelerated = mirror ? mirrorUrl(file.url) : std::string{};
    for (const auto& url : {accelerated, file.url}) {
        if (url.empty()) continue;
        if (cancelled()) return false;
        spec.url = url;
        if (httpDownloadFile(spec, &error)) {
            if (matchesRelease(stage, file)) {
                error.clear();
                return true;
            }
            error = "文件与发布平台提供的校验值不一致。";
        }
    }
    return false;
}

bool allowedDirectory(const fs::path& directory, const fs::path& root,
                      const std::vector<AddonInstallRequest>& requests)
{
    const auto leaf = directory.filename();
    return directory.lexically_normal() == (root / leaf).lexically_normal()
        && (leaf == L"mods" || leaf == L"plugins")
        && std::any_of(requests.begin(), requests.end(),
            [&](const auto& request) { return directory == request.directory; });
}
} // namespace

ModQueueResult installModQueue(const std::string& serverName, const ServerInstanceToken& owner,
    const fs::path& root, const std::vector<AddonInstallRequest>& requests, bool mirror,
    const std::function<bool()>& cancelled, const ModQueueProgress& progress)
{
    ModQueueResult result;
    auto& manager = CCGSLServerManager::instance();
    auto reservation = manager.reserveDeploymentWriter(serverName, owner, wideToUtf8(root.wstring()), result.error);
    if (!reservation) return result;
    struct FinishWriter {
        DeploymentWriterReservation& writer;
        ~FinishWriter() { writer.releaseAfterQuiescence(true); }
    } finish{reservation};
    // No asynchronous IO survives the blocking worker or these local temporary files.
    auto plan = resolveAddonInstallPlan(requests, mirror, cancelled);
    if (!plan.error.empty()) {
        result.error = std::move(plan.error);
        return result;
    }
    if (plan.files.empty()) {
        result.error = "未找到可安装的文件。";
        return result;
    }

    StagingFiles stage;
    std::vector<fs::path> staged(plan.files.size());
    for (size_t i = 0; i < plan.files.size(); ++i) {
        if (cancelled()) { result.error = "已取消安装。"; return result; }
        const auto& file = plan.files[i];
        const auto name = fs::path(utf8ToWide(file.fileName));
        if (!allowedDirectory(file.directory, root, requests) || name.empty() ||
            name != name.filename() || toLower(wideToUtf8(name.extension().wstring())) != ".jar" ||
            !cloud::cloudInitSafeFileName(file.fileName)) {
            result.error = "发布文件的名称或目标目录无效。";
            return result;
        }
        std::error_code ec;
        if (fs::exists(file.directory, ec) && !ordinaryDirectory(file.directory)) {
            result.error = "目标不是普通的模组或插件文件夹。";
            return result;
        }
        if (file.installed) continue;
        progress((file.dependency ? "正在下载依赖项 · " : "正在下载 · ") + file.fileName, i, plan.files.size());
        if (stage.directory.empty() && !stage.create(root)) {
            result.error = "无法创建下载暂存目录，请检查服务器文件夹权限。";
            return result;
        }
        staged[i] = stage.directory / (std::to_wstring(i) + L".part");
        stage.files.push_back(staged[i]);
        if (!downloadRelease(file, staged[i], mirror, cancelled, result.error)) {
            result.error = cancelled() ? "已取消安装。" : file.fileName + " · " + result.error;
            return result;
        }
    }

    // Publish only after all downloads verified. A retry rechecks installed files from disk.
    progress("正在安装到服务器…", plan.files.size(), plan.files.size());
    auto lease = manager.acquireServerInstance(serverName, owner);
    if (!lease) { result.error = "服务器已变更，请重新选择。"; return result; }
    const auto current = resolveModInstallTarget(serverName);
    if (!current.error.empty() || fs::path(utf8ToWide(current.root)).lexically_normal() != root.lexically_normal()) {
        result.error = "服务器目录已变更，请重新选择。";
        return result;
    }
    std::vector<fs::path> destinations(plan.files.size());
    std::vector<bool> needed(plan.files.size(), true);
    for (size_t i = 0; i < plan.files.size(); ++i) {
        if (cancelled()) { result.error = "已取消安装。"; return result; }
        const auto& file = plan.files[i];
        std::wstring pathError;
        auto& destination = destinations[i];
        destination = prepareModInstallFile(file.directory, file.fileName, pathError);
        if (destination.empty() || !ordinaryDirectory(file.directory)) {
            result.error = pathError.empty() ? "目标文件夹已变更。" : wideToUtf8(pathError);
            return result;
        }
        if (file.installed || GetFileAttributesW(destination.c_str()) != INVALID_FILE_ATTRIBUTES) {
            if (!matchesRelease(destination, file)) {
                result.error = file.fileName + " 已存在其他版本或已被改动，请检查后重试。";
                return result;
            }
            needed[i] = false;
            ++result.present;
            continue;
        }
        // Different hosts may publish the same physical JAR to the same target name.
        for (size_t j = 0; j < i; ++j) {
            if (!needed[j] || CompareStringOrdinal(destination.c_str(), -1, destinations[j].c_str(),
                                                   -1, TRUE) != CSTR_EQUAL) continue;
            if (!matchesRelease(staged[j], file)) {
                result.error = file.fileName + " 对应两个不同的文件，请调整安装队列。";
                return result;
            }
            needed[i] = false;
            break;
        }
    }
    result.error = checkAddonIdentities(plan.files, staged, needed, result.present, cancelled);
    if (!result.error.empty()) return result;
    if (cancelled()) { result.error = "已取消安装。"; return result; }
    // Each rename publishes a verified JAR without overwriting. Finish this short commit even
    // if cancellation arrives mid-batch; an external IO failure keeps only complete files.
    for (size_t i = 0; i < plan.files.size(); ++i) {
        if (!needed[i]) continue;
        const auto& file = plan.files[i];
        if (!MoveFileExW(staged[i].c_str(), destinations[i].c_str(), MOVEFILE_WRITE_THROUGH)) {
            result.error = file.fileName + " 未能写入，请检查文件夹权限或同名文件后重试。";
            return result;
        }
        ++result.added;
        if (file.dependency) ++result.dependenciesAdded;
    }
    return result;
}
} // namespace ccgsl::ui
