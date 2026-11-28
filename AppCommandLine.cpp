#include "pch.h"
#include "AppCommandLine.h"
#include "AppCrashDetail.h"

#include "core/CCGSLCrashReporter.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLMcpServer.h"

namespace ccgsl {

bool runCommandLineMode()
{
    if (!isHeadlessMode()) {
        return false;
    }
    CCGSLLogger::instance().info("mcp-stdio: 启动");
    const int rc = CCGSLMcpServer::instance().runStdio();
    if (rc != 0) {
        crashreport::markCleanExit();
        ExitProcess(static_cast<UINT>(rc));
    }
    // runStdio owns the service thread and its exit. Closing XAML here would
    // terminate the message pump before the MCP session can finish.
    return true;
}

} // namespace ccgsl
