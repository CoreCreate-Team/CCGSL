#include "pch.h"
#include "CCGSLCloudProvision.h"
#include "CCGSLCloudProvisionPolicy.h"
#include "CCGSLCloudProvisionFlow.h"

#include "CCGSLChildProcess.h"
#include "CCGSLCommon.h"
#include "CCGSLCoreMirrors.h"
#include "CCGSLFileUtils.h"
#include "CCGSLForgeInstaller.h"
#include "CCGSLQuiltDistribution.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerProcess.h"
#include "CCGSLZipUtils.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Filters.h>

#include <chrono>
#include <climits>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <regex>
#include <set>
#include <thread>

namespace ccgsl::cloud {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
std::mutex gProvisionMutex;
std::set<std::string> gProvisioning;
std::atomic<unsigned long long> gSequence{0};
thread_local CloudProvisionTestProvider gTestProvider;

bool stopped(const std::atomic<bool>* cancel) { return cancel && cancel->load(); }

// AppBus workers are ordinary std::threads. Own exactly one apartment reference
// for this call, including when the caller already initialized MTA (S_FALSE).
// A UI/STA caller is rejected instead of changing its apartment model.
class ProvisionApartment {
public:
    ProvisionApartment() noexcept {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            m_initialized = true;
        } catch (...) {
        }
    }
    ~ProvisionApartment() { if (m_initialized) winrt::uninit_apartment(); }
    bool initialized() const { return m_initialized; }
    ProvisionApartment(const ProvisionApartment&) = delete;
    ProvisionApartment& operator=(const ProvisionApartment&) = delete;
private:
    bool m_initialized = false;
};

class ProvisionGuard {
public:
    explicit ProvisionGuard(std::string name) : m_name(std::move(name)) {
        std::lock_guard<std::mutex> lock(gProvisionMutex);
        m_acquired = gProvisioning.insert(m_name).second;
    }
    ~ProvisionGuard() {
        if (m_acquired) {
            std::lock_guard<std::mutex> lock(gProvisionMutex);
            gProvisioning.erase(m_name);
        }
    }
    bool acquired() const { return m_acquired; }
private:
    std::string m_name;
    bool m_acquired = false;
};

struct JobDirectory {
    fs::path path;
    ~JobDirectory() {
        // Only this call's freshly-created, private staging directory.
        if (!path.empty()) { std::error_code ec; fs::remove_all(path, ec); }
    }
};

std::string pathUtf8(const fs::path& path) { return wideToUtf8(path.wstring()); }

std::string uniqueToken()
{
    return std::to_string(GetCurrentProcessId()) + "-"
        + std::to_string(std::chrono::system_clock::now().time_since_epoch().count()) + "-"
        + std::to_string(++gSequence);
}

bool reparsePoint(const fs::path& path)
{
    const DWORD flags = GetFileAttributesW(path.c_str());
    return flags != INVALID_FILE_ATTRIBUTES && (flags & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool safeRuntimeTarget(const fs::path& root, const fs::path& file)
{
    std::error_code ec;
    const auto base = fs::absolute(root, ec).lexically_normal();
    if (ec || reparsePoint(base)) return false;
    const auto target = fs::absolute(file, ec).lexically_normal();
    if (ec) return false;
    const auto relative = target.lexically_relative(base);
    if (relative.empty() || relative.is_absolute()) return false;
    for (const auto& part : relative) if (part == L"..") return false;
    fs::path current = base;
    for (const auto& part : relative) {
        current /= part;
        if (reparsePoint(current)) return false;
    }
    return true;
}


void report(const CloudProgress& progress, int pct, const std::string& detail)
{
    if (progress) progress("environment", pct, detail);
}

std::string provisionDiagnosticHost(const std::string& url)
{
    if (!trustedProvisionUrl(url, true)) return "invalid";
    const auto end = url.find_first_of("/?#", 8);
    return url.rfind("https://", 0) == 0 ? url.substr(8, end == std::string::npos ? end : end - 8)
                                        : std::string("invalid");
}

void provisionNetworkFailure(const char* phase, const std::string& host, winrt::hresult code) noexcept
{
    try {
        char value[16]{};
        std::snprintf(value, sizeof(value), "0x%08X", static_cast<unsigned int>(code.value));
        // Fixed phase, validated host, numeric HRESULT only. Never log an
        // exception message, request path, signed query or response body.
        CCGSLLogger::instance().warning(std::string("cloud environment network phase=")
            + phase + " host=" + host + " hresult=" + value);
    } catch (...) {
    }
}

void provisionLocalDeadline(const char* phase, const std::string& host,
                            std::chrono::seconds budget) noexcept
{
    try {
        // Local deadline only: fixed caller phase, validated host and numeric
        // budget. Never an upstream HRESULT, URL/path/query or exception text.
        CCGSLLogger::instance().warning(std::string("cloud environment local deadline phase=")
            + phase + " host=" + host + " budget_seconds=" + std::to_string(budget.count()));
    } catch (...) {
    }
}

template<typename Operation>
bool waitOperation(Operation& op, const std::atomic<bool>* cancel,
                    std::chrono::seconds timeout, std::string& error,
                    const char* phase, const std::string& host,
                    std::chrono::milliseconds pollInterval = std::chrono::milliseconds(100))
{
    const auto deadline = Clock::now() + timeout;
    if (pollInterval.count() <= 0) pollInterval = std::chrono::milliseconds(1);
    for (;;) {
        if (stopped(cancel)) { op.Cancel(); error = "已取消环境准备"; return false; }
        // C++/WinRT wait_for installs Completed every time. Repeating it after
        // a timeout reassigns a single-assignment delegate (0x80000018). Poll
        // IAsyncInfo::Status instead; GetResults is called once by the caller.
        const auto status = op.Status();
        if (status == winrt::Windows::Foundation::AsyncStatus::Completed) return true;
        if (status != winrt::Windows::Foundation::AsyncStatus::Started) {
            if (status == winrt::Windows::Foundation::AsyncStatus::Error)
                provisionNetworkFailure(phase, host, op.ErrorCode());
            error = "下载未完成，请检查网络后重试";
            return false;
        }
        if (Clock::now() >= deadline) {
            op.Cancel(); error = "连接超时，请稍后重试";
            provisionLocalDeadline(phase, host, timeout);
            return false;
        }
        std::this_thread::sleep_for(pollInterval);
    }
}

json catalogRequest(const std::string& url, const json* body,
                    const std::atomic<bool>* cancel, std::string& error)
{
    if (!trustedProvisionUrl(url, true)) { error = "镜像地址无效"; return {}; }
    const auto host = provisionDiagnosticHost(url);
    const char* phase = "catalog-create";
    try {
        using namespace winrt::Windows::Web::Http;
        Filters::HttpBaseProtocolFilter filter;
        filter.AllowAutoRedirect(false);
        HttpClient client(filter);
        HttpRequestMessage request(body ? HttpMethod::Post() : HttpMethod::Get(),
                                   winrt::Windows::Foundation::Uri(utf8ToWide(url)));
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"CCGSL/CloudRestore");
        if (body) request.Content(HttpStringContent(utf8ToWide(body->dump()),
            winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8, L"application/json"));
        phase = "catalog-send";
        auto sent = client.SendRequestAsync(request, HttpCompletionOption::ResponseHeadersRead);
        if (!waitOperation(sent, cancel, std::chrono::seconds(30), error, phase, host)) return {};
        phase = "catalog-result";
        const auto response = sent.GetResults();
        if (!response.IsSuccessStatusCode()) { error = "暂时无法读取镜像列表"; return {}; }
        if (const auto length = response.Content().Headers().ContentLength()) {
            if (length.Value() > 4 * 1024 * 1024) { error = "镜像响应过大"; return {}; }
        }
        phase = "catalog-body";
        auto reading = response.Content().ReadAsStringAsync();
        if (!waitOperation(reading, cancel, std::chrono::seconds(30), error, phase, host)) return {};
        const auto text = winrt::to_string(reading.GetResults());
        if (text.size() > 4 * 1024 * 1024) { error = "镜像响应过大"; return {}; }
        const auto parsed = json::parse(text, nullptr, false);
        if (parsed.is_discarded()) { error = "镜像响应无效"; return {}; }
        return parsed;
    } catch (const winrt::hresult_error& e) {
        provisionNetworkFailure(phase, host, e.code());
        error = stopped(cancel) ? "已取消环境准备" : "连接失败，请检查网络后重试";
        return {};
    } catch (...) {
        error = stopped(cancel) ? "已取消环境准备" : "连接失败，请检查网络后重试";
        return {};
    }
}

// No cache reuse, no unbounded redirects, no TLS exception, no archive URL.
bool downloadArtifact(std::string url, const fs::path& target, long long expectedBytes,
                      const std::string& expectedSha256, const std::atomic<bool>* cancel,
                      const CloudProgress& progress, const std::string& label,
                      std::string& error, bool fabricService = false)
{
    std::string host = provisionDiagnosticHost(url);
    const char* phase = "artifact-create";
    try {
        using namespace winrt::Windows::Web::Http;
        Filters::HttpBaseProtocolFilter filter;
        filter.AllowAutoRedirect(false);
        HttpClient client(filter);
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"CCGSL/CloudRestore");
        for (int redirects = 0; redirects < 4; ++redirects) {
            if (!trustedProvisionUrl(url, fabricService)) { error = "下载地址无效"; return false; }
            host = provisionDiagnosticHost(url);
            HttpRequestMessage request(HttpMethod::Get(),
                winrt::Windows::Foundation::Uri(utf8ToWide(url)));
            phase = "artifact-send";
            auto sent = client.SendRequestAsync(request, HttpCompletionOption::ResponseHeadersRead);
            if (!waitOperation(sent, cancel, std::chrono::seconds(30), error, phase, host)) return false;
            phase = "artifact-result";
            const auto response = sent.GetResults();
            const auto status = static_cast<int>(response.StatusCode());
            if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                const auto next = response.Headers().Location();
                if (!next) { error = "下载跳转无效"; return false; }
                url = winrt::to_string(next.AbsoluteUri());
                continue;
            }
            if (!response.IsSuccessStatusCode()) { error = "下载失败，请稍后重试"; return false; }
            if (const auto length = response.Content().Headers().ContentLength()) {
                if (length.Value() > 8ULL * 1024 * 1024 * 1024
                    || (expectedBytes > 0 && length.Value() != static_cast<uint64_t>(expectedBytes))) {
                    error = "下载文件大小不一致"; return false;
                }
            }
            phase = "artifact-open";
            auto opened = response.Content().ReadAsInputStreamAsync();
            if (!waitOperation(opened, cancel, std::chrono::seconds(30), error, phase, host)) return false;
            const auto stream = opened.GetResults();
            std::ofstream file(target, std::ios::binary | std::ios::trunc);
            if (!file) { error = "无法保存下载文件"; return false; }
            winrt::Windows::Storage::Streams::Buffer buffer(256 * 1024);
            long long received = 0;
            for (;;) {
                phase = "artifact-read";
                auto read = stream.ReadAsync(buffer, buffer.Capacity(),
                    winrt::Windows::Storage::Streams::InputStreamOptions::None);
                if (!waitOperation(read, cancel, std::chrono::seconds(60), error, phase, host,
                                   std::chrono::milliseconds(10))) return false;
                const auto bytes = read.GetResults();
                if (bytes.Length() == 0) break;
                received += bytes.Length();
                if (received > 8LL * 1024 * 1024 * 1024
                    || (expectedBytes > 0 && received > expectedBytes)) {
                    error = "下载文件大小不一致"; return false;
                }
                file.write(reinterpret_cast<const char*>(bytes.data()), bytes.Length());
                if (!file) { error = "保存文件失败，请检查剩余空间"; return false; }
                report(progress, expectedBytes > 0 ? static_cast<int>(received * 100 / expectedBytes) : 0,
                       label);
            }
            file.close();
            if (stopped(cancel)) { error = "已取消环境准备"; return false; }
            if (received == 0 || (expectedBytes > 0 && received != expectedBytes)) {
                error = "下载文件不完整"; return false;
            }
            if (!expectedSha256.empty()
                && fileSha256Hex(pathUtf8(target)) != provisionLower(expectedSha256)) {
                error = "核心校验不一致，请手动选择原版本"; return false;
            }
            return true;
        }
        error = "下载跳转次数过多";
    } catch (const winrt::hresult_error& e) {
        provisionNetworkFailure(phase, host, e.code());
        error = stopped(cancel) ? "已取消环境准备" : "下载失败，请检查网络后重试";
    } catch (...) {
        error = stopped(cancel) ? "已取消环境准备" : "下载失败，请检查网络后重试";
    }
    return false;
}

json coreCatalog(const CloudProvisionRequest& request, const std::atomic<bool>* cancel,
                 std::string& error)
{
    json builds = json::array();
    size_t offset = 0;
    for (size_t page = 0; page < 200 && builds.size() < 5000; ++page) {
        const auto url = coreMirrorsApiBase() + "/types/"
            + provisionType(request.serverType) + "/versions/" + request.minecraftVersion
            + "?offset=" + std::to_string(offset) + "&limit=25";
        const auto response = catalogRequest(url, nullptr, cancel, error);
        if (!error.empty()) return {};
        if (!response.is_object() || !response.contains("builds") || !response["builds"].is_array()) {
            error = "镜像版本列表无效"; return {};
        }
        const auto count = response["builds"].size();
        for (const auto& entry : response["builds"]) builds.push_back(entry);
        offset += count;
        const auto total = response.find("count");
        if (count == 0 || (total != response.end() && total->is_number_integer()
            && total->get<long long>() >= 0 && offset >= static_cast<size_t>(total->get<long long>()))) {
            return json{{"builds", builds}};
        }
    }
    error = "镜像版本列表过大，请手动选择原版本";
    return {};
}

bool fetchCore(const CloudProvisionRequest& request, const fs::path& directory,
               const std::atomic<bool>* cancel, const CloudProgress& progress,
               CloudProvisionArtifact& artifact, fs::path& file, std::string& error,
               const CloudProvisionArtifact* pinnedSource = nullptr)
{
    if (pinnedSource) artifact = *pinnedSource;
    else {
        const auto catalog = coreCatalog(request, cancel, error);
        if (!error.empty() || !chooseProvisionArtifact(catalog, request, artifact, error)) return false;
    }
    file = directory / utf8ToWide(artifact.fileName);
    const auto type = provisionType(request.serverType);
    const bool plain = type != "forge" && type != "neoforge" && type != "fabric" && type != "quilt";
    const auto expectedHash = artifact.sameSourceArtifact && !request.sourceArtifactSha256.empty()
        ? request.sourceArtifactSha256
        : (plain || ((type == "fabric" || artifact.sameOriginalFile) && request.artifactKind == "runtime-jar"))
            && !request.coreSha256.empty() ? request.coreSha256 : artifact.sha256;
    if (plain && request.coreBytes > 0 && artifact.bytes != request.coreBytes) {
        error = "镜像核心与备份记录大小不一致"; return false;
    }
    if (!downloadArtifact(artifact.url, file, artifact.bytes, expectedHash, cancel, progress,
                          "正在下载原版本核心", error)) return false;
    if (!artifact.sha256.empty() && fileSha256Hex(pathUtf8(file)) != artifact.sha256) {
        error = "镜像核心校验失败"; return false;
    }
    if (!artifact.sha1.empty() && fileSha1(pathUtf8(file)) != artifact.sha1) {
        error = "镜像核心校验失败"; return false;
    }
    return true;
}

bool findJavaMirror(int major, std::string& url, long long& bytes,
                    const std::atomic<bool>* cancel, std::string& error)
{
    const auto list = [&](const std::string& path) {
        const json body{{"path", path}, {"page", 1}, {"per_page", 200}, {"refresh", false}};
        const auto response = catalogRequest("https://openlist.coreyun.net/api/fs/list", &body,
                                              cancel, error);
        if (!response.is_object() || !response.contains("data") || !response["data"].is_object()
            || !response["data"].contains("content") || !response["data"]["content"].is_array())
            return json::array();
        return response["data"]["content"];
    };
    const auto text = [](const json& j, const char* key) {
        return j.is_object() && j.contains(key) && j[key].is_string()
            ? j[key].get<std::string>() : std::string();
    };
    std::string versionPath;
    for (const auto& item : list("/JAVA-JDK")) {
        const auto name = text(item, "name");
        std::smatch match;
        if (!provisionBaseName(name) || !item.value("is_dir", false)
            || !std::regex_search(name, match, std::regex("^jdk[-_ ]?([0-9]+)", std::regex::icase)))
            continue;
        if (match[1].str() == std::to_string(major)) { versionPath = "/JAVA-JDK/" + name; break; }
    }
    if (versionPath.empty() || !error.empty()) {
        if (error.empty()) error = "镜像中暂无所需 Java，请手动安装";
        return false;
    }
    std::string platform;
    for (const auto& item : list(versionPath)) {
        const auto name = text(item, "name"); const auto low = provisionLower(name);
        if (provisionBaseName(name) && item.value("is_dir", false)
            && low.find("windows") != std::string::npos && low.find("arm") == std::string::npos
            && (low.find("x64") != std::string::npos || low.find("amd64") != std::string::npos
                || low.find("x86_64") != std::string::npos)) { platform = name; break; }
    }
    std::string archive;
    for (const auto& item : list(versionPath + "/" + platform)) {
        const auto name = text(item, "name"); const auto low = provisionLower(name);
        if (!platform.empty() && provisionBaseName(name) && !item.value("is_dir", false)
            && low.size() > 4 && low.substr(low.size() - 4) == ".zip"
            && item.contains("size") && item["size"].is_number_integer()
            && item["size"].get<long long>() > 0) {
            archive = name; bytes = item["size"].get<long long>(); break;
        }
    }
    if (archive.empty() || !error.empty()) {
        if (error.empty()) error = "镜像中暂无所需 Java，请手动安装";
        return false;
    }
    const json body{{"path", versionPath + "/" + platform + "/" + archive}, {"password", ""}};
    const auto response = catalogRequest("https://openlist.coreyun.net/api/fs/get", &body, cancel, error);
    if (response.is_object() && response.contains("data")) url = text(response["data"], "raw_url");
    if (!trustedProvisionUrl(url)) {
        if (error.empty()) error = "Java 镜像地址无效，请手动安装";
        return false;
    }
    return error.empty();
}

bool ensureJava(const CloudInitPlan& plan, const json& cfg, const fs::path& job,
                const std::atomic<bool>* cancel, const CloudProgress& progress,
                std::string& javaPath, CloudProvisionResult& result, std::string& error)
{
    const int minimum = CCGSLJavaDetector::minJavaMajorForMcVersion(plan.minecraftVersion);
    const int major = plan.javaMajor > 0 ? plan.javaMajor : minimum;
    if (major < minimum) { error = "备份中的 Java 版本不兼容，请手动选择"; return false; }
    javaPath.clear();
    std::string compatibleLocal;
    std::set<std::string> probed;
    const auto tryLocal = [&](const std::string& path) {
        if (path.empty() || !fileExists(path) || !probed.insert(provisionLower(path)).second) return false;
        const auto version = CCGSLJavaDetector::probeVersion(path);
        if (!provisionJavaMajorMatches(major, CCGSLJavaDetector::majorOfVersion(version))) return false;
        if (compatibleLocal.empty()) compatibleLocal = path;
        // Full version is a preference, not a requirement for an exact vendor
        // or patch. Every reusable candidate is actually probed and same-major.
        if (plan.javaVersion.empty() || version == plan.javaVersion) {
            javaPath = path;
            return true;
        }
        return false;
    };
    if (stopped(cancel)) { error = "已取消环境准备"; return false; }
    if (tryLocal(cfg.value("java_path", std::string()))) return true;
    for (const auto& candidate : CCGSLJavaDetector::detect()) {
        if (stopped(cancel)) { error = "已取消环境准备"; return false; }
        if (!candidate.is_object() || !candidate.contains("path") || !candidate["path"].is_string()) continue;
        if (tryLocal(candidate["path"].get<std::string>())) return true;
    }
    if (stopped(cancel)) { error = "已取消环境准备"; return false; }
    if (!compatibleLocal.empty()) { javaPath = compatibleLocal; return true; }
    report(progress, 0, "正在准备 Java " + std::to_string(major));
    std::string url; long long bytes = 0;
    if (!findJavaMirror(major, url, bytes, cancel, error)) return false;
    const auto archive = job / L"java.zip";
    if (!downloadArtifact(url, archive, bytes, {}, cancel, progress, "正在下载 Java", error)) return false;
    long long unpackedBytes = 0;
    const auto entries = listZipEntriesEx(pathUtf8(archive));
    if (entries.empty() || entries.size() > 100000) { error = "Java 安装包无效"; return false; }
    for (const auto& entry : entries) {
        if (entry.sizeBytes < 0 || entry.sizeBytes > 4LL * 1024 * 1024 * 1024 - unpackedBytes) {
            error = "Java 安装包过大"; return false;
        }
        unpackedBytes += entry.sizeBytes;
    }
    const auto extracted = job / L"java";
    if (!extractZip(pathUtf8(archive), pathUtf8(extracted), false).ok) { error = "Java 解压失败"; return false; }
    std::vector<CloudJavaRootCandidate> javaRoots;
    const auto addJavaRoot = [&](const fs::path& root, const std::string& relative) {
        const auto exe = root / L"bin" / L"java.exe";
        const auto compiler = root / L"bin" / L"javac.exe";
        if (safeRuntimeTarget(extracted, exe) && fs::is_regular_file(exe))
            javaRoots.push_back({relative, safeRuntimeTarget(extracted, compiler)
                                          && fs::is_regular_file(compiler)});
    };
    addJavaRoot(extracted, {});
    for (const auto& entry : fs::directory_iterator(extracted)) {
        if (entry.is_directory() && !reparsePoint(entry.path()))
            addJavaRoot(entry.path(), pathUtf8(entry.path().filename()));
    }
    std::string selectedRoot;
    if (!chooseCloudJavaRoot(javaRoots, selectedRoot)) { error = "Java 安装包目录不明确"; return false; }
    const auto javaRoot = selectedRoot.empty() ? extracted : extracted / utf8ToWide(selectedRoot);
    const auto executable = javaRoot / L"bin" / L"java.exe";
    if (!safeRuntimeTarget(extracted, executable)) {
        error = "Java 安装包不完整"; return false;
    }
    const auto version = CCGSLJavaDetector::probeVersion(pathUtf8(executable));
    if (!provisionJavaMajorMatches(major, CCGSLJavaDetector::majorOfVersion(version))) {
        error = "Java 版本校验失败"; return false;
    }
    if (stopped(cancel)) { error = "已取消环境准备"; return false; }
    const auto parent = fs::path(utf8ToWide(dataPath("CCGSL/JDK")));
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec || reparsePoint(parent)) { error = "Java 安装目录不可用"; return false; }
    const auto target = parent / utf8ToWide(cloudJavaRuntimeLeaf(major, uniqueToken()));
    // A unique destination: never removes or replaces another server's JDK.
    fs::rename(javaRoot, target, ec);
    if (ec) { error = "无法保存 Java 环境"; return false; }
    javaPath = pathUtf8(target / L"bin" / L"java.exe");
    CCGSLJavaDetector::registerJava(javaPath, version);
    result.installed.push_back("Java " + std::to_string(major));
    return true;
}

bool mergeEnvironment(const fs::path& stage, const fs::path& target,
                      const std::atomic<bool>* cancel, std::string& error)
{
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(stage)) {
        if (stopped(cancel)) { error = "已取消环境准备"; return false; }
        if (reparsePoint(entry.path())) { error = "环境文件路径无效"; return false; }
        if (!entry.is_regular_file()) continue;
        const auto relativePath = entry.path().lexically_relative(stage);
        auto relative = pathUtf8(relativePath);
        std::replace(relative.begin(), relative.end(), '\\', '/');
        if (!cloudEnvironmentEntry(relative)) continue;
        const auto destination = target / relativePath;
        if (!safeRuntimeTarget(target, destination)) { error = "目标环境路径无效"; return false; }
        fs::create_directories(destination.parent_path(), ec);
        if (ec) { error = "无法创建依赖目录"; return false; }
        fs::copy_file(entry.path(), destination, fs::copy_options::overwrite_existing, ec);
        if (ec) { error = "无法保存核心依赖，请检查空间与权限"; return false; }
    }
    return true;
}

bool verifyStagedReferences(const fs::path& stage, const std::string& launchText, std::string& error)
{
    return validateRuntimeJarReferences(launchText, [&](const std::string& relative) {
        const auto file = stage / utf8ToWide(relative);
        if (!safeRuntimeTarget(stage, file)) return -1LL;
        std::error_code ec;
        if (!fs::is_regular_file(file, ec) || ec) return -1LL;
        const auto size = fs::file_size(file, ec);
        return ec || size > static_cast<uint64_t>(LLONG_MAX) ? -1LL : static_cast<long long>(size);
    }, error);
}

bool hasExistingCore(const CloudInitPlan& plan, const json& cfg, const fs::path& target)
{
    // A name is not an identity. If an old/missing source supplied no digest,
    // resolve the pinned mirror build rather than reusing an unrelated local jar.
    if (plan.coreSha256.empty()) return false;
    const auto name = cfg.value("core_file_name", std::string());
    if (!provisionBaseName(name)) return false;
    const auto file = target / utf8ToWide(name);
    if (!safeRuntimeTarget(target, file) || !fs::is_regular_file(file) || fs::file_size(file) == 0) return false;
    if (!plan.coreSha256.empty() && fileSha256Hex(pathUtf8(file)) != plan.coreSha256) return false;
    // A matching launcher, libraries directory or @win_args file proves no
    // dependency inventory. A full backup can also have been taken while its
    // installation was incomplete. Until we have a verified inventory, rebuild
    // loaders at the pinned version in private staging instead of saying ready.
    return cloudMayReuseRuntime(plan.serverType, true, false);
}

bool installFabric(const CloudInitPlan& plan, const fs::path& job, const fs::path& stage,
                   const std::string& java, const std::atomic<bool>* cancel,
                   const CloudProgress& progress, std::string& launchJar, std::string& error)
{
    const auto loader = plan.coreVersion.empty() ? plan.coreBuild : plan.coreVersion;
    if (!provisionVersionToken(loader)) { error = "请先选择 Fabric 加载器版本"; return false; }
    const auto installers = catalogRequest("https://meta.fabricmc.net/v2/versions/installer", nullptr,
                                            cancel, error);
    std::string installerUrl;
    if (installers.is_array()) {
        for (const auto& item : installers) {
            if (item.is_object() && item.value("stable", false) && item.contains("url")
                && item["url"].is_string() && trustedProvisionUrl(item["url"].get<std::string>(), true)) {
                installerUrl = item["url"].get<std::string>(); break;
            }
        }
    }
    if (installerUrl.empty() || !error.empty()) {
        if (error.empty()) error = "暂时无法获取 Fabric 安装工具";
        return false;
    }
    const auto installer = job / L"fabric-setup.jar";
    if (!downloadArtifact(installerUrl, installer, 0, {}, cancel, progress,
                          "正在下载 Fabric 安装工具", error, true)) return false;
    CloudProvisionRequest vanilla;
    vanilla.serverType = "vanilla"; vanilla.minecraftVersion = plan.minecraftVersion;
    CloudProvisionArtifact artifact; fs::path downloaded;
    const auto vanillaDir = job / L"vanilla";
    std::error_code ec; fs::create_directory(vanillaDir, ec);
    if (ec || !fetchCore(vanilla, vanillaDir, cancel, progress, artifact, downloaded, error)) return false;
    fs::copy_file(downloaded, stage / L"server.jar", fs::copy_options::overwrite_existing, ec);
    if (ec) { error = "无法保存原版核心"; return false; }
    const auto args = fabricProvisionArguments(java, pathUtf8(installer), pathUtf8(stage),
                                               plan.minecraftVersion, loader);
    if (args.empty()) { error = "Fabric 安装参数无效"; return false; }
    std::vector<std::wstring> wideArgs;
    for (const auto& arg : args) wideArgs.push_back(utf8ToWide(arg));
    ChildProcess process;
    if (process.start(buildWindowsCmdline(wideArgs), stage.c_str()) != 0) {
        error = "无法启动 Fabric 安装工具"; return false;
    }
    ChildWaitSpec wait;
    wait.timeoutMs = 10 * 60 * 1000;
    wait.drainBlocking = false;
    wait.isCancelled = [cancel]() { return stopped(cancel); };
    wait.tickEveryMs = 500;
    wait.tick = [&]() { report(progress, 0, "正在准备 Fabric 依赖"); };
    // The installer output is deliberately not turned into user commands or
    // progress text. Only its exit status and fixed expected files are used.
    const auto done = waitChildProcess(process, wait);
    if (done.cancelled) { error = "已取消环境准备"; return false; }
    if (done.timedOut || done.exitCode != 0) { error = "Fabric 依赖安装未完成，请稍后重试"; return false; }
    launchJar = "fabric-server-launch.jar";
    if (!fs::is_regular_file(stage / utf8ToWide(launchJar))
        || !fs::is_directory(stage / L"libraries")) { error = "Fabric 安装结果不完整"; return false; }
    const auto loaderJar = stage / L"libraries" / L"net" / L"fabricmc" / L"fabric-loader"
        / utf8ToWide(loader) / utf8ToWide("fabric-loader-" + loader + ".jar");
    if (!safeRuntimeTarget(stage, loaderJar) || !fs::is_regular_file(loaderJar)
        || fs::file_size(loaderJar) == 0
        || !verifyStagedReferences(stage, readZipEntry(pathUtf8(stage / utf8ToWide(launchJar)),
                                                      "META-INF/MANIFEST.MF"), error)) {
        if (error.empty()) error = "Fabric 依赖未安装完整";
        return false;
    }
    return true;
}

bool installCore(const CloudInitPlan& plan, const fs::path& job, const fs::path& stage,
                 const std::string& java, const std::atomic<bool>* cancel,
                 const CloudProgress& progress, std::string& launchJar,
                 json& launchArgs, CloudProvisionArtifact& source, std::string& error,
                 const CloudProvisionArtifact* pinnedSource)
{
    CloudProvisionArtifact artifact; fs::path file;
    if (!fetchCore(cloudProvisionRequestForPlan(plan), job, cancel, progress, artifact, file, error,
                   pinnedSource)) return false;
    source = artifact;
    source.sha256 = fileSha256Hex(pathUtf8(file));
    const auto type = provisionType(plan.serverType);
    if (type == "fabric") return installFabric(plan, job, stage, java, cancel, progress, launchJar, error);
    if (type == "quilt") {
        const auto prepared = prepareQuiltDistribution(pathUtf8(file),
            [&](const std::string& message) { report(progress, 0, message); }, cancel);
        if (!prepared.ok) { error = prepared.error; return false; }
        if (prepared.identity.minecraftVersion != plan.minecraftVersion
            || prepared.identity.loaderVersion != provisionLoaderVersion(cloudProvisionRequestForPlan(plan))) {
            error = "Quilt 加载器版本不一致"; return false;
        }
        if (CCGSLJavaDetector::majorOfVersion(CCGSLJavaDetector::probeVersion(java)) < prepared.requiredJavaMajor) {
            error = "当前 Java 无法运行此 Quilt 版本，请选择兼容的 Java"; return false;
        }
        if (!mergeEnvironment(fs::path(utf8ToWide(prepared.directory)), stage, cancel, error)) return false;
        launchJar = "server.jar";
        if (!verifyStagedReferences(stage, readZipEntry(pathUtf8(stage / L"server.jar"),
                "META-INF/MANIFEST.MF"), error)) return false;
        if (!plan.coreSha256.empty() && fileSha256Hex(pathUtf8(stage / L"server.jar")) != plan.coreSha256) {
            error = "核心校验不一致，请手动选择原版本"; return false;
        }
        return true;
    }
    if (type == "forge" || type == "neoforge") {
        if (const auto preinstalled = inspectForgePreinstalledZip(pathUtf8(file)); preinstalled.isForgePreinstalled) {
            if (preinstalled.isNeoForge != (type == "neoforge")) { error = "镜像加载器类型不一致"; return false; }
            const auto argsText = readZipEntry(pathUtf8(file), preinstalled.winArgsEntry);
            if (!validateForgeEnvironmentIdentity(cloudProvisionRequestForPlan(plan), preinstalled.winArgsEntry,
                                                  argsText, error)) return false;
            if (!extractZip(pathUtf8(file), pathUtf8(stage)).ok) { error = "核心依赖解压失败"; return false; }
            if (!verifyStagedReferences(stage, argsText, error)) return false;
            launchJar = preinstalled.serverJarEntry;
            launchArgs.push_back("@" + preinstalled.winArgsEntry);
            if (plan.coreArtifactKind == "runtime-jar" && !plan.coreSha256.empty()
                && fileSha256Hex(pathUtf8(stage / utf8ToWide(launchJar))) != plan.coreSha256) {
                error = "核心校验不一致，请手动选择原版本"; return false;
            }
            return true;
        }
        const auto info = CCGSLForgeInstaller::instance().inspectInstaller(pathUtf8(file));
        if (!info.is_object() || !info.value(type == "neoforge" ? "isNeoForge" : "isForge", false)
            || info.value("mcVersion", std::string()) != plan.minecraftVersion) {
            error = "核心安装版本不一致"; return false;
        }
        const auto loader = provisionLoaderVersion(cloudProvisionRequestForPlan(plan));
        const auto inspectedLoader = normalizeForgeLoaderVersion(
            info.value("forgeVersion", std::string()), plan.minecraftVersion, type == "neoforge");
        if (loader.empty() || inspectedLoader.empty() || inspectedLoader != loader) {
            error = "加载器版本不一致"; return false;
        }
        json installed;
        if (!CCGSLForgeInstaller::installBlocking(pathUtf8(file), pathUtf8(stage), java, cancel,
            installed, error, [&]() { report(progress, 0, "正在准备核心依赖"); })) return false;
        launchJar = installed.value("core_file", std::string());
        if (installed.contains("jvm_args") && installed["jvm_args"].is_array()) {
            for (const auto& arg : installed["jvm_args"]) {
                if (!arg.is_string()) continue;
                const auto value = arg.get<std::string>();
                if (value.rfind("@libraries/", 0) == 0 && cloudEnvironmentEntry(value.substr(1)))
                    launchArgs.push_back(value);
            }
            if (launchArgs.empty() && installed["jvm_args"].size() == 2
                && installed["jvm_args"][0] == "-jar" && installed["jvm_args"][1] == launchJar) {
                launchArgs = json::array({"-jar", launchJar});
            }
        }
        for (const auto& arg : launchArgs) {
            const auto value = arg.get<std::string>();
            if (value.rfind("@libraries/", 0) == 0) {
                const auto path = value.substr(1);
                const auto text = readFile(pathUtf8(stage / utf8ToWide(path)));
                if (!validateForgeEnvironmentIdentity(cloudProvisionRequestForPlan(plan), path, text, error)
                    || !verifyStagedReferences(stage, text, error)) return false;
            }
        }
        if (launchArgs.empty()) { error = "核心启动参数缺失"; return false; }
        if (launchJar.empty()) {
            // Modern Forge has no profile.path/root jar: Java starts with its
            // @win_args. Keep a real, exact-version referenced runtime jar as
            // the configuration/backup anchor, without inventing a launcher.
            if (launchArgs.size() != 1 || !launchArgs[0].is_string()
                || launchArgs[0].get<std::string>().rfind("@libraries/", 0) != 0) {
                error = "核心安装结果不明确"; return false;
            }
            const auto argsPath = launchArgs[0].get<std::string>().substr(1);
            const auto argsText = readFile(pathUtf8(stage / utf8ToWide(argsPath)));
            std::string runtimeJar;
            if (!chooseForgeArgsRuntimeAnchor(cloudProvisionRequestForPlan(plan), argsPath, argsText,
                [&](const std::string& relative) {
                    const auto candidate = stage / utf8ToWide(relative);
                    if (!safeRuntimeTarget(stage, candidate)) return -1LL;
                    std::error_code ec;
                    if (!fs::is_regular_file(candidate, ec) || ec) return -1LL;
                    const auto size = fs::file_size(candidate, ec);
                    return ec || size > static_cast<uint64_t>(LLONG_MAX) ? -1LL : static_cast<long long>(size);
                }, runtimeJar, launchJar, error)) return false;
            const auto anchor = stage / utf8ToWide(launchJar);
            if (!safeRuntimeTarget(stage, anchor)) { error = "核心文件路径无效"; return false; }
            std::error_code ec;
            fs::copy_file(stage / utf8ToWide(runtimeJar), anchor, fs::copy_options::overwrite_existing, ec);
            if (ec) { error = "无法保存核心文件"; return false; }
        }
        if (!provisionBaseName(launchJar) || !safeRuntimeTarget(stage, stage / utf8ToWide(launchJar))
            || !fs::is_regular_file(stage / utf8ToWide(launchJar))
            || fs::file_size(stage / utf8ToWide(launchJar)) == 0) {
            error = "核心安装结果不完整"; return false;
        }
        const bool originalWasInstaller = provisionLower(plan.coreFileName).find("installer") != std::string::npos;
        if (plan.coreArtifactKind == "runtime-jar" && !originalWasInstaller && !plan.coreSha256.empty()
            && fileSha256Hex(pathUtf8(stage / utf8ToWide(launchJar))) != plan.coreSha256) {
            error = "核心校验不一致，请手动选择原版本"; return false;
        }
        return true;
    }
    launchJar = provisionBaseName(plan.coreFileName) ? plan.coreFileName : artifact.fileName;
    std::error_code ec;
    fs::copy_file(file, stage / utf8ToWide(launchJar), fs::copy_options::overwrite_existing, ec);
    if (ec) { error = "无法保存核心文件"; return false; }
    return true;
}

} // namespace

bool cloudProvisionInProgress(const std::string& serverName)
{
    std::lock_guard<std::mutex> lock(gProvisionMutex);
    return gProvisioning.count(serverName) != 0;
}

ScopedCloudProvisionTestProvider::ScopedCloudProvisionTestProvider(CloudProvisionTestProvider provider)
    : m_previous(std::move(gTestProvider))
{
    gTestProvider = std::move(provider);
}

ScopedCloudProvisionTestProvider::~ScopedCloudProvisionTestProvider()
{
    gTestProvider = std::move(m_previous);
}

std::vector<std::string> cloudProvisionPreview(const CloudInitPlan& plan)
{
    if (!plan.present) return {};
    std::vector<std::string> lines;
    const auto request = cloudProvisionRequestForPlan(plan);
    std::string error;
    if (!validateProvisionRequest(request, error)) return {error};
    lines.push_back("按备份版本准备 " + request.serverType + " " + request.minecraftVersion);
    const int major = plan.javaMajor > 0 ? plan.javaMajor
        : CCGSLJavaDetector::minJavaMajorForMcVersion(plan.minecraftVersion);
    lines.push_back("需要时下载 Java " + std::to_string(major) + " 和核心依赖");
    return lines;
}

bool cloudProvisionEnvironmentFilesMissing(const std::string& serverName,
                                           const CloudInitPlan& validatedPlan)
{
    try {
        std::string error;
        if (!canProvisionCloudRestore(validatedPlan, error)) return false;
        auto& manager = CCGSLServerManager::instance();
        if (!manager.serverExists(serverName) || !manager.validateServerName(serverName).empty()) return false;
        const auto loaded = manager.readServerConfigEx(serverName);
        if (!loaded.cfg.is_object()) return false;
        const auto& cfg = loaded.cfg;
        if (cfg.contains("extra_data") && cfg["extra_data"].is_object()) {
            const auto& extra = cfg["extra_data"];
            if (extra.contains(kCloudEnvironmentPendingKey)
                && extra[kCloudEnvironmentPendingKey].is_boolean()
                && extra[kCloudEnvironmentPendingKey].get<bool>()) return true;
        }
        const auto nonemptyFile = [](const fs::path& path) {
            std::error_code ec;
            if (!fs::is_regular_file(path, ec) || ec) return false;
            const auto size = fs::file_size(path, ec);
            return !ec && size > 0;
        };
        const fs::path target(utf8ToWide(manager.serverDir(serverName)));
        const auto coreName = cfg.value("core_file_name", std::string());
        if (coreName.empty()) return true;
        if (!provisionBaseName(coreName)) return false;
        const auto core = target / utf8ToWide(coreName);
        if (!safeRuntimeTarget(target, core) || !nonemptyFile(core)) return true;
        const auto java = cfg.value("java_path", std::string());
        if (java.empty() || !nonemptyFile(fs::path(utf8ToWide(java)))) return true;
        if (cfg.contains("jvm_arg") && cfg["jvm_arg"].is_array()) {
            for (const auto& arg : cfg["jvm_arg"]) {
                if (!arg.is_string()) continue;
                const auto value = arg.get<std::string>();
                if (value.empty() || value.front() != '@') continue;
                const auto relative = value.substr(1);
                if (!cloudEnvironmentEntry(relative)) continue;
                const auto args = target / utf8ToWide(relative);
                if (!safeRuntimeTarget(target, args) || !nonemptyFile(args)) return true;
                std::error_code ec;
                const auto size = fs::file_size(args, ec);
                if (ec || size > 128 * 1024) continue;
                const auto references = cloudRuntimeJarReferences(readFile(pathUtf8(args)));
                for (const auto& reference : references) {
                    if (!cloudEnvironmentEntry(reference)) continue;
                    const auto dependency = target / utf8ToWide(reference);
                    if (!safeRuntimeTarget(target, dependency) || !nonemptyFile(dependency)) return true;
                }
            }
        }
    } catch (...) {
        // An unreadable/unknown configuration is not a verified missing file.
    }
    return false;
}

bool provisionCloudRestore(const std::string& serverName, const CloudInitPlan& plan,
                           const CloudProgress& progress, const std::atomic<bool>* cancel,
                           CloudProvisionResult& result, std::string& error,
                           const std::string& expectedDirectory)
{
    result = {}; error.clear();
    if (gTestProvider) return gTestProvider(serverName, plan, progress, cancel, result, error);
    if (!plan.present) { result.summary = "旧备份未记录环境，请手动选择核心"; return false; }
    result.attempted = true;
    const auto fail = [&]() {
        result.canceled = stopped(cancel);
        if (error.empty()) error = result.canceled ? "已取消环境准备" : "环境准备未完成，请稍后重试";
        result.missing.push_back(error);
        result.summary = error;
        return false;
    };
    try {
        if (stopped(cancel)) return fail();
        if (!canProvisionCloudRestore(plan, error))
            return fail();
        ProvisionApartment apartment;
        if (!apartment.initialized()) {
            error = "请在后台任务中准备服务器环境";
            return fail();
        }
        auto& manager = CCGSLServerManager::instance();
        if (!manager.serverExists(serverName)) { error = "服务器尚未创建"; return fail(); }
        ProvisionGuard guard(serverName);
        if (!guard.acquired()) { error = "这台服务器正在准备环境"; return fail(); }
        if (CCGSLServerProcess::instance().isRunning(serverName)) {
            error = "请先停止服务器，再准备环境"; return fail();
        }
        const auto loaded = manager.readServerConfigEx(serverName);
        if (!loaded.allowWriteBack || !loaded.cfg.is_object()) {
            error = "服务器配置不可写，请先修复配置"; return fail();
        }
        const std::string directory = manager.serverDir(serverName);
        if (!expectedDirectory.empty() && directory != expectedDirectory) {
            error = "存档已写入确认的目录，但服务器目录已变更，请检查后重试补齐环境";
            return fail();
        }
        const fs::path target(utf8ToWide(directory));
        if (!fs::is_directory(target) || reparsePoint(target)) { error = "服务器目录不可用"; return fail(); }
        json pendingConfig = loaded.cfg;
        if (pendingConfig.contains("extra_data") && !pendingConfig["extra_data"].is_object()) {
            error = "服务器配置格式异常，请先修复配置"; return fail();
        }
        if (!pendingConfig.contains("extra_data")) pendingConfig["extra_data"] = json::object();
        pendingConfig["extra_data"][kCloudEnvironmentPendingKey] = true;
        if (!manager.writeServerConfig(serverName, pendingConfig)) {
            error = "无法保存环境准备状态，请稍后重试"; return fail();
        }
        JobDirectory job;
        const fs::path parent(utf8ToWide(dataPath("CCGSL/CloudRestoreSetup")));
        std::error_code ec; fs::create_directories(parent, ec);
        if (ec || reparsePoint(parent)) { error = "无法创建环境准备目录"; return fail(); }
        const auto privatePath = parent / utf8ToWide(uniqueToken());
        if (!fs::create_directory(privatePath, ec) || ec) { error = "无法创建环境准备目录"; return fail(); }
        job.path = privatePath;
        const auto stage = job.path / L"environment";
        fs::create_directory(stage, ec);
        if (ec) { error = "无法创建环境准备目录"; return fail(); }
        std::string java;
        std::string core = loaded.cfg.value("core_file_name", std::string());
        json launchArgs = json::array();
        CloudProvisionArtifact source;
        const bool existing = hasExistingCore(plan, loaded.cfg, target);
        CloudProvisionArtifact pinnedSource;
        if (!existing) {
            report(progress, 0, "正在核对原核心版本");
            const auto request = cloudProvisionRequestForPlan(plan);
            const auto catalog = coreCatalog(request, cancel, error);
            if (!error.empty() || !chooseProvisionArtifact(catalog, request, pinnedSource, error)) return fail();
        }
        CloudEnvironmentSteps steps;
        steps.prepareJava = [&]() {
            return ensureJava(plan, loaded.cfg, job.path, cancel, progress, java, result, error);
        };
        steps.prepareCore = [&]() {
            report(progress, 0, "正在准备原版本核心");
            return installCore(plan, job.path, stage, java, cancel, progress, core, launchArgs, source, error,
                               &pinnedSource);
        };
        steps.mergeRuntimeFiles = [&]() {
            if (CCGSLServerProcess::instance().isRunning(serverName)) {
                error = "请先停止服务器，再准备环境"; return false;
            }
            if (!mergeEnvironment(stage, target, cancel, error)) return false;
            result.installed.push_back("核心与依赖");
            return true;
        };
        steps.saveConfig = [&]() {
            // Re-read immediately before the write, preserving all current user
            // extra_data and backup selections instead of writing an old snapshot.
            const auto current = manager.readServerConfigEx(serverName);
            if (!current.allowWriteBack || !current.cfg.is_object()) { error = "服务器配置不可写"; return false; }
            json cfg = current.cfg;
            cfg["java_path"] = java;
            // Rebuild the launch representation even for an existing core;
            // ordinary -jar is appended by ServerProcessStart, loader args come
            // only from the verified installer result. Preserve user decisions.
            if (!applyCloudInitLaunchConfig(plan, core, launchArgs, cfg, error)) return false;
            if (cfg.contains("extra_data") && !cfg["extra_data"].is_object()) {
                error = "服务器配置格式异常，请先修复配置"; return false;
            }
            if (!cfg.contains("extra_data")) cfg["extra_data"] = json::object();
            cfg["extra_data"]["mc_version"] = plan.minecraftVersion;
            if (!plan.coreVersion.empty()) cfg["extra_data"]["core_version"] = plan.coreVersion;
            if (!plan.coreBuild.empty()) cfg["extra_data"]["build"] = plan.coreBuild;
            if (!existing) {
                const auto type = provisionType(plan.serverType);
                const auto kind = type == "fabric" ? "generated-launcher"
                    : (type == "forge" || type == "neoforge" || type == "quilt") ? "preinstalled" : "runtime-jar";
                cfg["extra_data"]["cloud_environment_source"] = {
                    {"artifactKind", kind}, {"sourceArtifactFileName", source.fileName},
                    {"sourceArtifactSha256", source.sha256}, {"sourceArtifactBytes", source.bytes},
                    {"runtimeCoreFileName", core},
                    {"runtimeCoreSha256", fileSha256Hex(pathUtf8(target / utf8ToWide(core)))},
                    {"minecraftVersion", plan.minecraftVersion}, {"coreVersion", plan.coreVersion},
                    {"coreBuild", plan.coreBuild}
                };
            }
            if (!manager.writeServerConfig(serverName, cfg)) { error = "环境已下载，配置保存失败"; return false; }
            return true;
        };
        CloudEnvironmentState state;
        if (!runCloudEnvironmentSteps(steps, !existing, cancel, state, error)) return fail();
        if (stopped(cancel)) return fail();
        const auto completed = manager.readServerConfigEx(serverName);
        if (!completed.allowWriteBack || !completed.cfg.is_object()
            || !completed.cfg.contains("extra_data") || !completed.cfg["extra_data"].is_object()) {
            error = "环境已下载，准备状态保存失败，请重试"; return fail();
        }
        json completedConfig = completed.cfg;
        completedConfig["extra_data"][kCloudEnvironmentPendingKey] = false;
        if (!manager.writeServerConfig(serverName, completedConfig)) {
            error = "环境已下载，准备状态保存失败，请重试"; return fail();
        }
        result.rebuilt = !existing;
        result.ready = true;
        result.summary = "环境已准备好";
        report(progress, 100, result.summary);
        return true;
    } catch (...) {
        error = stopped(cancel) ? "已取消环境准备" : "环境准备失败，请检查网络与目录权限后重试";
        return fail();
    }
}

} // namespace ccgsl::cloud
