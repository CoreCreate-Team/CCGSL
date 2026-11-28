// AppBusTasks.cpp - AppBus 的后台任务中心。
//
// 从 ui/AppBus.cpp 按变更轴拆出(B10-10 / F-370):任务条的入队 / 结束 / 计数 /
// 快照与变更通知只落在本文件(侧栏红点与任务中心都读这一份)。类声明 AppBus.h 未改动。

#include "pch.h"
#include "AppBus.h"
#include "ActionGuard.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLLogger.h"

#include <algorithm>
#include <cstdio>

#include "ui/ServerWindow.xaml.h"

namespace ccgsl {

std::string AppBus::beginTask(const std::string& kind, const std::string& title,
                              const std::string& serverName)
{
    return AppTasks::instance().beginTask(kind, title, serverName);
}

void AppBus::endTask(const std::string& id)
{
    AppTasks::instance().endTask(id);
}

int AppBus::taskCount() const
{
    return AppTasks::instance().taskCount();
}

std::vector<AppBus::BackgroundTask> AppBus::taskSnapshot() const
{
    return AppTasks::instance().taskSnapshot();
}

uint64_t AppBus::addTasksChangedListener(VoidListener cb)
{
    return AppTasks::instance().addListener(std::move(cb));
}

void AppBus::removeTasksChangedListener(uint64_t token)
{
    AppTasks::instance().removeListener(token);
}

void AppBus::fireTasksChanged()
{
    AppTasks::instance().fireChanged();
}
}
