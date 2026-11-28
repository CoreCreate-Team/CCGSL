#include "pch.h"
#include "CCGSLServerProcess.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLConPty.h"
#include "CCGSLFileUtils.h"
#include "CCGSLForgeInstaller.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLRconClient.h"
#include "CCGSLResourceMonitor.h"
#include "CCGSLServerErrorHandler.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerManagerUtils.h"
#include "CCGSLSteamEgg.h"

#include <ctime>
#include <filesystem>

namespace ccgsl {

#include "CCGSLServerProcessDetail.h"

CCGSLServerProcess::CCGSLServerProcess()
{
    // Any exception escaping pollLoop would call std::terminate (detached
    // thread) and kill the app; the loop body is therefore total.
    m_pollThread = std::thread([this] {
        while (!m_stop) {
            try {
                pollLoopOnce();
            } catch (const std::exception& e) {
                CCGSL_LOG_ERROR("pollLoop exception: " + std::string(e.what()));
            } catch (...) {
                CCGSL_LOG_ERROR("pollLoop unknown exception");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });
}

CCGSLServerProcess::~CCGSLServerProcess()
{
    m_stop = true;
    if (m_pollThread.joinable()) {
        m_pollThread.join();
    }
    for (auto& [name, rs] : m_servers) {
        if (rs.conpty) {
            rs.conpty->terminate();
            rs.conpty->close();
        }
    }
}

CCGSLServerProcess& CCGSLServerProcess::instance()
{
    static CCGSLServerProcess process;
    return process;
}

} // namespace ccgsl
