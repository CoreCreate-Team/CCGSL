/*
 * CCGSL - CoreCreateGameServerLauncher
 * MCP 工具域「服务器列表/创建/启停」的注册(registerTools 的一条变化轴)。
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
#include "CCGSLServerManager.h"
#include "CCGSLServerProcess.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLForgeInstaller.h"
#include "CCGSLQuiltDistribution.h"
#include "CCGSLZipUtils.h"
#include "CCGSLUpdateService.h"
#include "CCGSLMcpTools.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLBedrock.h"

#include <algorithm>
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

void CCGSLMcpServer::registerServerLifecycleTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kListServers, [](const json&) -> json {
        return json{{"servers", CCGSLServerManager::instance().serverList()}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kListBedrockVersions, [](const json&) -> json {
        return ccgsl::bedrockVersionList();
    });

    m_tools.emplace_back(ccgsl::mcptools::kCheckUpdate, [](const json&) -> json {
        return ccgsl::CCGSLUpdateService::instance().checkSync();
    });

    m_tools.emplace_back(ccgsl::mcptools::kCreateServer, [](const json& args) -> json {
        const std::string name = jsonString(args, "name");
        if (name.empty()) {
            return json{{"ok", false}, {"error", "缺少 name"}};
        }
        if (CCGSLServerManager::instance().serverExists(name)) {
            return json{{"ok", false}, {"error", "已存在同名服务器"}};
        }
        // ---- 基岩版(BDS):下载 Mojang 官方服务端 zip 解压即用,无需 Java/核心 ----
        if (toLower(jsonString(args, "type")) == "bedrock") {
            std::string ver = jsonString(args, "bedrock_version");
            if (ver.empty()) {
                const json vl = ccgsl::bedrockVersionList();
                ver = jsonString(vl, "latest");
            }
            if (ver.empty()) {
                return json{{"ok", false}, {"error", "无法确定基岩版版本,请指定 bedrock_version"}};
            }
            const std::string src = jsonString(args, "bedrock_download_source");
            const json dl = ccgsl::bedrockDownload(ver, src);
            if (!dl.value("ok", false)) {
                return json{{"ok", false},
                            {"error", jsonString(dl, "error").empty()
                                          ? "基岩版服务端下载失败" : jsonString(dl, "error")}};
            }
            const std::string dir = serverRootDir() + "/" + name;
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(utf8ToWide(dir)), ec);
            const ZipExtractResult zr = extractZip(jsonString(dl, "path"), dir);
            if (!zr.ok) {
                return json{{"ok", false}, {"error", "解压失败: " + zr.error}};
            }
            writeFile(dir + "/server.properties", ccgsl::bedrockDefaultProperties());
            json input{
                {"name", name},
                {"java_path", ""},
                {"min_memory", 0},
                {"max_memory", 0},
                {"memory_unit", "M"},
                {"jvm_arg", json::array()},
                {"output_decoding", "utf-8"},
                {"input_encoding", "follow"},
                {"icon", "Bedrock_Edition_icon_2.png"},
                {"server_type", "bedrock"},
                {"extra_data", json{{"bedrock_version", ver},
                                    {"stop_commands", json::array({"stop"})},
                                    {"stop_method", "stdin"}}},
                {"core_file_name", "bedrock_server.exe"},
            };
            const std::string err = CCGSLServerManager::instance().createServer(input, "", false);
            if (!err.empty()) {
                return json{{"ok", false}, {"error", err}};
            }
            return json{{"ok", true}, {"name", name}, {"server_type", "bedrock"},
                        {"bedrock_version", ver},
                        {"download_source", jsonString(dl, "source_used")}};
        }
        // 核心文件解析:直接指定下载记录里的文件名,或用 type/mc_version/build 现场下载。
        std::string coreFile = jsonString(args, "core_file");
        std::string mc = jsonString(args, "mc_version");
        if (coreFile.empty()) {
            std::string build = jsonString(args, "build");
            if (build.empty()) {
                // 未指定构建:自动取该类型该版本的最新构建。
                const json builds = normalizeBuilds(coreyunBuilds(jsonString(args, "type"), mc));
                if (builds.is_array() && !builds.empty()) {
                    build = jsonString(builds[0], "build");
                }
            }
            const json dl = downloadCoreImpl(jsonString(args, "type"), mc, build);
            if (!dl.value("ok", false)) {
                return json{{"ok", false},
                            {"error", jsonString(dl, "error").empty()
                                          ? "核心下载失败" : jsonString(dl, "error")}};
            }
            coreFile = jsonString(dl, "file");
        }
        const std::string corePath = dataPath("CCGSL/Downloads/" + coreFile);
        if (!fileExists(corePath)) {
            return json{{"ok", false}, {"error", "核心文件不存在: " + corePath}};
        }
        // Proxy versions are not MC versions. Include the actual executable
        // class lower bound instead of silently choosing an older Java.
        int outMaxMajor = 0;
        const int requiredJava = CCGSLJavaDetector::minJavaMajorForCoreJar(mc, corePath);
        std::string javaPath = CCGSLJavaDetector::pickJavaExeForMajor(
            requiredJava, "", outMaxMajor);
        if (javaPath.empty()) {
            return json{{"ok", false},
                        {"required_java_major", requiredJava},
                        {"error", "此核心需要 Java " + std::to_string(requiredJava)
                                      + "，请先安装对应版本"}};
        }

        const int minMb = args.value("min_memory_mb", 2048);
        const int maxMb = args.value("max_memory_mb", 4096);
        const bool acceptEula = args.value("accept_eula", true);

        json input{
            {"name", name},
            {"java_path", javaPath},
            {"min_memory", minMb},
            {"max_memory", maxMb},
            {"memory_unit", "M"},
            {"jvm_arg", json::array()},
            {"output_decoding", "utf-8"},
            {"input_encoding", "follow"},
            {"icon", "Grass.png"},
            {"server_type", ""},
            {"extra_data", json::object()},
            {"core_file_name", coreFile},
        };

        std::string effectiveCorePath = corePath;
        // 创云镜像 Forge 预装包(zip):解压 + forge 启动配置。
        if (endsWith(toLower(coreFile), ".zip")) {
            const auto quilt = inspectQuiltDistribution(corePath);
            const ForgeZipInfo fz = inspectForgePreinstalledZip(corePath);
            if (quilt.recognized) {
                const auto prepared = prepareQuiltDistribution(corePath);
                if (!prepared.ok) return json{{"ok", false}, {"error", prepared.error},
                    {"quilt_stage", prepared.errorStage}, {"quilt_hresult", prepared.systemError}};
                int maximum = 0;
                const auto selectedJava = CCGSLJavaDetector::pickJavaExeForMajor(
                    prepared.requiredJavaMajor, javaPath, maximum);
                if (selectedJava.empty())
                    return json{{"ok", false}, {"required_java_major", prepared.requiredJavaMajor},
                        {"error", "此 Quilt 核心需要 Java "
                            + std::to_string(prepared.requiredJavaMajor) + "，请先安装对应版本"}};
                input["_from_zip_dir"] = prepared.directory;
                input["core_file_name"] = "server.jar";
                input["server_type"] = "quilt";
                input["java_path"] = selectedJava;
                input["extra_data"] = prepared.serverExtraData;
                effectiveCorePath = prepared.directory + "/server.jar";
            } else if (fz.isForgePreinstalled) {
                const std::string extractDir =
                    dataPath("CCGSL/Downloads/_mcp_forge_" + std::to_string(GetTickCount64()));
                const ZipExtractResult zr = extractZip(corePath, extractDir);
                if (!zr.ok) {
                    return json{{"ok", false}, {"error", "解压失败: " + zr.error}};
                }
                input["_from_zip_dir"] = extractDir;
                input["core_file_name"] = "server.jar";
                input["server_type"] = fz.isNeoForge ? "neoforge" : "forge";
                input["icon"] = "Anvil.png";
                json jvm = json::array({std::string("@") + fz.winArgsEntry});
                input["jvm_arg"] = jvm;
                effectiveCorePath = extractDir + "/server.jar";
            } else {
                return json{{"ok", false}, {"error", "该 zip 不是 Forge 预装包,请使用整合包导入"}};
            }
        } else {
            const std::string detected = detectCoreType(effectiveCorePath);
            if (!detected.empty()) {
                input["server_type"] = detected;
            }
        }
        const std::string err = CCGSLServerManager::instance().createServer(
            input, effectiveCorePath, acceptEula);
        if (!err.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        return json{{"ok", true}, {"name", name}, {"server_type", jsonString(input, "server_type")}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kStartServer, [](const json& args) -> json {
        const std::string name = jsonString(args, "name");
        if (name.empty()) {
            return json{{"ok", false}, {"error", "缺少 name"}};
        }
        const std::string err = CCGSLServerProcess::instance().startServer(name);
        return err.empty() ? json{{"ok", true}, {"name", name}}
                           : json{{"ok", false}, {"error", err}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kStopServer, [](const json& args) -> json {
        const std::string name = jsonString(args, "name");
        if (name.empty()) {
            return json{{"ok", false}, {"error", "缺少 name"}};
        }
        CCGSLServerProcess::instance().stopServer(name);
        return json{{"ok", true}, {"name", name}};
    });

}

} // namespace ccgsl
