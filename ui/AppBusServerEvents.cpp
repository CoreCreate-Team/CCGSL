// AppBusServerEvents.cpp - AppBus 的服务器事件总线。
//
// 从 ui/AppBus.cpp 按变更轴拆出(B10-10 / F-370):output / error / state / crash /
// serversChanged 五类事件的监听器注册表(10 个 add/remove)与广播(5 个 fire)
// 只落在本文件。类声明 AppBus.h 未改动 —— 这些仍是 AppBus 的成员函数。

#include "pch.h"
#include "AppBus.h"
#include "ActionGuard.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLLogger.h"

#include <algorithm>
#include <cstdio>

#include "ui/ServerWindow.xaml.h"

namespace ccgsl {

uint64_t AppBus::addOutputListener(OutputListener cb)
{
    return AppEvents::instance().addOutputListener(std::move(cb));
}

void AppBus::removeOutputListener(uint64_t token)
{
    AppEvents::instance().removeOutputListener(token);
}

uint64_t AppBus::addErrorListener(ErrorListener cb)
{
    return AppEvents::instance().addErrorListener(std::move(cb));
}

void AppBus::removeErrorListener(uint64_t token)
{
    AppEvents::instance().removeErrorListener(token);
}

uint64_t AppBus::addStateListener(StateListener cb)
{
    return AppEvents::instance().addStateListener(std::move(cb));
}

void AppBus::removeStateListener(uint64_t token)
{
    AppEvents::instance().removeStateListener(token);
}

uint64_t AppBus::addCrashListener(CrashListener cb)
{
    return AppEvents::instance().addCrashListener(std::move(cb));
}

void AppBus::removeCrashListener(uint64_t token)
{
    AppEvents::instance().removeCrashListener(token);
}

uint64_t AppBus::addServersChangedListener(VoidListener cb)
{
    return AppEvents::instance().addServersChangedListener(std::move(cb));
}

void AppBus::removeServersChangedListener(uint64_t token)
{
    AppEvents::instance().removeServersChangedListener(token);
}

void AppBus::fireServerOutput(const std::string& name, const std::wstring& text)
{
    AppEvents::instance().fireServerOutput(name, text);
}

void AppBus::fireServerError(const std::string& name, const std::wstring& text)
{
    AppEvents::instance().fireServerError(name, text);
}

void AppBus::fireServerState(const std::string& name, bool running)
{
    AppEvents::instance().fireServerState(name, running);
}

void AppBus::fireServerCrash(const std::string& name, const std::string& detail)
{
    AppEvents::instance().fireServerCrash(name, detail);
}

void AppBus::fireServersChanged()
{
    AppEvents::instance().fireServersChanged();
}
}
