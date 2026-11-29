#include "pch.h"
#include "CCGSLAddonCatalog.h"
#include "CCGSLCloudUpload.h"
#include "CCGSLCommon.h"
#include "CCGSLCurseForgeKey.h"
#include "CCGSLHttpDownload.h"

#include <chrono>
#include <map>
#include <thread>
#include <winrt/Windows.Web.Http.Filters.h>

namespace ccgsl {
namespace {

using addonplan::checkCancel;

template<class Async>
auto awaitMetadata(const Async& operation, const std::function<bool()>& cancelled)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (operation.Status() == winrt::Windows::Foundation::AsyncStatus::Started) {
        if (cancelled && cancelled()) {
            operation.Cancel();
            throw std::runtime_error("已取消安装。");
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            operation.Cancel();
            throw std::runtime_error("读取发布平台超时，请重试。");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return operation.GetResults();
}

class LocalJars {
public:
    explicit LocalJars(const std::function<bool()>& cancelled) : cancelled_(cancelled) {}

    bool any(const std::filesystem::path& directory) { return !entries(directory).empty(); }

    addonplan::LocalMatch match(const AddonInstallFile& f)
    {
        addonplan::LocalMatch found;
        auto& files = entries(f.directory);
        const auto range = files.equal_range(f.size);
        for (auto it = range.first; it != range.second; ++it) {
            auto& jar = it->second;
            checkCancel(cancelled_);
            const bool sha256 = !f.sha256.empty();
            auto& digest = sha256 ? jar.sha256 : jar.sha1;
            if (digest.empty()) {
                digest = sha256 ? fileSha256Hex(fsPathUtf8(jar.path)) : fileSha1(fsPathUtf8(jar.path));
                if (digest.empty()) throw std::runtime_error("无法校验服务器中已有的 JAR 文件。");
            }
            if (digest == (sha256 ? f.sha256 : f.sha1)) {
                if (!found.fileName.empty()) throw std::runtime_error("服务器内存在多份相同的 " + f.fileName + "，请先处理重复文件。");
                found = {fsPathUtf8(jar.path.filename()), jar.disabled};
            }
        }
        return found;
    }

private:
    struct Jar {
        std::filesystem::path path;
        bool disabled;
        std::string sha1, sha256;
    };
    using JarsBySize = std::multimap<std::uint64_t, Jar>;
    const std::function<bool()>& cancelled_;
    std::map<std::filesystem::path, JarsBySize> directories_;

    JarsBySize& entries(const std::filesystem::path& dir)
    {
        if (const auto it = directories_.find(dir); it != directories_.end()) return it->second;
        const auto attr = GetFileAttributesW(dir.c_str());
        JarsBySize result;
        if (attr == INVALID_FILE_ATTRIBUTES) {
            const auto err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND) throw std::runtime_error("无法读取服务器的模组或插件目录。");
        } else {
            if ((attr & FILE_ATTRIBUTE_REPARSE_POINT) || !(attr & FILE_ATTRIBUTE_DIRECTORY))
                throw std::runtime_error("服务器的模组或插件目录不是普通文件夹。");
            for (const auto& entry : std::filesystem::directory_iterator(dir)) {
                checkCancel(cancelled_);
                const auto name = toLower(fsPathUtf8(entry.path().filename()));
                const bool disabled = endsWith(name, ".jar.lock");
                if (!disabled && !endsWith(name, ".jar")) continue;
                const auto flags = GetFileAttributesW(entry.path().c_str());
                if (flags == INVALID_FILE_ATTRIBUTES || (flags & FILE_ATTRIBUTE_REPARSE_POINT))
                    throw std::runtime_error("服务器中存在无法安全校验的 JAR 文件。");
                if (flags & FILE_ATTRIBUTE_DIRECTORY) continue;
                result.emplace(entry.file_size(), Jar{entry.path(), disabled, {}, {}});
            }
        }
        return directories_.emplace(dir, std::move(result)).first->second;
    }
};

class PublisherHttpError : public std::runtime_error {
public:
    explicit PublisherHttpError(int statusCode)
        : std::runtime_error("发布平台请求失败（HTTP " + std::to_string(statusCode) + "）。"), status(statusCode) {}
    const int status;
};

addonplan::ReadJson publisherReader(const std::function<bool()>& cancelled)
{
    using namespace winrt::Windows::Web::Http;
    Filters::HttpBaseProtocolFilter filter;
    filter.AllowAutoRedirect(false);
    HttpClient client(filter);
    client.DefaultRequestHeaders().UserAgent().TryParseAdd(kHttpUserAgent);
    return [client, cancelled](const std::string& url, bool officialCf) -> json {
        checkCancel(cancelled);
        try {
            HttpRequestMessage msg(HttpMethod::Get(), winrt::Windows::Foundation::Uri(utf8ToWide(url)));
            if (officialCf) {
                const auto key = curseForgeApiKey();
                if (key.empty()) throw std::runtime_error("CurseForge API 暂不可用，请开启镜像后重试。");
                msg.Headers().Append(L"x-api-key", utf8ToWide(key));
            }
            const auto response = awaitMetadata(client.SendRequestAsync(msg), cancelled);
            if (!response.IsSuccessStatusCode())
                throw PublisherHttpError(static_cast<int>(response.StatusCode()));
            auto body = awaitMetadata(response.Content().ReadAsStringAsync(), cancelled);
            auto value = json::parse(winrt::to_string(body), nullptr, false);
            if (value.is_discarded()) throw std::runtime_error("发布平台返回了无效的数据。");
            return value;
        } catch (const winrt::hresult_error&) {
            throw std::runtime_error("无法连接发布平台，请检查网络后重试。");
        }
    };
}

} // namespace

std::vector<std::pair<std::string, std::string>> listAddonVersions(
    const AddonInstallRequest& request, bool mirror, const std::function<bool()>& cancelled)
{
    addonplan::Catalog catalog(mirror, publisherReader(cancelled),
        {[](const auto&) { return false; }, [](const auto&) { return addonplan::LocalMatch{}; }}, cancelled);
    std::vector<std::pair<std::string, std::string>> options;
    try {
        for (const auto& release : catalog.versions(request)) {
            if (release.compatible && !release.file.url.empty())
                options.emplace_back(release.file.versionId,
                                     release.versionLabel.empty() ? release.file.fileName : release.versionLabel);
        }
    } catch (const PublisherHttpError& error) {
        // MCIM returns 404 for combinations with no files.
        if (error.status != 404) throw;
    }
    return options;
}

AddonInstallPlan resolveAddonInstallPlan(const std::vector<AddonInstallRequest>& roots,
                                        bool mirror, const std::function<bool()>& cancelled)
{
    try {
        LocalJars local(cancelled);
        addonplan::Catalog catalog(mirror, publisherReader(cancelled),
            {[&](const auto& dir) { return local.any(dir); },
             [&](const auto& file) { return local.match(file); }}, cancelled);
        return addonplan::resolve(roots, catalog, cancelled);
    } catch (const std::exception&) {
        return {{}, "无法检查服务器文件或连接发布平台，请检查目录和网络后重试。"};
    }
}

} // namespace ccgsl
