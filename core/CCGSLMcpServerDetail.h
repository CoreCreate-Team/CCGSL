/*
 * CCGSL - CoreCreateGameServerLauncher
 * F-229:CCGSLMcpServer 的**内部**共享声明 —— 只给 core/CCGSLMcpServer*.cpp 用,
 * 不属于公开接口(类声明仍在 core/CCGSLMcpServer.h,未改动)。
 *
 * 原先 3156 行一个编译单元里同时住着「JSON-RPC 协议核心」「两套传输」
 * 「创云/Modrinth 后端客户端」「服务器探测」「附加包安装」与「七个业务域
 * 的工具注册」。这些 helper 被多个轴共用,所以在这里声明、在各自的 .cpp 里
 * 定义一次;常量是 constexpr(每个 TU 一份、取值相同)。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "CCGSLMcpServer.h"

namespace ccgsl {
namespace mcpdetail {

constexpr auto kModrinthApi = L"https://api.modrinth.com/v2";
// 工具策略常数(命名集中管理,调整策略只改这里):
constexpr int kPlayerCountForChunky = 30;      // 玩家数达到此值时建议预生成
constexpr size_t kMaxVersionsListed = 12;      // 每项目最多列出的版本数
constexpr int kJdkMajorMin = 8;                // 支持安装的 JDK 大版本下限
constexpr int kJdkMajorMax = 30;               // 支持安装的 JDK 大版本上限
constexpr int kMaxAddonDependencyDepth = 3;    // 附加包递归依赖最大深度
constexpr size_t kMcLogTailChars = 4000;       // MC 日志尾部截断(字符)
// 读**服务器日志**尾部时的上限(字节)。F-220:这个常量原来叫 kSteamLogReadBytes
// ("Steam 日志读取上限"),但全仓唯一用处是 read_server_log 读 MC 服务器日志
// (见本文件下方 readFileTail 的调用点),MCP 里根本没有 Steam 日志工具 ——
// 名字把作用域指错了方向,按名字调"Steam 上限"会静默改掉 MC 日志的读取量。
// 值保持 512KB 不变(比 kLogReadBytes 的 256KB 宽是现状;是否归一属产品决策)。
constexpr size_t kReadServerLogBytes = 512 * 1024;
constexpr size_t kLogReadBytes = 256 * 1024;   // 常规日志读取上限(字节)
constexpr size_t kLogTailCharsLong = 6000;     // 报错摘要日志尾部(字符)
constexpr size_t kCrashLogTailChars = 3000;    // 崩溃日志尾部(字符)

// Modrinth slug → 可下载文件(url/file_name),按 MC 版本与加载器严格筛选:
// ① 版本含目标 MC 版本 + 加载器匹配 + release 优先;
// ② 其次版本含目标 MC 版本 + 加载器匹配(任意 version_type);
// ③ 匹配不到时**报错并附可用版本信息**,绝不回退到不兼容的最新版本
// loader 为空/插件类时按插件加载器集合宽松匹配;mod 类必须精确匹配加载器。
// Modrinth 解析结果(resolveModrinthFile 输出参数组封装)。
struct ResolveModrinthResult
{
    bool ok = false;
    std::string url;
    std::string file;
    std::string info;
    json deps;
    std::string error;
};

// 推断服务器的 MC 版本与加载器(安装插件/模组时自动匹配适配版本):
// 显式参数优先;否则 extra_data → version.json(id) → core_file_name 提取。
struct ServerTarget {
    std::string mc;
    std::string loader; // paper/purpur/spigot/folia/forge/neoforge/fabric/quilt/mohist/arclight/...
};

std::wstring coreyunBaseW();
json syncGetJson(const std::wstring& url, int timeoutSec = 30);
json coreyunTypes();
json syncPostJson(const std::wstring& url, const json& body, int timeoutSec = 30);
std::string coreyunJdkZipUrl(int major);
json coreyunVersions(const std::string& type);
json coreyunBuilds(const std::string& type, const std::string& mcVersion);
json normalizeBuilds(const json& raw, const std::string& type = {},
                     const std::string& mcVersion = {}, std::string* selectionError = nullptr);
std::string firstVersionIn(const std::string& text);
long long steadyMs();
std::string coreyunTypeKey(const std::string& loader);
std::string inferLoader(const std::string& requirements, const std::string& explicitLoader);
json recommendAddons(const std::string& coreType);
std::vector<std::string> recommendReasons(const std::string& loader, int playerCount);
json downloadCoreImpl(const std::string& type, const std::string& mc, const std::string& build);
ResolveModrinthResult resolveModrinthFile(const std::string& slug, const std::string& mc,
                                         const std::string& loader, const std::string& category);
bool resolveModrinthVersionFile(const std::string& versionId, std::string& outUrl,
                                std::string& outFile, std::string& err);
std::string projectSlugById(const std::string& id);
json curseforgeLookup(const std::string& slug, const std::string& projectId,
                      const std::string& mc, const std::string& loader);
ServerTarget inferServerTarget(const std::string& serverName);
std::string modrinthFacetCategory(const std::string& loader);
std::string modrinthFacetsParam(const std::string& mcVersion, const std::string& loader);
std::string serverDirChecked(const std::string& name, std::string* err);
std::string readFileTail(const std::string& path, int maxLines, int maxBytes);
json parseProperties(const std::string& content);
std::string findServerLog(const std::string& dir);
int portFromText(const std::string& text);
json detectServerPort(const std::string& dir, const std::string& name);
json installAddonImpl(const json& args);
json toolCatalog();   // F-214:MCP 工具表(纯数据,独立 TU)
bool isSafeServerRelPath(const std::string& rel);
json listServerFilesImpl(const std::string& dir, const std::string& rel, int depth, int& count);
bool ensureMultiThreadedApartment();

} // namespace mcpdetail
} // namespace ccgsl
