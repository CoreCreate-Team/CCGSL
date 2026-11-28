/*
 * CCGSL - CoreCreateGameServerLauncher
 * ServerProcess 的事件广播与监听器注册表(output / state / rcon / error 四类回调 + 三个 add)。
 *
 * F-273:由 core/CCGSLServerProcess.cpp(491 行)按变更轴机械拆分而来 ——
 * 实现逐字节搬移,类声明头 core/CCGSLServerProcess.h 未改动。
 */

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

void CCGSLServerProcess::emitState(const std::string& name, bool running)
{
    if (m_stateCb) {
        m_stateCb(name, running);
    }
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    for (const auto& cb : m_stateListeners) {
        if (cb) {
            cb(name, running);
        }
    }
}

void CCGSLServerProcess::emitOutput(const std::string& name, const std::wstring& text)
{
    if (m_outputCb) {
        m_outputCb(name, text);
    }
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    for (const auto& cb : m_outputListeners) {
        if (cb) {
            cb(name, text);
        }
    }
}

void CCGSLServerProcess::emitQualifiedOutput(const std::string& name, const std::wstring& text,
                                              const ServerInstanceToken& entityToken)
{
    const std::string sourceName = name;
    const std::wstring sourceText = text;
    const ServerInstanceToken sourceToken = entityToken;
    emitOutput(name, text); // Preserve every legacy UI/log listener and batching.
    if (!sourceToken) return;
    std::vector<QualifiedOutputCallback> callbacks;
    {
        std::lock_guard<std::mutex> lock(m_listenerMutex);
        callbacks = m_qualifiedOutputListeners;
    }
    for (const auto& cb : callbacks) {
        if (cb) {
            try { cb(sourceName, sourceText, sourceToken); }
            catch (...) { CCGSL_LOG_ERROR("qualified output listener failed"); }
        }
    }
}

void CCGSLServerProcess::addQualifiedOutputListener(QualifiedOutputCallback cb)
{
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    m_qualifiedOutputListeners.push_back(std::move(cb));
}

void CCGSLServerProcess::emitRconResult(const std::string& name, const std::wstring& text)
{
    // 来自 RCON 后台线程:emitOutput 经 UI 总线调度,线程安全。
    emitOutput(name, text);
}

void CCGSLServerProcess::emitError(const std::string& name, const std::wstring& text)
{
    if (m_errorCb) {
        m_errorCb(name, text);
    }
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    for (const auto& cb : m_errorListeners) {
        if (cb) {
            cb(name, text);
        }
    }
}

void CCGSLServerProcess::addOutputListener(OutputCallback cb)
{
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    m_outputListeners.push_back(std::move(cb));
}

void CCGSLServerProcess::addStateListener(StateCallback cb)
{
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    m_stateListeners.push_back(std::move(cb));
}

void CCGSLServerProcess::addErrorListener(ErrorCallback cb)
{
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    m_errorListeners.push_back(std::move(cb));
}
}
