/*
 * CCGSL - CoreCreateGameServerLauncher
 * MCP 工具域「核心查询/下载 + Java 安装(ccgsl.* 工具域)」的注册(registerTools 的一条变化轴)。
 *
 * F-229:由 core/CCGSLMcpServer.cpp(3156 行)按变更轴机械拆分而来 ——
 * 实现逐字节搬移,类声明头 core/CCGSLMcpServer.h 未改动。
 */
#include "pch.h"

#include "CCGSLMcpServer.h"
#include "CCGSLMcpServerDetail.h"

#include "CCGSLCommon.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLJavaInstallTarget.h"
#include "CCGSLZipUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLMcpTools.h"
#include "CCGSLFileUtils.h"
#include "CCGSLServerErrorHandler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <io.h>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

namespace ccgsl {

using namespace ccgsl::mcpdetail;   // helper 住在内部命名空间(见 Detail.h)

void CCGSLMcpServer::registerCoreTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kListCores, [](const json&) -> json {
        const json raw = coreyunTypes();
        if (raw.is_object() && raw.contains("__error")) {
            return raw;
        }
        json cores = json::array();
        if (raw.is_object() && raw.contains("types") && raw["types"].is_array()) {
            for (const auto& t : raw["types"]) {
                if (!t.is_object()) {
                    continue;
                }
                cores.push_back(json{
                    {"type", jsonString(t, "type")},
                    {"name", jsonString(t, "name")},
                    {"category", jsonString(t, "category")},
                    {"description", jsonString(t, "description")},
                });
            }
        }
        return json{{"cores", cores}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kListCoreVersions, [](const json& args) -> json {
        const std::string type = jsonString(args, "type");
        if (type.empty()) {
            return json{{"error", "缺少 type"}};
        }
        const json raw = coreyunVersions(type);
        if (raw.is_object() && raw.contains("__error")) {
            return raw;
        }
        json versions = json::array();
        if (raw.is_object() && raw.contains("game_versions") && raw["game_versions"].is_array()) {
            versions = raw["game_versions"];
        }
        return json{{"type", type}, {"game_versions", versions}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kListCoreBuilds, [](const json& args) -> json {
        const std::string type = jsonString(args, "type");
        const std::string mc = jsonString(args, "mc_version");
        if (type.empty() || mc.empty()) {
            return json{{"error", "缺少 type 或 mc_version"}};
        }
        const json raw = coreyunBuilds(type, mc);
        if (raw.is_object() && raw.contains("__error")) {
            return raw;
        }
        std::string selectionError;
        const json builds = normalizeBuilds(raw, type, mc, &selectionError);
        json result{{"type", type}, {"mc_version", mc}, {"builds", builds}};
        if (builds.empty() && !selectionError.empty()) result["error"] = selectionError;
        return result;
    });

    m_tools.emplace_back(ccgsl::mcptools::kDownloadCore, [](const json& args) -> json {
        return downloadCoreImpl(jsonString(args, "type"), jsonString(args, "mc_version"),
                                jsonString(args, "build"));
    });

    m_tools.emplace_back(ccgsl::mcptools::kCheckJava, [](const json& args) -> json {
        const std::string mc = jsonString(args, "mc_version");
        const int need = CCGSLJavaDetector::minJavaMajorForMcVersion(mc);
        json available = json::array();
        int maxMajor = 0;
        std::string best;
        for (const auto& j : CCGSLJavaDetector::detect()) {
            if (!j.is_object()) {
                continue;
            }
            const std::string path = jsonString(j, "path");
            const std::string version = jsonString(j, "version");
            if (path.empty() || !fileExists(path)) {
                continue;
            }
            const int major = CCGSLJavaDetector::majorOfVersion(version);
            if (major > maxMajor) {
                maxMajor = major;
                best = path;
            }
            available.push_back(json{{"path", path}, {"version", version}, {"major", major}});
        }
        int outMaxMajor = 0;
        const std::string picked = CCGSLJavaDetector::pickJavaExeForMajor(need, "", outMaxMajor);
        return json{
            {"mc_version", mc},
            {"required_major", need},
            {"satisfied", !picked.empty()},
            {"best_java", picked.empty() ? "" : picked},
            {"max_major", maxMajor},
            {"available", available},
        };
    });

    m_tools.emplace_back(ccgsl::mcptools::kInstallJava, [](const json& args) -> json {
        std::string stage = "arguments";
        const auto fail = [&](const std::string& message) { return json{{"ok", false}, {"stage", stage}, {"error", message}}; };
        try {
            if (!args.is_object() || !args.contains("major") || !args["major"].is_number_integer()
                || args["major"] < kJdkMajorMin || args["major"] > kJdkMajorMax)
                return fail("major 无效(8~30)");
            const int major = args["major"].get<int>();
            stage = "reuse";
            std::string javaPath, observedVersion, error;
            if (java_install::selectExactInstalledJava(CCGSLJavaDetector::detect(), major,
                    fileExists, CCGSLJavaDetector::probeVersion, javaPath, observedVersion)) {
                stage = "registration";
                if (!CCGSLJavaDetector::registerJavaChecked(javaPath, observedVersion, error))
                    return fail("已有 Java 登记失败");
                return json{{"ok", true}, {"java_path", javaPath}, {"version", observedVersion}, {"existed", true}};
            }
            const auto operation = java_install::Operation::begin();
            if (!operation) { stage = "busy"; return fail("已有 Java 正在下载安装，请稍后重试"); }
            stage = "target";
            static std::atomic<unsigned long long> serial{0};
            const auto nonce = std::to_string(GetCurrentProcessId()) + "-"
                + std::to_string(GetTickCount64()) + "-" + std::to_string(++serial);
            std::filesystem::path job;
            if (!java_install::createJavaInstallTarget(std::filesystem::path(utf8ToWide(dataPath("CCGSL/JDK"))),
                    major, nonce, job, error)) return fail(error);
            const auto coreyunArchive = job / L"coreyun.zip";
            const auto officialArchive = job / L"adoptium.zip";
            const auto adoptiumUrl = "https://api.adoptium.net/v3/binary/latest/" + std::to_string(major)
                + "/ga/windows/x64/jdk/hotspot/normal/eclipse";
            const auto coreyunUrl = coreyunJdkZipUrl(major);
            std::string source = coreyunUrl.empty() ? "adoptium" : "coreyun";
            auto archive = source == "coreyun" ? coreyunArchive : officialArchive;
            stage = "download";
            const auto download = [&](const std::string& url, const std::filesystem::path& destination,
                                      bool official) {
                HttpFileSpec spec;
                spec.url = url;
                spec.target = fsPathUtf8(destination);
                spec.displayName = "JDK " + std::to_string(major) + (official ? "(Adoptium)" : "(芯创云 OpenList)");
                spec.retries = official ? 2 : 0;
                // Preserve existing normal TLS, retry and HTTP budgets.
                spec.readTimeout = std::chrono::minutes(15);
                spec.requestTimeout = std::chrono::minutes(5);
                return httpDownloadFile(spec, &error);
            };
            if (!download(coreyunUrl.empty() ? adoptiumUrl : coreyunUrl, archive, source != "coreyun")) {
                if (source != "coreyun") return fail("JDK 下载失败，请检查网络或下载源");
                source = "adoptium";
                archive = officialArchive;
                if (!download(adoptiumUrl, archive, true)) return fail("JDK 下载失败（芯创云及官方源均失败）");
            }
            stage = "archive";
            const auto entries = listZipEntriesEx(fsPathUtf8(archive));
            if (entries.empty() || entries.size() > 100000) return fail("Java 安装包无效");
            long long unpackedBytes = 0;
            for (const auto& entry : entries) {
                if (entry.sizeBytes < 0 || entry.sizeBytes > 4LL * 1024 * 1024 * 1024 - unpackedBytes)
                    return fail("Java 安装包过大");
                unpackedBytes += entry.sizeBytes;
            }
            stage = "extraction";
            const auto staging = job / L"staging";
            if (!extractZip(fsPathUtf8(archive), fsPathUtf8(staging), false).ok)
                return fail("JDK 解压或校验失败，原 Java 未更改");
            stage = "runtime";
            std::filesystem::path executable;
            if (!java_install::selectJavaFromFreshTarget(staging, executable, error)) return fail(error);
            stage = "version";
            observedVersion = CCGSLJavaDetector::probeVersion(fsPathUtf8(executable));
            if (!cloud::provisionJavaMajorMatches(major, cloud::cloudInitJavaMajorOfVersion(observedVersion)))
                return fail("Java 实际版本与请求主版本不一致");
            stage = "publication";
            const auto relative = executable.lexically_relative(staging);
            const auto target = job / L"runtime";
            std::error_code ec;
            std::filesystem::rename(staging, target, ec);
            if (ec) return fail("无法保存独立 Java 环境");
            javaPath = fsPathUtf8(target / relative);
            stage = "registration";
            if (!CCGSLJavaDetector::registerJavaChecked(javaPath, observedVersion, error))
                return fail("Java 登记失败，原环境变量未更改");
            return json{{"ok", true}, {"java_path", javaPath}, {"version", observedVersion}, {"source", source}};
        } catch (...) {
            // A provider exception can contain a signed URL. Return its stage,
            // never the raw exception, URL or process arguments.
            return fail("Java 安装未完成，原 Java 未更改");
        }
    });

}

} // namespace ccgsl
