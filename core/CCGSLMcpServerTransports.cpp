/*
 * CCGSL - CoreCreateGameServerLauncher
 * 两套传输:stdio(CCGSL.exe --mcp-stdio,行分隔 JSON)与本地 HTTP
 * (127.0.0.1:<port>/mcp)。两者共用 handleRequest 做协议解析。
 *
 * HTTP 侧有请求准入(Origin/Host 必须是本机回环):默认开机即启 + 原先回
 * `Access-Control-Allow-Origin: *`,等于用户浏览器里任意网页都能跨源调本机
 * 写工具(派发路径不查写操作门禁)。规则与理由见 core/CCGSLMcpHttpGuard.h。
 *
 * F-229:由 core/CCGSLMcpServer.cpp(3156 行)按变更轴机械拆分而来 ——
 * 实现逐字节搬移,类声明头 core/CCGSLMcpServer.h 未改动。
 */
#include "pch.h"

#include "CCGSLMcpServer.h"
#include "CCGSLMcpHttpGuard.h"
#include "CCGSLMcpServerDetail.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Web.Http.h>

#include "CCGSLCommon.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLCrashReporter.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLServerErrorHandler.h"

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

// 把当前线程加入多线程公寓(MTA);返回 false 表示线程本来就有公寓(多为 STA)。
//
// 不能直接用 winrt::init_apartment:线程若已经有公寓,CoInitializeEx 返回
// RPC_E_CHANGED_MODE(0x80010106),C++/WinRT 会把它当异常抛出 —— 而对调用方
// 而言这**不是**故障,线程本来就有可用公寓,沿用现状继续即可。
// 这正是 --mcp-stdio 从上线起就零输出的原因:WinUI 的 UI 线程是 STA,而
// runStdio() 在该线程上直接调 MTA 初始化,异常一路冒到 OnLaunched(实测
// CRITICAL OnLaunched failed: HRESULT 0x80010106),stdio 循环一步都没跑。
bool ensureMultiThreadedApartment()
{
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        return true;
    } catch (const winrt::hresult_error& e) {
        if (e.code() != RPC_E_CHANGED_MODE) {
            throw;
        }
        // 只提示一次:dispatchTool 每次调用都会走到这里,逐次打日志会刷屏。
        static std::atomic<bool> warned{ false };
        if (!warned.exchange(true)) {
            CCGSL_LOG_WARNING("MCP: 调用线程已有公寓(非 MTA),沿用现状");
        }
        return false;
    }
}

} // namespace mcpdetail

using namespace ccgsl::mcpdetail;   // helper 住在内部命名空间(见 Detail.h)

int CCGSLMcpServer::runStdio()
{
    // stdio 模式由 --mcp-stdio 在 WinUI 的 UI 线程(STA)上调用,而该线程
    // 不可能再协商成 MTA(0x80010106)。因此 stdio 循环交给**独立线程**跑:
    // 新线程没有公寓,能正确协商为 MTA,工具实现里的同步 WinRT 等待也不会
    // 与 UI 线程互相阻塞。本函数随即返回,OnLaunched 返回后消息泵继续跑
    // (本模式不建窗口);会话结束(stdin 关闭)由该线程收尾并退出进程。
    try {
        // detach 而非 join:本函数必须立刻返回、不能阻塞 UI 线程,
        // 而线程的生命周期终点就是进程退出(见 stdioLoop 尾部)。
        std::thread([this]() { stdioLoop(); }).detach();
    } catch (const std::exception& e) {
        // 线程都起不来:进程会零输出地悬着,对客户端最难排查 —— 返回非 0
        // 由调用方立即退出。
        CCGSL_LOG_CRITICAL(std::string("MCP stdio 线程创建失败: ") + e.what());
        return 1;
    }
    return 0;
}

void CCGSLMcpServer::stdioLoop()
{
    // 公寓协商在**新线程**上做:成功即 MTA;失败也只会是"线程已有公寓",沿用现状。
    (void)ensureMultiThreadedApartment();
    // 这里不重注册工具表:启用 MCP 时 startFromConfig(App 构造)已经注册过,
    // 而 registerTools() 是 clear 后重填 m_tools,与 HTTP 线程并发调度工具时
    // 会读到一张正在被改写的表。工具表为空的情况由 callTool 首次调用惰性补齐。
    CCGSL_LOG_INFO("MCP stdio 模式启动(stdin/stdout 行分隔 JSON)");
    std::string pending;
    char buf[65536];
    for (;;) {
        const int n = static_cast<int>(_read(0, buf, sizeof(buf)));
        if (n <= 0) {
            break; // 客户端关闭 stdin:会话结束
        }
        pending.append(buf, n);
        size_t pos = 0;
        while ((pos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, pos);
            pending.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty()) {
                continue;
            }
            std::string resp;
            try {
                resp = handleRequest(line);
            } catch (const std::exception& e) {
                // 循环跑在独立线程上:未捕获异常 = std::terminate,会让终止
                // 处理器/崩溃报告把"一次请求失败"记成"进程崩溃"。
                resp = json{{"jsonrpc", "2.0"}, {"id", nullptr},
                            {"error", {{"code", -32603},
                                       {"message", std::string("Internal error: ") + e.what()}}}}
                           .dump();
            } catch (...) {
                resp = json{{"jsonrpc", "2.0"}, {"id", nullptr},
                            {"error", {{"code", -32603}, {"message", "Internal error"}}}}
                           .dump();
            }
            if (!resp.empty()) {
                _write(1, resp.data(), static_cast<unsigned>(resp.size()));
                _write(1, "\n", 1);
            }
        }
    }
    CCGSL_LOG_INFO("MCP stdio 模式结束(stdin 已关闭)");
    // 收尾刻意不走 Application::Current().Exit():实测该路径在 XAML 关闭途中
    // 会触发 std::terminate(AppInit.cpp 的终止处理器),以退出码 3 结束并留下
    // terminate.log 与崩溃报告,把一次正常关闭误记成崩溃。MCP 客户端只要求
    // stdout 写完整、进程干净退出,故显式标记正常退出后直接退出进程。
    ccgsl::crashreport::markCleanExit();
    ExitProcess(0);
}

void CCGSLMcpServer::httpLoop(int port)
{
    (void)ensureMultiThreadedApartment();
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv == INVALID_SOCKET) {
        CCGSL_LOG_ERROR("MCP HTTP socket 创建失败");
        m_running = false;
        WSACleanup();
        return;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    addr.sin_port = htons(static_cast<u_short>(port));
    if (bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0
        || listen(srv, 8) != 0) {
        CCGSL_LOG_ERROR("MCP HTTP 监听失败(端口 " + std::to_string(port) + " 可能被占用)");
        closesocket(srv);
        m_running = false;
        WSACleanup();
        return;
    }
    m_listen = static_cast<uintptr_t>(srv);
    CCGSL_LOG_INFO("MCP HTTP 服务已启动: http://127.0.0.1:" + std::to_string(port) + "/mcp");
    while (m_running.load()) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(srv, &fds);
        timeval tv{1, 0};
        if (select(0, &fds, nullptr, nullptr, &tv) > 0 && FD_ISSET(srv, &fds)) {
            SOCKET client = accept(srv, nullptr, nullptr);
            if (client != INVALID_SOCKET) {
                std::thread([this, client]() { handleHttpClient(client); }).detach();
            }
        }
    }
    closesocket(srv);
    m_listen = 0;
    WSACleanup();
}

void CCGSLMcpServer::handleHttpClient(uintptr_t c)
{
    SOCKET client = static_cast<SOCKET>(c);
    std::string req;
    char buf[8192];
    size_t contentLen = 0;
    for (;;) {
        const int n = recv(client, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        req.append(buf, n);
        const size_t hdrEnd = req.find("\r\n\r\n");
        if (hdrEnd != std::string::npos) {
            // Content-Length 的取值统一走 headerValue(名字大小写不敏感),
            // 不再逐个大小写变体去 find。
            const std::string cl = mcphttp::headerValue(req.substr(0, hdrEnd), "Content-Length");
            contentLen = cl.empty() ? 0 : static_cast<size_t>(strtoul(cl.c_str(), nullptr, 10));
            if (req.size() >= hdrEnd + 4 + contentLen) {
                break;
            }
        }
    }
    const size_t hdrEnd = req.find("\r\n\r\n");
    const std::string headerBlock =
        hdrEnd == std::string::npos ? req : req.substr(0, hdrEnd);
    const std::string requestOrigin = mcphttp::headerValue(headerBlock, "Origin");
    const mcphttp::Verdict verdict = mcphttp::checkRequest(headerBlock);
    if (!verdict.allowed) {
        // 非本机来源(浏览器网页 / DNS rebinding)一律拒绝,且**不回任何 CORS 头**:
        // MCP 的 tools/call 派发路径不查写操作门禁,放过去等于"打开一个网页就能
        // 在本机落文件"。判据见 core/CCGSLMcpHttpGuard.h。
        CCGSL_LOG_WARNING(std::string("MCP HTTP 拒绝: ") + verdict.reason
                          + "(origin=" + (requestOrigin.empty() ? "-" : requestOrigin)
                          + ", host=" + mcphttp::headerValue(headerBlock, "Host") + ")");
        const std::string denied =
            json{{"error", "forbidden"}, {"reason", verdict.reason}}.dump();
        const std::string refuse =
            "HTTP/1.1 403 Forbidden\r\n"
            "Content-Type: application/json; charset=utf-8\r\n"
            "Content-Length: " + std::to_string(denied.size())
            + "\r\nConnection: close\r\n\r\n" + denied;
        send(client, refuse.data(), static_cast<int>(refuse.size()), 0);
        closesocket(client);
        return;
    }
    const bool isOptions = req.rfind("OPTIONS ", 0) == 0;
    const bool isHealth = req.rfind("GET /health", 0) == 0;
    std::string body = hdrEnd == std::string::npos
        ? std::string() : req.substr(hdrEnd + 4, contentLen);
    std::string respBody;
    if (isOptions) {
        respBody.clear();
    } else if (isHealth) {
        respBody = "{\"ok\":true,\"service\":\"ccgsl-mcp\"}";
    } else if (body.empty()) {
        respBody = "{\"error\":\"empty body\"}";
    } else {
        respBody = handleRequest(body);
    }
    // 只有本机页面才回 CORS:回显请求里的 Origin(走到这里它已经过回环校验)。
    // 非浏览器客户端不发 Origin ⇒ 不回 CORS 头,行为不变。
    const std::string cors = requestOrigin.empty()
        ? std::string()
        : ("Access-Control-Allow-Origin: " + requestOrigin + "\r\n"
           "Vary: Origin\r\n");
    std::string resp =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/json; charset=utf-8\r\n"
        + cors +
        "Access-Control-Allow-Headers: Content-Type, Mcp-Session-Id\r\n"
        "Access-Control-Allow-Methods: POST, GET, OPTIONS\r\n"
        "Content-Length: " + std::to_string(respBody.size())
        + "\r\nConnection: close\r\n\r\n" + respBody;
    send(client, resp.data(), static_cast<int>(resp.size()), 0);
    closesocket(client);
}

} // namespace ccgsl
