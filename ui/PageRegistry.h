#pragma once

// tag → 页面工厂注册表(单一实现:主窗口与服务器窗口共用)。
// 新增页面只改 PageRegistry.cpp 一处,调用方按 tag 查表。

#include "ui/ServerDetailContext.h"

#include <functional>
#include <map>
#include <string>

#include <winrt/Microsoft.UI.Xaml.h>

namespace ccgsl::ui {

using PageFactory = std::function<winrt::Microsoft::UI::Xaml::FrameworkElement()>;

// 主窗口页面工厂(tag:home/aiserver/configure/manager/download/mods/
// java/steam/console/tasks/settings;"serverwindow" 是独立窗口,不在表内)。
const std::map<std::string, PageFactory>& mainPageFactories();

// 服务器窗口页面工厂(tag:overview/files/command/scheduler/ai/settings)。
const std::map<std::string, PageFactory>& serverPageFactories();
std::map<std::string, PageFactory> serverPageFactories(const ServerDetailContextPtr& owner);

} // namespace ccgsl::ui
