#include "pch.h"
#include "CCGSLQuiltDistribution.h"
#include "CCGSLQuiltDistributionPolicy.h"

#include "CCGSLCloudUpload.h"
#include "CCGSLCommon.h"
#include "CCGSLCoreMirrors.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJavaArtifactRequirement.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLLogger.h"
#include "CCGSLZipUtils.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>

namespace ccgsl {
namespace {
using Clock = std::chrono::steady_clock;

class QuiltApartment {
public:
    QuiltApartment() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
    ~QuiltApartment() { winrt::uninit_apartment(); }
    QuiltApartment(const QuiltApartment&) = delete;
    QuiltApartment& operator=(const QuiltApartment&) = delete;
};

std::vector<quilt::Entry> entriesFor(const std::string& path)
{
    std::vector<quilt::Entry> out;
    for (const auto& e : listZipEntriesEx(path))
        out.push_back({e.name, e.sizeBytes, e.isDirectory});
    return out;
}

template<class Op>
bool boundedWait(Op& op, Clock::time_point deadline, const std::atomic<bool>* cancel)
{
    while (Clock::now() < deadline && !(cancel && cancel->load())) {
        // wait_for installs a completion delegate. Repeating it on one WinRT
        // operation can throw E_ILLEGAL_DELEGATE_ASSIGNMENT after the first
        // timeout. Poll Status on this worker to keep cancellation bounded.
        const auto state = op.Status();
        if (state == winrt::Windows::Foundation::AsyncStatus::Completed) return true;
        if (state != winrt::Windows::Foundation::AsyncStatus::Started) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    op.Cancel(); return false;
}

// Fixed CoreYun metadata only. Headers, stream opening and reads share one
// deadline; the decompressed body is capped independently of Content-Length.
bool metadataPage(const std::string& mc, int offset, Clock::time_point deadline,
                  const std::atomic<bool>* cancel, nlohmann::json& result)
{
    winrt::Windows::Web::Http::HttpClient client;
    client.DefaultRequestHeaders().UserAgent().TryParseAdd(kHttpUserAgent);
    winrt::Windows::Web::Http::HttpRequestMessage request;
    request.Method(winrt::Windows::Web::Http::HttpMethod::Get());
    request.RequestUri(winrt::Windows::Foundation::Uri(utf8ToWide(
        coreMirrorsApiBase() + "/types/QUILT/versions/" + mc
        + "?limit=25&offset=" + std::to_string(offset))));
    auto headers = client.SendRequestAsync(request,
        winrt::Windows::Web::Http::HttpCompletionOption::ResponseHeadersRead);
    if (!boundedWait(headers, deadline, cancel)) return false;
    const auto response = headers.GetResults();
    if (!response.IsSuccessStatusCode()) return false;
    auto opening = response.Content().ReadAsInputStreamAsync();
    if (!boundedWait(opening, deadline, cancel)) return false;
    const auto stream = opening.GetResults();
    std::string body;
    for (;;) {
        winrt::Windows::Storage::Streams::Buffer buffer(65536);
        auto reading = stream.ReadAsync(buffer, 65536,
            winrt::Windows::Storage::Streams::InputStreamOptions::Partial);
        if (!boundedWait(reading, deadline, cancel)) return false;
        const auto bytes = reading.GetResults();
        if (bytes.Length() == 0) break;
        if (body.size() + bytes.Length() > 1024 * 1024) return false;
        body.append(reinterpret_cast<const char*>(bytes.data()), bytes.Length());
    }
    result = nlohmann::json::parse(body, nullptr, false);
    return result.is_object();
}

quilt::Artifacts resolve(const quilt::Identity& id, const std::atomic<bool>* cancel)
{
    nlohmann::json builds = nlohmann::json::array();
    const auto deadline = Clock::now() + std::chrono::seconds(60);
    for (int page = 0, offset = 0; page < 32; ++page) {
        nlohmann::json data;
        if (!metadataPage(id.minecraft, offset, deadline, cancel, data)
            || !data.contains("builds") || !data["builds"].is_array()
            || data["builds"].size() > 25) return {};
        bool found = false;
        for (const auto& b : data["builds"]) {
            if (!b.is_object()) return {};
            std::string label;
            if (b.contains("build")) {
                if (!b["build"].is_string()) return {};
                label = b["build"].get<std::string>();
            }
            if (label.empty() && b.contains("folder")) {
                if (!b["folder"].is_string()) return {};
                label = b["folder"].get<std::string>();
            }
            if (label == id.loader) found = true;
            builds.push_back(b);
        }
        if (found) return quilt::selectArtifacts(id, builds);
        if (data["builds"].empty()) return {};
        offset += static_cast<int>(data["builds"].size());
        if (data.contains("count") && data["count"].is_number_integer()
            && offset >= data["count"].get<std::int64_t>()) return {};
    }
    return {};
}
} // namespace

QuiltDistributionInfo inspectQuiltDistribution(const std::string& zipPath)
{
    try {
        const auto id = quilt::inspect(entriesFor(zipPath),
            readZipEntryBounded(zipPath, "quilt-server-launcher.properties", 4096));
        return {id.ok, id.minecraft, id.loader};
    } catch (...) { return {}; }
}

PreparedQuiltDistribution prepareQuiltDistribution(
    const std::string& zipPath, const std::function<void(const std::string&)>& status,
    const std::atomic<bool>* cancel)
{
    PreparedQuiltDistribution out;
    const char* stageName = "apartment";
    const auto fail = [&](const std::string& message) {
        out.ok = false; out.error = message; out.errorStage = stageName; return out;
    };
    try {
        QuiltApartment apartment;
        if (cancel && cancel->load()) return fail("已取消环境准备");
        stageName = "inspect-archive";
        out.identity = inspectQuiltDistribution(zipPath);
        if (!out.identity.recognized) return fail("Quilt 核心包不完整，请重新下载。");
        const quilt::Identity id{true, out.identity.minecraftVersion, out.identity.loaderVersion};
        if (status) status("正在准备 Quilt 服务端…");
        stageName = "resolve-mirror";
        const auto artifacts = resolve(id, cancel);
        if (cancel && cancel->load()) return fail("已取消环境准备");
        if (!artifacts.ok) return fail("无法获取对应的 Quilt 版本信息，请检查网络后重试。");
        stageName = "verify-archive";
        if (fileSize(zipPath) != artifacts.distribution.bytes
            || fileSha256Hex(zipPath) != artifacts.distribution.sha256)
            return fail("Quilt 核心包校验失败，请重新下载。");

        static std::atomic<unsigned long long> sequence{0};
        stageName = "create-staging";
        const auto stage = std::filesystem::path(utf8ToWide(dataPath("CCGSL/Downloads")))
            / (L"_quilt_" + std::to_wstring(GetCurrentProcessId()) + L"-"
                + std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(++sequence));
        std::error_code ec;
        if (!std::filesystem::create_directory(stage, ec) || ec)
            return fail("无法准备 Quilt 文件，请检查磁盘空间后重试。");
        out.directory = wideToUtf8(stage.wstring());
        stageName = "extract-archive";
        const auto unpacked = extractZip(zipPath, out.directory, false);
        if (!unpacked.ok || fileSha256Hex(zipPath) != artifacts.distribution.sha256)
            return fail("Quilt 核心包解压失败，请重新下载。");
        if (cancel && cancel->load()) return fail("已取消环境准备");
        const auto launcher = out.directory + "/server.jar";
        stageName = "verify-launcher";
        if (!quilt::launcherManifest(id,
                readZipEntryBounded(launcher, "META-INF/MANIFEST.MF", 65536), entriesFor(zipPath)))
            return fail("Quilt 启动文件不完整，请重新下载核心。");
        const auto loader = out.directory + "/libraries/org/quiltmc/quilt-loader/"
            + id.loader + "/quilt-loader-" + id.loader + ".jar";
        const auto executableClass = readZipEntryBounded(loader,
            "org/quiltmc/loader/impl/launch/server/QuiltServerLauncher.class", 1024 * 1024);
        const int major = java_artifact::classJavaMajor(executableClass);
        if (major == 0) return fail("Quilt 加载器不完整，请重新下载核心。");
        out.requiredJavaMajor = std::max(major,
            CCGSLJavaDetector::minJavaMajorForMcVersion(id.minecraft));

        const auto vanilla = out.directory + "/minecraft.jar";
        stageName = "download-minecraft";
        if (!fileExists(vanilla)) {
            if (status) status("正在下载 Minecraft 服务端…");
            const auto end = Clock::now() + std::chrono::minutes(8);
            HttpFileSpec spec;
            spec.url = artifacts.minecraft.url; spec.target = vanilla;
            spec.displayName = "Minecraft 服务端"; spec.retries = 2;
            spec.cancel = [end, cancel] { return Clock::now() >= end || (cancel && cancel->load()); };
            std::string error;
            if (!httpDownloadFile(spec, &error)) {
                if (cancel && cancel->load()) return fail("已取消环境准备");
                return fail("Minecraft 服务端下载失败，请检查网络后重试。");
            }
        }
        stageName = "verify-minecraft";
        if (fileSize(vanilla) != artifacts.minecraft.bytes
            || fileSha256Hex(vanilla) != artifacts.minecraft.sha256)
            return fail("Minecraft 服务端校验失败，请重新下载 Quilt 核心。");
        out.serverExtraData = {
            {"mc_version", id.minecraft}, {"core_version", id.loader}, {"build", id.loader},
            {"cloud_environment_source", {
                {"artifactKind", "preinstalled"},
                {"sourceArtifactFileName", artifacts.distribution.name},
                {"sourceArtifactSha256", artifacts.distribution.sha256},
                {"sourceArtifactBytes", artifacts.distribution.bytes},
                {"runtimeCoreFileName", "server.jar"},
                {"runtimeCoreSha256", fileSha256Hex(launcher)},
                {"minecraftVersion", id.minecraft}, {"coreVersion", id.loader},
                {"coreBuild", id.loader}}}
        };
        if (status) status("Quilt 文件已准备好");
        out.ok = true;
        return out;
    } catch (const winrt::hresult_error& error) {
        out.systemError = static_cast<std::int32_t>(error.code());
        CCGSL_LOG_WARNING(std::string("quilt.prepare phase=") + stageName
            + " hresult=" + std::to_string(out.systemError));
        return fail("Quilt 服务端准备失败，请稍后重试。");
    } catch (...) {
        CCGSL_LOG_WARNING(std::string("quilt.prepare phase=") + stageName + " exception=other");
        return fail("Quilt 服务端准备失败，请稍后重试。");
    }
}
} // namespace ccgsl
