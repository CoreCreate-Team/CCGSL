// AppBusAiTask.cpp - AppBus 的 AI 开服任务状态。
//
// 从 ui/AppBus.cpp 按变化轴拆出(B10-10 / F-370):AI 开服任务的运行中状态与步骤、
// 结果摘要、取走结果(一次性)与变更通知只落在本文件。类声明 AppBus.h 未改动。

#include "pch.h"
#include "AppBus.h"
#include "ActionGuard.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLLogger.h"

#include <algorithm>
#include <cstdio>

#include "ui/ServerWindow.xaml.h"

namespace ccgsl {

void AppBus::setAiTaskRunning(bool running, const std::wstring& step)
{
    m_aiTaskRunning = running;
    m_aiTaskStep = step;
    fireAiTaskChanged();
}

void AppBus::setAiTaskResult(const std::wstring& summary, bool error)
{
    m_aiTaskSummary = summary;
    m_aiTaskError = error;
    m_aiTaskHasResult = true;
    fireAiTaskChanged();
}

bool AppBus::takeAiTaskResult(std::wstring& summary, bool& error)
{
    if (!m_aiTaskHasResult) {
        return false;
    }
    summary = m_aiTaskSummary;
    error = m_aiTaskError;
    m_aiTaskHasResult = false;
    return true;
}

uint64_t AppBus::addAiTaskChangedListener(VoidListener cb)
{
    m_aiTaskListeners.push_back({ m_aiTaskToken, std::move(cb) });
    return m_aiTaskToken++;
}

void AppBus::removeAiTaskChangedListener(uint64_t token)
{
    m_aiTaskListeners.erase(
        std::remove_if(m_aiTaskListeners.begin(), m_aiTaskListeners.end(),
                       [token](const AiTaskListener& e) { return e.token == token; }),
        m_aiTaskListeners.end());
}

void AppBus::fireAiTaskChanged()
{
    for (const auto& e : m_aiTaskListeners) {
        if (e.cb) {
            e.cb();
        }
    }
}
}
