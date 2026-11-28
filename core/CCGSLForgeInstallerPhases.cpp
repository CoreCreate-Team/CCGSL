#include "pch.h"
#include "CCGSLForgeInstaller.h"

#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLForgeInstallerDetail.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLZipUtils.h"

#include <filesystem>

namespace ccgsl {

bool CCGSLForgeInstaller::readProfile(json &profile, const FailFn &fail)
{
    std::string profileText = readZipEntry(m_installer, "install_profile.json");
    if (profileText.empty()) {
        profileText = readZipEntry(m_installer, "version.json");
    }
    try {
        const json doc = json::parse(profileText);
        if (!doc.is_object()) {
            fail("无法读取安装器配置(install_profile.json/version.json)");
            return false;
        }
        profile = doc;
        return true;
    } catch (...) {
        fail("无法读取安装器配置(install_profile.json/version.json)");
        return false;
    }
}

// 2. 类型/版本识别:NeoForge / Forge 与 MC、加载器版本号。
bool CCGSLForgeInstaller::identifyFlavor(const json &profile, bool &isNeoForge,
                                         std::string &mcVersion, std::string &forgeVersion,
                                         const FailFn &fail)
{
    // 识别走单份实现(ForgeInstallerDetail.h 的 parseInstallerFlavor):
    // 与 inspectInstaller 的判定必须逐字一致,否则会出现"检测说支持、安装
    // 按另一套解析"的错配。
    const InstallerFlavor flavor = parseInstallerFlavor(profile);
    if (!flavor.ok) {
        fail("无法识别的安装器(非 Forge/NeoForge)");
        return false;
    }
    isNeoForge = flavor.isNeoForge;
    mcVersion = flavor.mcVersion;
    forgeVersion = flavor.forgeVersion;
    if (mcVersion.empty()) {
        fail("无法识别 Minecraft 版本");
        return false;
    }
    return true;
}

// PlanA: 经典安装器(Forge 1.8–1.16)直接 --installServer。
void CCGSLForgeInstaller::runPlanAClassic(const json &profile, const std::string &mcVersion,
                                          const std::string &forgeVersion, const FailFn &fail)
{
    log("Running classic Forge installer (--installServer)...");
    const int rc = runJava({"-jar", m_installer, "--installServer"}, true);
    if (rc != 0) {
        fail("Forge 安装器执行失败,返回码: " + std::to_string(rc));
        return;
    }
    std::string coreFile;
    const json libs = jsonArray(profile, "libraries");
    for (const auto &v : libs) {
        if (!v.is_object()) {
            continue;
        }
        if (startsWith(jsonString(v, "name"), "net.minecraftforge:forge:")) {
            std::string p = jsonString(jsonObject(jsonObject(v, "downloads"), "artifact"), "path");
            replaceAll(p, "-universal", "");
            coreFile = fsFileNameUtf8(fsPath(p));
            break;
        }
    }
    if (coreFile.empty() || !fileExists(m_target + "/" + coreFile)) {
        fail("安装完成但未找到 universal 核心文件");
        return;
    }
    json result{
        {"core_file", coreFile},
        {"jvm_args", json::array({"-jar", coreFile})},
        {"server_type", "forge"},
        {"mc_version", mcVersion},
        {"forge_version", forgeVersion},
        {"icon", "Anvil.png"},
    };
    finish(true, "安装成功", result);
}

// PlanB 3. 从安装器内提取主 jar(旧安装器可能没有 path 描述,跳过)。
bool CCGSLForgeInstaller::extractMainJar(const json &profile, std::string &mainArtFile,
                                         const FailFn &fail)
{
    mainArtFile.clear();
    Artifact mainArt;
    if (!Artifact::parse(jsonString(profile, "path"), &mainArt)) {
        return true;
    }
    log("Extracting main jar: " + mainArt.file);
    const std::string data = readZipEntry(m_installer, "maven/" + mainArt.path);
    if (data.empty()) {
        fail("无法从安装器中提取主 jar: maven/" + mainArt.path);
        return false;
    }
    if (!writeBytesFile(m_target + "/" + mainArt.file, data)) {
        fail("写入主 jar 失败");
        return false;
    }
    mainArtFile = mainArt.file;
    return true;
}

// PlanB 4. 原版服务端 jar(缺失时下载)。
bool CCGSLForgeInstaller::prepareServerJar(const json &profile, const std::string &mcVersion,
                                           const FailFn &fail)
{
    std::string serverJarPath = jsonString(profile, "serverJarPath");
    if (serverJarPath.empty()) {
        serverJarPath = "{ROOT}/minecraft_server.{MINECRAFT_VERSION}.jar";
    }
    // {ROOT}/{LIBRARY_DIR} 必须按 UTF-8 求绝对值:absolute(std::string) 会先按
    // CP_ACP 把 UTF-8 路径解释成乱码(中文开服目录下 {ROOT} 与实际目录对不上,
    // 已存在的原版 jar 被判为不存在、反复重下)。
    std::error_code absEc;
    const std::string rootAbs = fsPathUtf8(std::filesystem::absolute(fsPath(m_target), absEc));
    const std::string libAbs = fsPathUtf8(
        std::filesystem::absolute(fsPath(m_target + "/libraries"), absEc));
    const std::map<std::string, std::string> tokens{
        {"ROOT", rootAbs},
        {"MINECRAFT_VERSION", mcVersion},
        {"LIBRARY_DIR", libAbs},
    };
    serverJarPath = replaceTokens(tokens, serverJarPath);
    if (serverJarPath.empty()) {
        fail("解析 serverJarPath 失败");
        return false;
    }
    if (!fileExists(serverJarPath)) {
        log("Considering minecraft server jar");
        std::string err;
        if (!downloadVanilla(mcVersion, serverJarPath, &err)) {
            fail("无法下载原版服务端 jar: " + err);
            return false;
        }
    }
    return true;
}

// PlanB 5. 依赖库(profile.libraries + 安装器内 version json 的 libraries)。
bool CCGSLForgeInstaller::downloadLibraries(const json &profile, const FailFn &fail)
{
    json libs = jsonArray(profile, "libraries");
    mergeVersionLibraries(libs, m_installer, jsonString(profile, "json"));
    log("Downloading libraries");
    std::vector<std::string> failed;
    for (const auto &v : libs) {
        if (m_cancelled) {
            fail("用户取消");
            return false;
        }
        if (!v.is_object()) {
            continue;
        }
        Artifact art;
        if (!Artifact::parse(jsonString(v, "name"), &art)) {
            log("  Invalid library name, skipped");
            continue;
        }
        // Server installs never need client-classified artifacts; newer
        // Forge versions don't even publish them (the client jar was merged
        // into the main jar) and downloading it 404s.
        if (containsCI(art.classifier, "client")) {
            log("  Skipping client artifact: " + art.path);
            continue;
        }
        const json dlArt = jsonObject(jsonObject(v, "downloads"), "artifact");
        std::string url = jsonString(dlArt, "url");
        if (url.empty()) {
            url = (m_useBmclapi ? std::string(kBmclapiRoot) + "/maven/"
                                : std::string("https://libraries.minecraft.net/"))
                + art.path;
        }
        const LibFetch fetch{ art.path, url, jsonString(dlArt, "sha1"),
                              m_target + "/libraries/" + art.path };
        std::string err;
        if (!downloadOneLibrary(fetch, err)) {
            failed.push_back(art.path);
            log("  Library failed: " + art.path + " (" + err + ")");
        }
    }
    if (!failed.empty()) {
        fail("依赖库下载失败: " + joinLines(failed, "\n"));
        return false;
    }
    log("All libraries downloaded successfully");
    return true;
}

// 单个依赖库:已存在且 sha1 匹配直接通过;否则依次尝试 安装器内
// maven/ 提取、镜像源、原始源。
bool CCGSLForgeInstaller::downloadOneLibrary(const LibFetch &fetch, std::string &err)
{
    // sha1 校验 + 失败即删半成品(单一 lambda):两条来源(已存在的文件、
    // 安装器内 maven/ 提取出来的文件)走同一策略 —— 校验不过的文件留在原地
    // 会让下一次"已存在"判断继续命中坏文件,表现为装完仍然缺库。
    const auto verifyOrRemove = [&fetch](const std::string &path) {
        if (fetch.sha1.empty() || fileSha1(path) == fetch.sha1) {
            return true;
        }
        std::error_code ec;
        std::filesystem::remove(fsPath(path), ec);
        return false;
    };

    if (fileExists(fetch.target)) {
        if (verifyOrRemove(fetch.target)) {
            return true;
        }
    }
    std::error_code e3;
    std::filesystem::create_directories(fsPath(fetch.target).parent_path(), e3);

    const std::string data = readZipEntry(m_installer, "maven/" + fetch.path);
    if (!data.empty()) {
        writeBytesFile(fetch.target, data);
        if (verifyOrRemove(fetch.target)) {
            return true;
        }
    }

    const std::string mirror = mirrorUrl(fetch.url);
    if (mirror != fetch.url) {
        if (downloadLibrary(mirror, fetch.target, fetch.sha1, &err)) {
            return true;
        }
        log("    Mirror source failed, falling back to original source...");
    }
    return downloadLibrary(fetch.url, fetch.target, fetch.sha1, &err);
}

// PlanB 6-7. 安装器在线运行(依赖已预下载,只补缺并完成安装登记),
// 再从 run.bat 解析启动参数(@libraries/.../win_args.txt)。
void CCGSLForgeInstaller::finishPlanB(bool isNeoForge, const std::string &mcVersion,
                                      const std::string &forgeVersion,
                                      const std::string &mainArtFile, const FailFn &fail)
{
    log("Installing server, please wait ...");
    const int rc = runJava({"-jar", m_installer, "--installServer"}, true);
    if (rc != 0) {
        fail("安装器执行失败,返回码: " + std::to_string(rc));
        return;
    }
    const std::string forgeArg = parseForgeArgFromRunBat(m_target);
    if (forgeArg.empty()) {
        fail("安装完成但无法从 run.bat 解析启动参数");
        return;
    }
    json result{
        {"core_file", mainArtFile},
        {"jvm_args", json::array({forgeArg})},
        {"server_type", isNeoForge ? "neoforge" : "forge"},
        {"mc_version", mcVersion},
        {"forge_version", forgeVersion},
        {"icon", "Anvil.png"},
    };
    finish(true, "安装成功", result);
}

} // namespace ccgsl

