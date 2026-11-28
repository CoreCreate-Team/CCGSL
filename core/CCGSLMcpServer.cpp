/*
 * CCGSL - CoreCreateGameServerLauncher
 * JSON-RPC 2.0 协议核心:方法分发、工具表、工具注册入口与 HTTP 服务生命周期。
 * 传输实现见 CCGSLMcpServerTransports.cpp;七个业务域的工具注册见
 * CCGSLMcpServerTools*.cpp;共用 helper 见 CCGSLMcpServerDetail.h。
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
#include "CCGSLConfigManager.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLMcpTools.h"
#include "CCGSLServerErrorHandler.h"
#include "CCGSLScheduler.h"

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

namespace {

// 递归清洗 JSON 字符串里的非法 UTF-8 字节(个别上游页面混有 GBK 字节,
// nlohmann dump 会抛 type_error.316 导致整个工具响应失败)。
// 清洗实现统一走 ccgsl::sanitizeUtf8(CCGSLCommon,与 Agent 边界共用)。
json sanitizeJsonUtf8(const json& in)
{
    if (in.is_string()) {
        return json(sanitizeUtf8(in.get<std::string>()));
    }
    if (in.is_array()) {
        json out = json::array();
        for (const auto& v : in) {
            out.push_back(sanitizeJsonUtf8(v));
        }
        return out;
    }
    if (in.is_object()) {
        json out = json::object();
        for (auto it = in.begin(); it != in.end(); ++it) {
            out[it.key()] = sanitizeJsonUtf8(it.value());
        }
        return out;
    }
    return in;
}

} // namespace

using namespace ccgsl::mcpdetail;   // helper 住在内部命名空间(见 Detail.h)

CCGSLMcpServer& CCGSLMcpServer::instance()
{
    static CCGSLMcpServer server;
    return server;
}

CCGSLMcpServer::~CCGSLMcpServer()
{
    stop();
}

json CCGSLMcpServer::toolList()
{
    // F-214:表体(269 行纯数据)在 core/CCGSLMcpServerToolCatalog.cpp 的
    // mcpdetail::toolCatalog();这里只留转发 —— 协议 TU 不再随工具增减而改动。
    return mcpdetail::toolCatalog();
}

void CCGSLMcpServer::registerTools()
{
    m_tools.clear();
    registerCoreTools();
    registerServerLifecycleTools();
    registerAiHelperTools();
    registerAddonTools();
    registerServerInfoTools();
    registerLauncherTools();
    registerSteamTools();
}

json CCGSLMcpServer::dispatchTool(const std::string& name, const json& args)
{
    // 工具名归一:DeepSeek 官方 API 工具名不允许点号,展示给模型时
    // ccgsl.xxx → ccgsl_xxx;模型回传(含操作卡 [CCGSL_OP] 里写的名字)可能是
    // 下划线形式,统一在此还原为点号形式再查表,避免各调用方各自遗漏映射。
    std::string lookup = name;
    if (lookup.size() > 6 && lookup.rfind("ccgsl_", 0) == 0 && lookup[5] == '_') {
        lookup[5] = '.';
    }
    // 工具实现会使用 WinRT HttpClient(syncGetJson/httpDownloadFile):
    // 调用线程可能是 HTTP 客户端线程、stdio 线程或 AI 页工作线程,
    // 统一在此确保 WinRT 公寓已初始化(已有公寓的线程原样继续,不再当致命错误)。
    (void)ensureMultiThreadedApartment();
    for (const auto& [toolName, fn] : m_tools) {
        if (toolName == lookup) {
            return fn(args);
        }
    }
    return json{{"error", "未知工具: " + name}};
}

json CCGSLMcpServer::callTool(const std::string& name, const json& args)
{
    if (m_tools.empty()) {
        registerTools();
    }
    return dispatchTool(name, args);
}

std::string CCGSLMcpServer::handleRequest(const std::string& body)
{
    json req;
    try {
        req = json::parse(body);
    } catch (...) {
        return json{{"jsonrpc", "2.0"}, {"id", nullptr},
                    {"error", {{"code", -32700}, {"message", "Parse error"}}}}
            .dump();
    }
    if (!req.is_object()) {
        return json{{"jsonrpc", "2.0"}, {"id", nullptr},
                    {"error", {{"code", -32600}, {"message", "Invalid Request"}}}}
            .dump();
    }
    const std::string method = jsonString(req, "method");
    const bool hasId = req.contains("id") && !req["id"].is_null();
    const json id = req.contains("id") ? req["id"] : json(nullptr);

    const auto respond = [hasId, id](const json& result) {
        if (!hasId) {
            return std::string();
        }
        return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}.dump();
    };
    const auto fail = [hasId, id](int code, const std::string& message) {
        if (!hasId) {
            return std::string();
        }
        return json{{"jsonrpc", "2.0"}, {"id", id},
                    {"error", {{"code", code}, {"message", message}}}}
            .dump();
    };

    if (method == "initialize") {
        return respond(json{
            {"protocolVersion", "2024-11-05"},
            {"capabilities", {{"tools", {{"listChanged", false}}}}},
            {"serverInfo", {{"name", "CCGSL"}, {"version", "1.0.0"}}},
        });
    }
    if (method == "notifications/initialized" || method == "notifications/cancelled") {
        return std::string();
    }
    if (method == "ping") {
        return respond(json::object());
    }
    if (method == "tools/list") {
        return respond(json{{"tools", toolList()}});
    }
    if (method == "tools/call") {
        const json params = req.value("params", json::object());
        const std::string name = jsonString(params, "name");
        if (name.empty()) {
            return fail(-32602, "Missing tool name");
        }
        const json args = params.value("arguments", json::object());
        try {
            // callTool 首次调用会自动注册内置工具。
            // 边界清洗:上游数据混入非法 UTF-8 时不允许炸掉整个响应。
            const json result = sanitizeJsonUtf8(callTool(name, args));
            json text;
            if (result.is_object() && result.contains("__error")) {
                text = jsonString(result, "__error");
            } else {
                text = result.dump(2);
            }
            return respond(json{
                {"content", json::array({json{{"type", "text"}, {"text", text}}})},
                {"structuredContent", result},
            });
        } catch (const std::exception& e) {
            return respond(json{
                {"content",
                 json::array({json{{"type", "text"},
                                   {"text", std::string("工具执行失败: ") + e.what()}}})},
                {"isError", true},
            });
        }
    }
    return fail(-32601, "Method not found: " + method);
}

void CCGSLMcpServer::startFromConfig()
{
    std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);
    const bool enabled = CCGSLConfigManager::instance().boolValue("MCP", "enabled", true);
    if (!enabled || m_running.load()) {
        return;
    }
    // httpLoop may have returned after bind/listen failed. std::thread remains
    // joinable after its function returns; assigning over it would terminate.
    if (m_thread.joinable()) {
        m_thread.join();
    }
    registerTools();
    const int port = CCGSLConfigManager::instance().intValue("MCP", "port", 8700);
    m_port = port;
    m_running = true;
    try {
        m_thread = std::thread([this, port]() { httpLoop(port); });
    } catch (...) {
        m_running = false;
        throw;
    }
}

void CCGSLMcpServer::stop()
{
    std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);
    m_running = false;
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

} // namespace ccgsl
