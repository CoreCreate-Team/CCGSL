// 服务器 MC 版本识别(策略 1–7)与它的缓存 —— **单一定义**。
//
// 为什么从 ui/Pages/ModPageDetail.h 移出来(smell-check B7 / F-505):
// 原来它是该头匿名命名空间里的一个函数,内部再持一个函数局部
// static std::map 缓存。头被 4 个 TU 包含(ModPage.xaml.cpp / ModPageCards.cpp /
// ModPageInstall.cpp / ModPageInstallFile.cpp),匿名命名空间是**内部链接** ——
// 每个 TU 各持一份互不可见的函数与缓存:同一台服务器在一次会话里会被两条路径
// 分别做最多 7 种磁盘探测(服务器选择弹窗 ModPageCards.cpp 与开始安装
// ModPageInstall.cpp),而缓存既不能跨 TU 复用,也没有任何失效入口。
//
// 现在实现与缓存都只有一份(外部链接),逐行与移出前相同;唯一的行为差异是
// 缓存**跨 TU 共享**(旧的每 TU 一份等价于"两条路径各探测一次",而其中一条
// 可能读到过期的旧结果)。为避免共享反而放大过期,OpenServerPicker 打开弹窗时
// 会清一次缓存(见 ModPageVersionDetect.h 的 clearMcVersionCache)。
#include "pch.h"

#include "ModPageVersionDetect.h"

#include "core/CCGSLCommon.h"
#include "core/CCGSLCoreProfile.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLFolderImport.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLZipUtils.h"

#include "nlohmann/json.hpp"

#include <cassert>
#include <filesystem>
#include <map>
#include <regex>
#include <string>
#include <utility>

using json = nlohmann::json;

namespace ccgsl::ui {

ModInstallTarget resolveModInstallTarget(const json& registeredServer)
{
    ModInstallTarget target;
    const std::string name = jget(registeredServer, "name", std::string());
    if (name.empty()) {
        target.error = L"服务器不存在。";
        return target;
    }
    auto& manager = CCGSLServerManager::instance();
    std::string directoryError;
    target.root = manager.registeredInstallDirectory(registeredServer, directoryError);
    if (!directoryError.empty()) {
        target.error = utf8ToWide(directoryError);
        return target;
    }

    target.type = jget(registeredServer, "server_type", std::string());
    target.coreName = jget(registeredServer, "core_file_name", std::string());
    if (target.type.empty()) target.type = detectCoreTypeByName(target.coreName);
    const auto type = toLower(target.type);
    const auto core = toLower(target.coreName);
    if (type == "bedrock" || core.find("bedrock") != std::string::npos) {
        target.error = L"基岩版服务器不支持 Java 模组或插件。请在「文件」页上传 .mcpack/.mcaddon 行为包或资源包。";
        return target;
    }
    if (type == "steam" || (type == "custom" && !serverConfigHasMcFeatures(registeredServer))) {
        target.error = L"这台服务器不支持安装 Minecraft 模组或插件。";
        return target;
    }
    std::error_code ec;
    const auto rootPath = fsPath(target.root);
    if (!rootPath.is_absolute() || !std::filesystem::is_directory(rootPath, ec)) {
        target.error = L"找不到服务器文件夹。请检查原目录后重试。";
        return target;
    }

    auto canonical = canonicalCoreType(target.type);
    if (canonical.empty()) canonical = canonicalCoreType(target.coreName);
    if (type == "custom" && canonical.empty()) {
        ec.clear();
        if (std::filesystem::is_directory(rootPath / "plugins", ec)
            && !std::filesystem::is_directory(rootPath / "mods", ec)) {
            target.type = "spigot";
        }
    }
    return target;
}

ModInstallEnvironment modInstallEnvironment(const ModInstallTarget& target,
                                           const std::string& source,
                                           const std::string& projectKind)
{
    ModInstallEnvironment env;
    env.error = target.error;
    if (!env.error.empty()) return env;

    auto canonical = canonicalCoreType(target.type);
    if (canonical.empty()) canonical = canonicalCoreType(target.coreName);
    auto profile = coreProfileFor(target.coreName, target.type);
    if (profile.flavor == CoreFlavor::Unknown) profile = coreProfileFor(target.type);
    if (profile.edition == CoreEdition::Bedrock || profile.flavor == CoreFlavor::Steam
        || profile.flavor == CoreFlavor::Vanilla) {
        env.error = L"这台服务器不支持安装 Java 模组或插件。";
        return env;
    }
    const bool hybrid = profile.flavor == CoreFlavor::Hybrid;
    const bool pluginServer = profile.flavor == CoreFlavor::Plugin || isPluginFamily(canonical);
    const bool plugin = source == "hangar" || projectKind == "plugin"
        || (projectKind.empty() && pluginServer);
    if ((plugin && profile.flavor == CoreFlavor::Modded)
        || (!plugin && pluginServer && !hybrid)) {
        env.error = plugin ? L"所选服务器核心不支持安装插件。" : L"所选服务器核心不支持安装模组。";
        return env;
    }
    // Sponge loads its plugins from mods/. Bukkit hybrids have two distinct directories.
    const bool sponge = canonical == "sponge";
    env.directory = target.root + (plugin && !sponge ? "/plugins" : "/mods");
    if (plugin) {
        env.loader = sponge ? "sponge" : (hybrid ? "spigot" : modrinthLoaderFor(canonical));
    } else {
        const std::string name = toLower(target.coreName);
        if (hybrid) {
            if (canonical == "banner" || name.find("fabric") != std::string::npos) canonical = "fabric";
            else if (name.find("neoforge") != std::string::npos || profile.family == "spongeneo") canonical = "neoforge";
            else if (name.find("forge") != std::string::npos || name.find("magma") != std::string::npos) canonical = "forge";
        }
        env.loader = modrinthLoaderFor(canonical);
        env.cfLoader = cfLoaderFor(canonical);
    }
    return env;
}

ModInstallTarget resolveModInstallTarget(const std::string& serverName)
{
    const auto servers = CCGSLServerManager::instance().serverList();
    for (const auto& server : servers) {
        if (jget(server, "name", std::string()) == serverName) {
            return resolveModInstallTarget(server);
        }
    }
    ModInstallTarget missing;
    missing.error = L"服务器不存在。";
    return missing;
}

std::filesystem::path prepareModInstallFile(const std::filesystem::path& directory,
                                            const std::string& fileName, std::wstring& error)
{
    const auto leaf = fsPath(fileName);
    if (leaf.empty() || leaf != leaf.filename() || fileName == "." || fileName == ".."
        || fileName.find_first_of("/\\:") != std::string::npos) {
        error = L"发布平台提供的文件名无效。";
        return {};
    }
    std::error_code ec;
    // Only create the leaf. A vanished server root must never be recreated.
    std::filesystem::create_directory(directory, ec);
    if (ec) {
        error = L"无法准备服务器的模组或插件目录，请检查文件夹权限或位置。";
        return {};
    }
    error.clear();
    return directory / leaf;
}

namespace {

// MC 游戏版本模式:旧式 1.x.y(1.21.1)与 2025 后的新式年份版本
// (25.1.0 / 26.1.2 等)。拒绝 neoforge 21.1.40 / forge 64.1.2 /
// fabric loader 0.19.3 这类加载器版本。
bool validMcVersion(const std::string& v)
{
    if (v.empty()) return false;
    static const std::regex re(
        R"(^(?:1\.\d{1,2}(?:\.\d{1,2})?|(?:2[5-9]|[3-9]\d)\.\d{1,2}(?:\.\d{1,2})?)$)");
    return std::regex_match(v, re);
}

// 取文本中第一个 X.Y(.Z) 形式的版本号。
std::string firstDottedVersion(const std::string& text)
{
    static const std::regex re(R"(\d{1,2}\.\d{1,2}(?:\.\d{1,2})?)");
    std::smatch m;
    return std::regex_search(text, m, re) ? m[0].str() : std::string();
}

// 从核心文件名提取(旧式 1.x 命名:paper-1.21.8-138.jar → 1.21.8)。
// fabric-installer-1.1.1 这类名字里的版本是安装器版本,不是 MC 版本,
// 含 "installer" 的名字不在此提取,交给服务器目录内的结构化来源。
std::string mcVersionFromCore(const std::string& coreName)
{
    if (ccgsl::toLower(coreName).find("installer") != std::string::npos) {
        return std::string();
    }
    const std::string v = firstDottedVersion(coreName);
    if (validMcVersion(v) && v.rfind("1.", 0) == 0) {
        return v;
    }
    return std::string();
}

// 策略 1:核心文件名(旧式 1.x 命名,排除 installer)。
std::string mcFromFileName(const std::string& coreName)
{
    return mcVersionFromCore(coreName);
}

// 策略 2:服务器根目录的 version.json(id/name)。
std::string mcFromVersionJson(const std::string& root)
{
    if (ccgsl::fileExists(root + "/version.json")) {
        try {
            const json j = json::parse(ccgsl::readFile(root + "/version.json"));
            if (j.is_object()) {
                for (const char* k : {"id", "name"}) {
                    if (j.contains(k) && j[k].is_string()) {
                        const std::string v = firstDottedVersion(j[k].get<std::string>());
                        if (validMcVersion(v)) return v;
                    }
                }
            }
        } catch (...) {
        }
    }
    return std::string();
}

// 策略 3/4:Fabric 目录来源(versions/ 与 .fabric/server/)。
std::string mcFromFabricDirs(const std::string& root)
{
    const auto scanDir = [&](const std::string& dir, bool wantFiles) {
        std::error_code ec;
        std::filesystem::directory_iterator it(ccgsl::fsPath(dir), ec);
        std::filesystem::directory_iterator end;
        for (; !ec && it != end; it.increment(ec)) {
            const bool isFile = it->is_regular_file(ec);
            if (ec) break;
            if (isFile != wantFiles) continue;
            const std::string fn = ccgsl::fsFileNameUtf8(it->path());
            const std::string v = firstDottedVersion(fn);
            if (validMcVersion(v)) return v;
        }
        return std::string();
    };
    const std::string v = scanDir(root + "/versions", false);
    if (!v.empty()) return v;
    const std::string v2 = scanDir(root + "/.fabric/server", true);
    return v2;
}

// 策略 5:libraries/ 精确路径。
std::string mcFromLibraries(const std::string& root)
{
    const char* rels[] = {"libraries/com/mojang/minecraft-server",
                          "libraries/net/minecraftforge/forge",
                          "libraries/net/minecraft/server"};
    for (const char* rel : rels) {
        std::error_code ec;
        std::filesystem::directory_iterator it(ccgsl::fsPath(root + "/" + rel), ec);
        std::filesystem::directory_iterator end;
        for (; !ec && it != end; it.increment(ec)) {
            if (!it->is_directory(ec) || ec) continue;
            const std::string fn = ccgsl::fsFileNameUtf8(it->path());
            const std::string v = firstDottedVersion(fn);
            if (validMcVersion(v)) return v;
        }
    }
    return std::string();
}

// 策略 6:logs/latest.log:"Starting minecraft server version X"。
std::string mcFromLogs(const std::string& root)
{
    static const std::regex reLog(
        R"(Starting minecraft server version\s+(\d{1,2}\.\d{1,2}(?:\.\d{1,2})?))");
    const std::string log = ccgsl::readFile(root + "/logs/latest.log");
    std::smatch m;
    if (!log.empty() && std::regex_search(log, m, reLog) && validMcVersion(m[1].str())) {
        return m[1].str();
    }
    return std::string();
}

// 策略 7:核心 jar 内部元数据(version.json / install_profile.json / MANIFEST.MF)。
std::string mcFromJarMetadata(const std::string& root, const std::string& coreName)
{
    if (ccgsl::fileExists(root + "/" + coreName)) {
        const std::string jarPath = root + "/" + coreName;
        try {
            const std::string t = ccgsl::readZipEntry(jarPath, "version.json");
            if (!t.empty()) {
                const json j = json::parse(t);
                if (j.is_object() && j.contains("id") && j["id"].is_string()) {
                    const std::string v = firstDottedVersion(j["id"].get<std::string>());
                    if (validMcVersion(v)) return v;
                }
            }
        } catch (...) {
        }
        try {
            const std::string t = ccgsl::readZipEntry(jarPath, "install_profile.json");
            if (!t.empty()) {
                const json j = json::parse(t);
                if (j.is_object() && j.contains("minecraft") && j["minecraft"].is_string()) {
                    const std::string v = firstDottedVersion(j["minecraft"].get<std::string>());
                    if (validMcVersion(v)) return v;
                }
            }
        } catch (...) {
        }
        try {
            const std::string mf = ccgsl::readZipEntry(jarPath, "META-INF/MANIFEST.MF");
            static const std::regex reImpl(
                R"(Implementation-Version:\s*(1\.\d{1,2}(?:\.\d{1,2})?)\s*-)");
            std::smatch mm;
            if (std::regex_search(mf, mm, reImpl) && validMcVersion(mm[1].str())) {
                return mm[1].str();
            }
        } catch (...) {
        }
    }
    return std::string();
}

} // namespace

// 版本探测结果的进程级缓存(唯一一份)。键 = 实际目录与核心文件名。
//
// **前提(F-505,已写进头文件注释):只在 UI 线程调用。** 缓存无锁,与移出前
// 一致 —— 不加锁是刻意的,不引入新的调用模型。Debug 下把"第一次访问的线程"
// 记为所有者,之后不同线程再进来会断言失败(Release 下本函数体为空,零开销、
// 零新状态),这样"跨线程误用"在开发期就能被发现,而不是变成偶发崩溃。
namespace {
using VersionCache = std::map<std::pair<std::string, std::string>, std::string>;
VersionCache g_mcVersionCache;

#ifndef NDEBUG
DWORD g_cacheOwnerThreadId = 0;

void assertUiThreadAccess()
{
    const DWORD tid = GetCurrentThreadId();
    if (g_cacheOwnerThreadId == 0) {
        g_cacheOwnerThreadId = tid;  // 首次访问的线程即"所有者"
    }
    assert(tid == g_cacheOwnerThreadId);
}
#else
inline void assertUiThreadAccess()
{
}
#endif

VersionCache& mcVersionCache()
{
    assertUiThreadAccess();
    return g_mcVersionCache;
}
} // namespace

void clearMcVersionCache()
{
    mcVersionCache().clear();
}

// 服务器 MC 版本智能识别:按可靠性依次尝试,命中即返回。
//   1. 核心文件名(旧式 1.x 命名,排除 installer)
//   2. version.json(id/name;原版/Paper 启动后写入)
//   3. versions/<版本>/ 目录(Fabric 服务端惯例)
//   4. .fabric/server/<版本>-server.jar(Fabric 下载的游戏核心)
//   5. libraries/ 精确路径:
//        com/mojang/minecraft-server/<版本>   Paper/Fabric 原版核心
//        net/minecraftforge/forge/<版本>-...   Forge
//        net/minecraft/server/<版本>-...       NeoForge 原版核心
//   6. logs/latest.log:"Starting minecraft server version X"
//   7. 核心 jar 内部:version.json(id)、install_profile.json(minecraft)、
//      META-INF/MANIFEST.MF(Implementation-Version 带构建后缀)
std::string mcVersionForServer(const std::string& root, const std::string& coreName)
{
    auto& cache = mcVersionCache();
    const auto cacheKey = std::make_pair(root, coreName);
    {
        const auto it = cache.find(cacheKey);
        if (it != cache.end()) {
            return it->second;
        }
    }
    const auto done = [&](const std::string& v) {
        cache[cacheKey] = v;
        return v;
    };
    // 1) 文件名
    {
        const std::string v = mcFromFileName(coreName);
        if (!v.empty()) return done(v);
    }

    // 2) 服务端 version.json
    {
        const std::string v = mcFromVersionJson(root);
        if (!v.empty()) return done(v);
    }

    // 3/4) Fabric 目录来源
    {
        const std::string v = mcFromFabricDirs(root);
        if (!v.empty()) return done(v);
    }

    // 5) libraries 精确路径
    {
        const std::string v = mcFromLibraries(root);
        if (!v.empty()) return done(v);
    }

    // 6) 运行日志
    {
        const std::string v = mcFromLogs(root);
        if (!v.empty()) return done(v);
    }

    // 7) 核心 jar 内部元数据
    {
        const std::string v = mcFromJarMetadata(root, coreName);
        if (!v.empty()) return done(v);
    }

    return done(std::string());
}
} // namespace ccgsl::ui
