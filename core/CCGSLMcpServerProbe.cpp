/*
 * CCGSL - CoreCreateGameServerLauncher
 * 服务器目录/端口/属性/日志探测:所有"读一个已存在的服务器"的工具共用。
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
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"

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

namespace mcpdetail {

// (F-207:这里原有 isSafeTextPath —— 匿名命名空间里的"文本配置白名单",
//  自 7aa93a2 起被 isSafeServerRelPath 取代后**从未被调用**,是死代码。已删除。
//  注意:取代时丢了扩展名白名单,而 ccgsl.write_server_file 的错误文案仍写
//  "仅限文本配置文件" —— 文案与实现的这点出入属方案 §6-24 的独立决策项,
//  本单元不动实现行为,只删死代码。)

ServerTarget inferServerTarget(const std::string& serverName)
{
    ServerTarget t;
    const json cfg = CCGSLServerManager::instance().readServerConfig(serverName);
    const json extra = jsonObject(cfg, "extra_data");
    t.mc = jsonString(extra, "mc_version");
    std::string loader = jsonString(extra, "loader");
    const std::string coreFile = jsonString(cfg, "core_file_name");
    const std::string dir = CCGSLServerManager::instance().serverDir(serverName);
    static const std::regex kVer(R"((\d+\.\d+(?:\.\d+)?))");
    // version.json:{ "id": "1.21.1" / "forge-47.2.0" / "fabric-loader-0.15.11-1.21.1" }。
    if (t.mc.empty()) {
        const std::string vj = readFile(dir + "/version.json");
        if (!vj.empty()) {
            try {
                const json vdoc = json::parse(vj);
                const std::string id = jsonString(vdoc, "id");
                std::smatch m;
                if (!id.empty() && std::regex_search(id, m, kVer)) {
                    t.mc = m[1].str();
                }
                if (loader.empty()) {
                    const std::string low = toLower(id);
                    if (low.rfind("forge", 0) == 0) {
                        loader = "forge";
                    } else if (low.rfind("neoforge", 0) == 0) {
                        loader = "neoforge";
                    } else if (low.rfind("fabric", 0) == 0) {
                        loader = "fabric";
                    } else if (low.rfind("quilt", 0) == 0) {
                        loader = "quilt";
                    }
                }
            } catch (...) {
            }
        }
    }
    // core_file_name 兜底:版本号 + 核心类型。
    std::smatch m;
    if (t.mc.empty() && !coreFile.empty() && std::regex_search(coreFile, m, kVer)) {
        t.mc = m[1].str();
    }
    if (loader.empty() && !coreFile.empty()) {
        loader = detectCoreTypeByName(coreFile);
    }
    if (loader.empty()) {
        const std::string st = toLower(jsonString(cfg, "server_type"));
        if (st == "forge" || st == "neoforge" || st == "fabric" || st == "quilt") {
            loader = st;
        }
    }
    if (loader.empty()) {
        // 目录特征兜底:plugins → 插件服(paper 家族);mods → mod 服。
        if (fileExists(dir + "/plugins")) {
            loader = "spigot";
        } else if (fileExists(dir + "/mods")) {
            loader = "forge";
        }
    }
    t.loader = loader;
    return t;
}

// 服务器目录(带存在性检查)。
std::string serverDirChecked(const std::string& name, std::string* err)
{
    if (!CCGSLServerManager::instance().serverExists(name)) {
        if (err) {
            *err = "服务器不存在: " + name;
        }
        return std::string();
    }
    return CCGSLServerManager::instance().serverDir(name);
}

// 读取文件尾部(字节上限 + 行数上限)。
std::string readFileTail(const std::string& path, int maxLines, int maxBytes)
{
    std::string data = readBytesFile(path);
    if (data.empty()) {
        return std::string();
    }
    if (static_cast<int>(data.size()) > maxBytes) {
        data = data.substr(data.size() - maxBytes);
    }
    std::vector<std::string> lines;
    size_t pos = 0;
    for (;;) {
        const size_t nl = data.find('\n', pos);
        lines.push_back(data.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        if (nl == std::string::npos) {
            break;
        }
        pos = nl + 1;
    }
    if (lines.empty()) {
        return std::string();
    }
    const size_t start = lines.size() > static_cast<size_t>(maxLines)
                             ? lines.size() - maxLines : 0;
    std::string out;
    for (size_t i = start; i < lines.size(); ++i) {
        out += lines[i];
        if (i + 1 < lines.size()) {
            out += "\n";
        }
    }
    return out;
}

// server.properties 类 key=value 解析(# 注释忽略)。
json parseProperties(const std::string& content)
{
    json props = json::object();
    for (const auto& kv : ccgsl::parseKeyValueLines(content)) {
        props[kv.first] = kv.second;
    }
    return props;
}

// 服务器日志文件候选(按优先级)。
std::string findServerLog(const std::string& dir)
{
    static const std::vector<const char*> kCandidates = {
        "logs/latest.log", "logs/console.log", "latest.log",
        "console.log", "logs/server.log", "server.log",
    };
    for (const char* c : kCandidates) {
        const std::string p = dir + "/" + c;
        if (fileExists(p)) {
            return p;
        }
    }
    return std::string();
}

// 文本里找 1~65535 端口号。
int portFromText(const std::string& text)
{
    static const std::regex re(R"(\b([1-9]\d{2,4})\b)");
    std::smatch m;
    if (std::regex_search(text, m, re)) {
        const int p = std::atoi(m[1].str().c_str());
        if (p > 0 && p <= 65535) {
            return p;
        }
    }
    return 0;
}

// 读取服务器端口:server.properties → velocity.toml → Steam extra_data.ports。
json detectServerPort(const std::string& dir, const std::string& name)
{
    const std::string propsPath = dir + "/server.properties";
    if (fileExists(propsPath)) {
        const json props = parseProperties(readFile(propsPath));
        const std::string sp = jsonString(props, "server-port");
        if (!sp.empty()) {
            const int p = std::atoi(sp.c_str());
            if (p > 0 && p <= 65535) {
                return json{{"port", p}, {"source", "server.properties"}};
            }
        }
    }
    const std::string velPath = dir + "/velocity.toml";
    if (fileExists(velPath)) {
        const int p = portFromText(readFile(velPath));
        if (p > 0) {
            return json{{"port", p}, {"source", "velocity.toml"}};
        }
    }
    // Steam 服务端:extra_data.ports[0]。
    const json cfg = CCGSLServerManager::instance().readServerConfig(name);
    const json extra = jsonObject(cfg, "extra_data");
    const json ports = jsonArray(extra, "ports");
    if (!ports.empty()) {
        const int p = ports[0].is_number_integer() ? ports[0].get<int>() : 0;
        if (p > 0) {
            return json{{"port", p}, {"source", "steam extra_data.ports"}};
        }
    }
    return json{{"port", 0}, {"source", ""}};
}

// 服务器目录内相对路径安全校验(防穿越/绝对路径)。
bool isSafeServerRelPath(const std::string& rel)
{
    const std::string low = toLower(rel);
    return !low.empty() && low[0] != '/' && low[0] != '\\'
           && low.find("..") == std::string::npos;
}

// 递归列出服务器目录文件(限深 8 层、上限 1000 项)。
json listServerFilesImpl(const std::string& dir, const std::string& rel, int depth, int& count)
{
    json out = json::array();
    if (depth > 8 || count >= 1000) {
        return out;
    }
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(
             std::filesystem::path(utf8ToWide(dir + "/" + rel)), ec)) {
        if (ec) {
            break;
        }
        const std::string name = wideToUtf8(e.path().filename().wstring());
        const std::string child = rel.empty() ? name : rel + "/" + name;
        if (e.is_directory(ec)) {
            out.push_back(json{{"path", child}, {"is_dir", true}, {"size", 0}});
            ++count;
            for (const auto& s : listServerFilesImpl(dir, child, depth + 1, count)) {
                out.push_back(s);
                if (count >= 1000) {
                    break;
                }
            }
        } else if (e.is_regular_file(ec)) {
            out.push_back(json{{"path", child}, {"is_dir", false},
                               {"size", static_cast<int64_t>(e.file_size(ec))}});
            ++count;
        }
        if (count >= 1000) {
            break;
        }
    }
    return out;
}

} // namespace mcpdetail

} // namespace ccgsl
